#include "kalshi/fixed_point.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <string_view>

TEST(FixedPoint, PreservesWireRepresentation) {
	const kalshi::Result<kalshi::FixedPoint> value = kalshi::FixedPoint::parse("0.5600");
	ASSERT_TRUE(value.has_value());
	EXPECT_EQ(value->wire(), "0.5600");
}

TEST(FixedPoint, ConvertsOnlyAtAnExactRequestedScale) {
	const kalshi::Result<kalshi::FixedPoint> dollars = kalshi::FixedPoint::parse("0.5600");
	ASSERT_TRUE(dollars.has_value());
	const kalshi::Result<std::int64_t> cents = dollars->scaled_integer(2);
	ASSERT_TRUE(cents.has_value());
	EXPECT_EQ(*cents, 56);

	const kalshi::Result<kalshi::FixedPoint> subcent = kalshi::FixedPoint::parse("0.560001");
	ASSERT_TRUE(subcent.has_value());
	const kalshi::Result<std::int64_t> lossy = subcent->scaled_integer(2);
	ASSERT_FALSE(lossy.has_value());
	EXPECT_EQ(lossy.error().code, kalshi::ErrorCode::InvalidRequest);
}

TEST(FixedPoint, HandlesSignedCountsAndRejectsInvalidOrOverflowingValues) {
	const kalshi::Result<kalshi::FixedPoint> count = kalshi::FixedPoint::parse("-2.50");
	ASSERT_TRUE(count.has_value());
	const kalshi::Result<std::int64_t> hundredths = count->scaled_integer(2);
	ASSERT_TRUE(hundredths.has_value());
	EXPECT_EQ(*hundredths, -250);
	EXPECT_FALSE(count->scaled_integer(0).has_value());

	EXPECT_FALSE(kalshi::FixedPoint::parse("1e-2").has_value());
	EXPECT_FALSE(kalshi::FixedPoint::parse("1.").has_value());
	const kalshi::Result<kalshi::FixedPoint> huge =
		kalshi::FixedPoint::parse("999999999999999999999999.00");
	ASSERT_TRUE(huge.has_value());
	EXPECT_FALSE(huge->scaled_integer(2).has_value());
}

TEST(FixedPoint, AMovedFromValueFailsToConvert) {
	kalshi::FixedPoint value = kalshi::FixedPoint::parse("12345678901234567890.5").value();
	const kalshi::FixedPoint moved = std::move(value);
	EXPECT_EQ(moved.wire(), "12345678901234567890.5");
	// A moved-from heap string is empty in libstdc++, libc++, and MSVC's STL.
	// NOLINTBEGIN(bugprone-use-after-move): moved-from must stay safe
	ASSERT_TRUE(value.wire().empty());
	const kalshi::Result<std::int64_t> converted = value.scaled_integer(2);
	// NOLINTEND(bugprone-use-after-move)
	ASSERT_FALSE(converted.has_value());
	EXPECT_EQ(converted.error().code, kalshi::ErrorCode::InvalidRequest);

	// Small strings live in SSO buffers; move must still clear them.
	kalshi::FixedPoint short_val = kalshi::FixedPoint::parse("0.50").value();
	kalshi::FixedPoint target = kalshi::FixedPoint::parse("1.25").value();
	target = std::move(short_val);
	EXPECT_EQ(target.wire(), "0.50");
	// NOLINTBEGIN(bugprone-use-after-move): moved-from must stay empty
	EXPECT_TRUE(short_val.wire().empty());
	EXPECT_FALSE(short_val.scaled_integer(2).has_value());
	// NOLINTEND(bugprone-use-after-move)
}

TEST(FixedPoint, HandlesInt64BoundariesScaleLimitsAndMalformedInputs) {
	// INT64_MAX = 9223372036854775807, INT64_MIN = -9223372036854775808
	const kalshi::Result<kalshi::FixedPoint> max_val =
		kalshi::FixedPoint::parse("92233720368547758.07");
	ASSERT_TRUE(max_val.has_value());
	const kalshi::Result<std::int64_t> max_scaled = max_val->scaled_integer(2);
	ASSERT_TRUE(max_scaled.has_value());
	EXPECT_EQ(*max_scaled, std::numeric_limits<std::int64_t>::max());

	const kalshi::Result<kalshi::FixedPoint> min_val =
		kalshi::FixedPoint::parse("-92233720368547758.08");
	ASSERT_TRUE(min_val.has_value());
	const kalshi::Result<std::int64_t> min_scaled = min_val->scaled_integer(2);
	ASSERT_TRUE(min_scaled.has_value());
	EXPECT_EQ(*min_scaled, std::numeric_limits<std::int64_t>::min());

	const kalshi::Result<kalshi::FixedPoint> over_max =
		kalshi::FixedPoint::parse("92233720368547758.08");
	ASSERT_TRUE(over_max.has_value());
	EXPECT_FALSE(over_max->scaled_integer(2).has_value());

	const kalshi::Result<kalshi::FixedPoint> under_min =
		kalshi::FixedPoint::parse("-92233720368547758.09");
	ASSERT_TRUE(under_min.has_value());
	EXPECT_FALSE(under_min->scaled_integer(2).has_value());

	const kalshi::Result<kalshi::FixedPoint> neg_zero = kalshi::FixedPoint::parse("-0.00");
	ASSERT_TRUE(neg_zero.has_value());
	const kalshi::Result<std::int64_t> zero_scaled = neg_zero->scaled_integer(2);
	ASSERT_TRUE(zero_scaled.has_value());
	EXPECT_EQ(*zero_scaled, 0);
	EXPECT_FALSE(neg_zero->scaled_integer(19).has_value());

	for (const std::string_view invalid : {"", "-", ".5", "+1.0", "1.2.3", " 1.0"}) {
		EXPECT_FALSE(kalshi::FixedPoint::parse(invalid).has_value()) << invalid;
	}
}
