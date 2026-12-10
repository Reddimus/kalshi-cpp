#include "kalshi/helpers.hpp"
#include "kalshi/pagination.hpp"

#include <chrono>
#include <cstddef>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

TEST(Helpers, CentsAndContractsConvertOnlyWhenExact) {
	EXPECT_EQ(kalshi::to_cents("0.5600").value(), 56);
	EXPECT_EQ(kalshi::to_cents("1").value(), 100);
	EXPECT_FALSE(kalshi::to_cents("0.5650").has_value()); // sub-cent tick
	EXPECT_FALSE(kalshi::to_cents("abc").has_value());
	EXPECT_EQ(kalshi::to_contracts("10.00").value(), 10);
	EXPECT_FALSE(kalshi::to_contracts("2.50").has_value());
}

TEST(Helpers, TimestampsParseUtcFractionsAndOffsets) {
	using std::chrono::milliseconds;
	const kalshi::Result<kalshi::Timestamp> utc = kalshi::parse_timestamp("2026-09-25T14:00:00Z");
	ASSERT_TRUE(utc.has_value());
	EXPECT_EQ(utc->time_since_epoch(), milliseconds{1790344800000});

	const kalshi::Result<kalshi::Timestamp> micros =
		kalshi::parse_timestamp("2026-09-25T14:00:00.123456Z");
	ASSERT_TRUE(micros.has_value());
	EXPECT_EQ(micros->time_since_epoch(), milliseconds{1790344800123});

	const kalshi::Result<kalshi::Timestamp> offset =
		kalshi::parse_timestamp("2026-09-25T10:00:00.5-04:00");
	ASSERT_TRUE(offset.has_value());
	EXPECT_EQ(offset->time_since_epoch(), milliseconds{1790344800500});
}

TEST(Helpers, MalformedTimestampsFail) {
	for (const char* text :
		 {"", "2026-09-25", "2026-13-01T00:00:00Z", "2026-02-30T00:00:00Z", "2026-09-25T24:00:00Z",
		  "2026-09-25T14:00:00", "2026-09-25T14:00:00.Z", "2026-09-25T14:00:00+0400",
		  "2026-09-25T14:00:00Zjunk", "2026-09-25T-1:00:00Z", "2026-09-25T10:-5:00Z",
		  "-001-09-25T10:00:00Z", "2026-09-25T10:00:00+-1:00", "2026-09-25T+1:00:00Z"}) {
		EXPECT_FALSE(kalshi::parse_timestamp(text).has_value()) << text;
	}
}

TEST(Helpers, DirectionsFollowExposure) {
	EXPECT_EQ(kalshi::outcome_side(kalshi::Side::Yes, kalshi::Action::Buy),
			  kalshi::OutcomeSide::Yes);
	EXPECT_EQ(kalshi::outcome_side(kalshi::Side::No, kalshi::Action::Sell),
			  kalshi::OutcomeSide::Yes);
	EXPECT_EQ(kalshi::outcome_side(kalshi::Side::No, kalshi::Action::Buy), kalshi::OutcomeSide::No);
	EXPECT_EQ(kalshi::book_side(kalshi::Side::Yes, kalshi::Action::Sell), kalshi::BookSide::Ask);
	EXPECT_EQ(kalshi::book_side(kalshi::Side::Yes, kalshi::Action::Buy), kalshi::BookSide::Bid);
	EXPECT_EQ(kalshi::outcome_side(kalshi::Side::Unknown, kalshi::Action::Buy),
			  kalshi::OutcomeSide::Unknown);
	EXPECT_EQ(kalshi::book_side(kalshi::Side::No, kalshi::Action::Unknown),
			  kalshi::BookSide::Unknown);
}

namespace {

struct Page {
	std::vector<int> items;
	std::string cursor;
};

} // namespace

// A cursor that does not advance, and one that cycles through two values.
TEST(Helpers, CollectPagesRejectsRepeatedCursors) {
	for (const std::vector<std::string>& cursors :
		 {std::vector<std::string>{"same"}, std::vector<std::string>{"a", "b"}}) {
		std::size_t calls = 0;
		const kalshi::Result<std::vector<int>> items = kalshi::collect_pages(
			[&](std::string_view) {
				return kalshi::Result<Page>{Page{{1}, cursors[calls++ % cursors.size()]}};
			},
			&Page::items, 4);
		ASSERT_FALSE(items);
		EXPECT_EQ(items.error().code, kalshi::ErrorCode::ParseError);
		EXPECT_EQ(calls, cursors.size() + 1);
	}
}

TEST(Helpers, CollectPagesHonorsMaxPages) {
	int calls = 0;
	const kalshi::Result<std::vector<int>> items = kalshi::collect_pages(
		[&](std::string_view) {
			++calls;
			return kalshi::Result<Page>{Page{{calls}, "c" + std::to_string(calls)}};
		},
		&Page::items, 3);
	ASSERT_TRUE(items.has_value());
	EXPECT_EQ(*items, (std::vector<int>{1, 2, 3}));
}

