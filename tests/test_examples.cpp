#include <array>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "../examples/orderbook.hpp"
#include "frames.hpp"
#include "subscriptions.hpp"

TEST(OrderbookExample, RejectsOverflowWithoutChangingTheBook) {
	example::Levels levels{{4200, (std::numeric_limits<std::int64_t>::max)()}};
	EXPECT_FALSE(example::apply_delta(levels, "0.4200", "0.01"));
	EXPECT_EQ(levels.at(4200), (std::numeric_limits<std::int64_t>::max)());
	EXPECT_TRUE(example::apply_delta(levels, "0.4200", "-92233720368547758.08"));
	EXPECT_TRUE(levels.empty());
}

TEST(OrderbookExample, MalformedOrUnrepresentableNumbersAreNeverZeroLevels) {
	example::Levels levels{{4200, 100}};
	for (const std::string& invalid :
		 {std::string{"bad"}, std::string{"0.00001"}, std::string{"9223372036854775808"}}) {
		EXPECT_FALSE(example::apply_delta(levels, invalid, "1.00"));
		EXPECT_FALSE(example::apply_delta(levels, "0.4200", invalid));
	}
	EXPECT_FALSE(example::apply_delta(levels, "1.0001", "1.00"));
	EXPECT_EQ(levels, (example::Levels{{4200, 100}}));
}

TEST(OrderbookExample, SnapshotsReplaceAtomicallyAndZeroCountsDisappear) {
	example::Levels levels{{4200, 100}};
	using Snapshot = std::vector<std::array<std::string, 2>>;
	EXPECT_FALSE(example::load(levels, Snapshot{{"0.5000", "1.00"}, {"bad", "1.00"}}));
	EXPECT_EQ(levels, (example::Levels{{4200, 100}}));
	EXPECT_TRUE(example::load(levels, Snapshot{{"0.5000", "2.00"}, {"0.5000", "0.00"}}));
	EXPECT_TRUE(levels.empty());
	EXPECT_TRUE(example::load(levels, Snapshot{{"0.5000", "1.00"}, {"0.4000", "0.00"}}));
	EXPECT_EQ(levels, (example::Levels{{5000, 100}}));
	EXPECT_TRUE(example::apply_delta(levels, "0.5000", "-1.00"));
	EXPECT_TRUE(levels.empty());
	EXPECT_TRUE(example::load(levels, std::nullopt));
}

TEST(OrderbookExample, InvalidUpdatesRequestRecoveryAndDeltasWaitForASnapshot) {
	example::Orderbooks books;
	kalshi::ws::Update<kalshi::ws::OrderbookSnapshot> snapshot{};
	snapshot.msg.market_ticker = "MARKET";
	snapshot.msg.yes_dollars_fp = std::vector<std::array<std::string, 2>>{{"0.4000", "1.00"}};
	example::Orderbooks::Change change = books.consume(snapshot);
	ASSERT_NE(change.book, nullptr);
	EXPECT_EQ(change.book->yes.at(4000), 100);
	kalshi::ws::Update<kalshi::ws::OrderbookDelta> delta{};
	delta.msg.market_ticker = "MARKET";
	delta.msg.side = kalshi::Side::Yes;
	delta.msg.price_dollars = "0.4000";
	delta.msg.delta_fp = "bad";
	change = books.consume(delta);
	EXPECT_TRUE(change.needs_snapshot);
	EXPECT_EQ(change.ticker, "MARKET");
	EXPECT_EQ(change.book, nullptr);
	delta.msg.delta_fp = "1.00";
	change = books.consume(delta);
	EXPECT_FALSE(change.needs_snapshot);
	EXPECT_EQ(change.book, nullptr);
	change = books.consume(snapshot);
	ASSERT_NE(change.book, nullptr);
	change = books.consume(delta);
	ASSERT_NE(change.book, nullptr);
	EXPECT_EQ(change.book->yes.at(4000), 200);
	snapshot.msg.no_dollars_fp = std::vector<std::array<std::string, 2>>{{"bad", "1.00"}};
	change = books.consume(snapshot);
	EXPECT_TRUE(change.needs_snapshot);
	EXPECT_EQ(change.book, nullptr);

	// Clearing drops tracked books so stale deltas are ignored until fresh snapshots arrive.
	snapshot.msg.no_dollars_fp.reset();
	ASSERT_NE(books.consume(snapshot).book, nullptr);
	books.clear();
	delta.msg.delta_fp = "1.00";
	change = books.consume(delta);
	EXPECT_FALSE(change.needs_snapshot);
	EXPECT_EQ(change.book, nullptr);

	// Side::No, Side::Unknown, negative delta on absent level, and negative snapshot values.
	snapshot.msg.no_dollars_fp = std::vector<std::array<std::string, 2>>{{"0.6000", "2.00"}};
	change = books.consume(snapshot);
	ASSERT_NE(change.book, nullptr);
	EXPECT_EQ(change.book->no.at(6000), 200);

	delta.msg.side = kalshi::Side::No;
	delta.msg.price_dollars = "0.6000";
	delta.msg.delta_fp = "-2.00";
	change = books.consume(delta);
	ASSERT_NE(change.book, nullptr);
	EXPECT_TRUE(change.book->no.empty());

	// Negative delta on an absent level keeps the side empty without failing.
	delta.msg.delta_fp = "-1.00";
	change = books.consume(delta);
	ASSERT_NE(change.book, nullptr);
	EXPECT_TRUE(change.book->no.empty());

	// Unknown side requests a snapshot.
	ASSERT_NE(books.consume(snapshot).book, nullptr);
	delta.msg.side = kalshi::Side::Unknown;
	delta.msg.delta_fp = "1.00";
	change = books.consume(delta);
	EXPECT_TRUE(change.needs_snapshot);

	// Negative snapshot quantity requests a snapshot.
	snapshot.msg.no_dollars_fp = std::vector<std::array<std::string, 2>>{{"0.6000", "-1.00"}};
	change = books.consume(snapshot);
	EXPECT_TRUE(change.needs_snapshot);
}

