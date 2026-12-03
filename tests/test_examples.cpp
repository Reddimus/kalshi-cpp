#include <array>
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