TEST(Helpers, CollectPagesSupportsIncentiveNextCursor) {
	int calls = 0;
	std::vector<std::string> requested;
	const kalshi::Result<std::vector<kalshi::IncentiveProgram>> items = kalshi::collect_pages(
		[&](std::string_view cursor) -> kalshi::Result<kalshi::GetIncentiveProgramsResponse> {
			requested.emplace_back(cursor);
			++calls;
			return kalshi::GetIncentiveProgramsResponse{
				{kalshi::IncentiveProgram{.id = std::to_string(calls)}},
				calls == 1 ? std::optional<std::string>{"next"} : std::nullopt};
		},
		&kalshi::GetIncentiveProgramsResponse::incentive_programs);
	ASSERT_TRUE(items);
	ASSERT_EQ(items->size(), 2u);
	EXPECT_EQ((*items)[0].id, "1");
	EXPECT_EQ((*items)[1].id, "2");
	EXPECT_EQ(requested, (std::vector<std::string>{"", "next"}));
}

TEST(Helpers, LeapSecondsCannotSilentlyBecomeAnotherInstant) {
	for (const char* text : {"2026-01-01T12:34:60Z", "2016-12-31T23:59:60Z",
							 "2016-12-31T15:59:60-08:00", "2016-12-31T23:59:60.123Z"}) {
		const kalshi::Result<kalshi::Timestamp> result = kalshi::parse_timestamp(text);
		ASSERT_FALSE(result) << text;
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::ParseError);
	}
}

TEST(Pagination, CollectPagesHandlesOptionalItemContainers) {
	int calls = 0;
	const kalshi::Result<std::vector<kalshi::StructuredTarget>> collected = kalshi::collect_pages(
		[&](std::string_view cursor) -> kalshi::Result<kalshi::GetStructuredTargetsResponse> {
			++calls;
			if (calls == 1) {
				EXPECT_TRUE(cursor.empty());
				return kalshi::GetStructuredTargetsResponse{
					.structured_targets =
						std::vector<kalshi::StructuredTarget>{{.id = "t1"}, {.id = "t2"}},
					.cursor = "c1"};
			}
			if (calls == 2) {
				EXPECT_EQ(cursor, "c1");
				return kalshi::GetStructuredTargetsResponse{.structured_targets = std::nullopt,
															.cursor = "c2"};
			}
			EXPECT_EQ(cursor, "c2");
			return kalshi::GetStructuredTargetsResponse{
				.structured_targets = std::vector<kalshi::StructuredTarget>{{.id = "t3"}},
				.cursor = std::nullopt};
		},
		&kalshi::GetStructuredTargetsResponse::structured_targets);
	ASSERT_TRUE(collected.has_value()) << collected.error().message;
	ASSERT_EQ(collected->size(), 3U);
	EXPECT_EQ((*collected)[0].id, "t1");
	EXPECT_EQ((*collected)[1].id, "t2");
	EXPECT_EQ((*collected)[2].id, "t3");

	const kalshi::Result<std::vector<kalshi::StructuredTarget>> single = kalshi::collect_pages(
		[](std::string_view) -> kalshi::Result<kalshi::GetStructuredTargetsResponse> {
			return kalshi::GetStructuredTargetsResponse{
				.structured_targets = std::vector<kalshi::StructuredTarget>{{.id = "only"}},
				.cursor = std::nullopt};
		},
		&kalshi::GetStructuredTargetsResponse::structured_targets);
	ASSERT_TRUE(single.has_value());
	ASSERT_EQ(single->size(), 1U);
	EXPECT_EQ((*single)[0].id, "only");

	const kalshi::Result<std::vector<kalshi::StructuredTarget>> empty = kalshi::collect_pages(
		[](std::string_view) -> kalshi::Result<kalshi::GetStructuredTargetsResponse> {
			return kalshi::GetStructuredTargetsResponse{.structured_targets = std::nullopt,
														.cursor = std::nullopt};
		},
		&kalshi::GetStructuredTargetsResponse::structured_targets);
	ASSERT_TRUE(empty.has_value());
	EXPECT_TRUE(empty->empty());

	// Error on page 2 propagates immediately; max_pages = 0 stops without fetching.
	int err_calls = 0;
	const kalshi::Result<std::vector<kalshi::StructuredTarget>> failed = kalshi::collect_pages(
		[&](std::string_view) -> kalshi::Result<kalshi::GetStructuredTargetsResponse> {
			++err_calls;
			if (err_calls == 1) {
				return kalshi::GetStructuredTargetsResponse{
					.structured_targets = std::vector<kalshi::StructuredTarget>{{.id = "t1"}},
					.cursor = "c1"};
			}
			return std::unexpected(kalshi::Error::network("boom"));
		},
		&kalshi::GetStructuredTargetsResponse::structured_targets);
	ASSERT_FALSE(failed.has_value());
	EXPECT_EQ(failed.error().code, kalshi::ErrorCode::NetworkError);

	int zero_calls = 0;
	const kalshi::Result<std::vector<kalshi::StructuredTarget>> capped = kalshi::collect_pages(
		[&](std::string_view) -> kalshi::Result<kalshi::GetStructuredTargetsResponse> {
			++zero_calls;
			return kalshi::GetStructuredTargetsResponse{};
		},
		&kalshi::GetStructuredTargetsResponse::structured_targets, 0);
	ASSERT_TRUE(capped.has_value());
	EXPECT_TRUE(capped->empty());
	EXPECT_EQ(zero_calls, 0);
}