// The example clears its books on the errors the client actually reports.
TEST(OrderbookExample, GapsAndUnparsedFramesInvalidateOnlyTheirSubscription) {
	kalshi::detail::SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book = registry
											  .subscribe(kalshi::ws::Channel::OrderbookDelta,
														 {.market_tickers = {"KXA"}}, true, frames)
											  .value();
	(void)registry.on_subscribed({2, "orderbook_delta", 5});
	const kalshi::ws::Subscription other{book.id + 1, kalshi::ws::Channel::OrderbookDelta};

	kalshi::ws::Update<kalshi::ws::OrderbookDelta> first;
	first.sid = 5;
	first.seq = 1;
	kalshi::WsMessage message = first;
	(void)registry.on_data(message, true);
	kalshi::ws::Update<kalshi::ws::OrderbookDelta> skipped;
	skipped.sid = 5;
	skipped.seq = 3;
	message = skipped;
	const kalshi::detail::Reaction gap = registry.on_data(message, true);
	ASSERT_TRUE(gap.error.has_value());
	EXPECT_TRUE(example::invalidates_books(*gap.error, book)) << gap.error->message;
	EXPECT_FALSE(example::invalidates_books(*gap.error, other));

	const kalshi::detail::Reaction unparsed =
		registry.on_malformed({"orderbook_delta", 5, 4, std::nullopt}, true);
	ASSERT_TRUE(unparsed.error.has_value());
	EXPECT_TRUE(example::invalidates_books(*unparsed.error, book)) << unparsed.error->message;

	EXPECT_FALSE(
		example::invalidates_books(kalshi::WsError{0, "Failed to write to the WebSocket"}, book));
}

namespace {

class OrderbookRng {
public:
	explicit constexpr OrderbookRng(std::uint64_t seed) noexcept : state_(seed) {}

	[[nodiscard]] constexpr std::uint64_t next() noexcept {
		std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
		z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
		return z ^ (z >> 31U);
	}

private:
	std::uint64_t state_;
};

std::string format_fixed(std::int64_t scaled_value, std::uint8_t decimals) {
	const bool negative = scaled_value < 0;
	const std::uint64_t mag = negative
								  ? (std::uint64_t{0} - static_cast<std::uint64_t>(scaled_value))
								  : static_cast<std::uint64_t>(scaled_value);
	std::string digits = std::to_string(mag);
	if (digits.size() <= decimals) {
		digits.insert(0, static_cast<std::size_t>(decimals) + 1U - digits.size(), '0');
	}
	const std::size_t split = digits.size() - decimals;
	return (negative ? "-" : "") + digits.substr(0, split) + "." + digits.substr(split);
}

void assert_levels_invariants(const example::Levels& levels) {
	std::int64_t prev_price = -1;
	for (const auto& [price, count] : levels) {
		EXPECT_GE(price, 0);
		EXPECT_LE(price, 10000);
		EXPECT_GT(count, 0);
		EXPECT_GT(price, prev_price);
		prev_price = price;
	}
}

} // namespace

TEST(OrderbookExample, SeededSessionsPreservePositivityOrderEquivalenceAndAtomicity) {
	OrderbookRng rng{0x4B414C5348494F42ULL};
	using Snapshot = std::vector<std::array<std::string, 2>>;

	for (std::size_t session = 0; session < 200; ++session) {
		example::Levels expected_yes;
		example::Levels expected_no;
		Snapshot init_yes;
		Snapshot init_no;

		const std::size_t initial_levels = static_cast<std::size_t>(rng.next() % 8U);
		for (std::size_t k = 0; k < initial_levels; ++k) {
			const std::int64_t price = static_cast<std::int64_t>(rng.next() % 10001U);
			const std::int64_t count = static_cast<std::int64_t>(rng.next() % 5000U);
			const bool is_yes = (rng.next() & 1U) == 0U;
			(is_yes ? init_yes : init_no)
				.push_back({format_fixed(price, 4U), format_fixed(count, 2U)});
			example::Levels& ref = is_yes ? expected_yes : expected_no;
			if (count > 0) {
				ref[price] = count;
			} else {
				ref.erase(price);
			}
		}

		example::Orderbooks books;
		kalshi::ws::Update<kalshi::ws::OrderbookSnapshot> snapshot{};
		snapshot.msg.market_ticker = "KXPROP";
		snapshot.msg.yes_dollars_fp = init_yes;
		snapshot.msg.no_dollars_fp = init_no;
		const example::Orderbooks::Change loaded = books.consume(snapshot);
		ASSERT_NE(loaded.book, nullptr);
		ASSERT_FALSE(loaded.needs_snapshot);
		EXPECT_EQ(loaded.book->yes, expected_yes);
		EXPECT_EQ(loaded.book->no, expected_no);

		for (std::size_t step = 0; step < 40; ++step) {
			const bool is_yes = (rng.next() & 1U) == 0U;
			const std::int64_t price = static_cast<std::int64_t>((rng.next() % 25U) * 400U);
			const std::int64_t delta_val = static_cast<std::int64_t>(rng.next() % 4001U) - 2000;
			kalshi::ws::Update<kalshi::ws::OrderbookDelta> delta{};
			delta.msg.market_ticker = "KXPROP";
			delta.msg.side = is_yes ? kalshi::Side::Yes : kalshi::Side::No;
			delta.msg.price_dollars = format_fixed(price, 4U);
			delta.msg.delta_fp = format_fixed(delta_val, 2U);

			example::Levels& ref = is_yes ? expected_yes : expected_no;
			const std::int64_t next_count = (ref.contains(price) ? ref.at(price) : 0) + delta_val;
			if (next_count <= 0) {
				ref.erase(price);
			} else {
				ref[price] = next_count;
			}

			const example::Orderbooks::Change applied = books.consume(delta);
			ASSERT_NE(applied.book, nullptr);
			ASSERT_FALSE(applied.needs_snapshot);
			EXPECT_EQ(applied.book->yes, expected_yes);
			EXPECT_EQ(applied.book->no, expected_no);
			assert_levels_invariants(applied.book->yes);
			assert_levels_invariants(applied.book->no);
		}

		// Snapshot-vs-delta equivalence: loading the final state directly matches delta replay.
		Snapshot final_yes;
		for (const auto& [price, count] : expected_yes) {
			final_yes.push_back({format_fixed(price, 4U), format_fixed(count, 2U)});
		}
		example::Levels direct_yes;
		ASSERT_TRUE(example::load(direct_yes, final_yes));
		EXPECT_EQ(direct_yes, expected_yes);

		// Invalid delta leaves apply_delta atomic and drops the tracked book for snapshot recovery.
		example::Levels atomic_copy = expected_yes;
		EXPECT_FALSE(example::apply_delta(atomic_copy, "1.0001", "1.00"));
		EXPECT_EQ(atomic_copy, expected_yes);

		kalshi::ws::Update<kalshi::ws::OrderbookDelta> bad_delta{};
		bad_delta.msg.market_ticker = "KXPROP";
		bad_delta.msg.side = kalshi::Side::Yes;
		bad_delta.msg.price_dollars = "1.0001";
		bad_delta.msg.delta_fp = "1.00";
		const example::Orderbooks::Change failed = books.consume(bad_delta);
		EXPECT_TRUE(failed.needs_snapshot);
		EXPECT_EQ(failed.book, nullptr);
	}
}
