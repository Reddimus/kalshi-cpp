#include "kalshi/fixed_point.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <string_view>

TEST(FixedPoint, ConvertsOnlyAtAnExactRequestedScale) {
	const kalshi::Result<kalshi::FixedPoint> dollars = kalshi::FixedPoint::parse("0.5600");
	ASSERT_TRUE(dollars.has_value());
	EXPECT_EQ(dollars->wire(), "0.5600"); // the wire text is kept as sent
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

namespace {

class FixedPointRng {
public:
	explicit constexpr FixedPointRng(std::uint64_t seed) noexcept : state_(seed) {}

	[[nodiscard]] constexpr std::uint64_t next() noexcept {
		std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
		z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
		return z ^ (z >> 31U);
	}

private:
	std::uint64_t state_;
};

std::string format_scaled(std::int64_t value, std::uint8_t scale,
						  std::size_t extra_trailing_zeros) {
	const bool negative = value < 0;
	const std::uint64_t magnitude = negative
										? (std::uint64_t{0} - static_cast<std::uint64_t>(value))
										: static_cast<std::uint64_t>(value);
	std::string digits = std::to_string(magnitude);
	if (scale == 0U && extra_trailing_zeros == 0U) {
		return negative ? ("-" + digits) : digits;
	}
	if (digits.size() <= scale) {
		digits.insert(0, static_cast<std::size_t>(scale) + 1U - digits.size(), '0');
	}
	const std::size_t split = digits.size() - scale;
	std::string text;
	text.reserve(digits.size() + extra_trailing_zeros + 2U);
	if (negative) {
		text.push_back('-');
	}
	text.append(digits, 0, split);
	text.push_back('.');
	text.append(digits, split, scale);
	text.append(extra_trailing_zeros, '0');
	return text;
}

} // namespace

TEST(FixedPoint, SeededPropertiesHoldForRoundTripNoRoundingMonotonicityAndOverflow) {
	FixedPointRng rng{0x4B414C5348494650ULL};
	constexpr std::int64_t kMax = (std::numeric_limits<std::int64_t>::max)();
	constexpr std::int64_t kMin = (std::numeric_limits<std::int64_t>::min)();

	for (std::size_t i = 0; i < 1500; ++i) {
		std::int64_t value = 0;
		if (i == 0) {
			value = kMax;
		} else if (i == 1) {
			value = kMin;
		} else if (i == 2) {
			value = 0;
		} else {
			const std::uint64_t bits = rng.next();
			const unsigned shift = 1U + static_cast<unsigned>(rng.next() % 63U);
			const std::int64_t mag = static_cast<std::int64_t>(bits >> shift);
			value = (rng.next() & 1U) == 0U ? mag : -mag;
		}
		const std::uint8_t scale = static_cast<std::uint8_t>(rng.next() % 19U);
		const std::size_t pad = static_cast<std::size_t>(rng.next() % 4U);
		const std::string text = format_scaled(value, scale, pad);

		const kalshi::Result<kalshi::FixedPoint> parsed = kalshi::FixedPoint::parse(text);
		ASSERT_TRUE(parsed.has_value()) << text;
		EXPECT_EQ(parsed->wire(), text);

		const kalshi::Result<std::int64_t> roundtrip = parsed->scaled_integer(scale);
		ASSERT_TRUE(roundtrip.has_value()) << text << " scale=" << static_cast<int>(scale);
		EXPECT_EQ(*roundtrip, value);

		// Scaling down never rounds: exact iff divisible by 10.
		if (scale > 0U) {
			const kalshi::Result<std::int64_t> coarser =
				parsed->scaled_integer(static_cast<std::uint8_t>(scale - 1U));
			if (value % 10 == 0) {
				ASSERT_TRUE(coarser.has_value()) << text;
				EXPECT_EQ(*coarser, value / 10);
			} else {
				ASSERT_FALSE(coarser.has_value()) << text;
				EXPECT_EQ(coarser.error().code, kalshi::ErrorCode::InvalidRequest);
			}
		}

		// Scaling up multiplies by 10 or fails closed on int64 overflow / scale > 18.
		const kalshi::Result<std::int64_t> finer =
			parsed->scaled_integer(static_cast<std::uint8_t>(scale + 1U));
		const bool fits_finer = scale < 18U && value <= kMax / 10 && value >= kMin / 10;
		if (fits_finer) {
			ASSERT_TRUE(finer.has_value()) << text;
			EXPECT_EQ(*finer, value * 10);
		} else {
			ASSERT_FALSE(finer.has_value()) << text;
			EXPECT_EQ(finer.error().code, kalshi::ErrorCode::InvalidRequest);
		}

		// Negation symmetry for all values except INT64_MIN.
		if (value != kMin) {
			const std::string negated_text = format_scaled(-value, scale, 0U);
			const kalshi::Result<kalshi::FixedPoint> negated =
				kalshi::FixedPoint::parse(negated_text);
			ASSERT_TRUE(negated.has_value());
			EXPECT_EQ(negated->scaled_integer(scale).value(), -value);
		}
	}

	// Monotonicity across 500 random ordered pairs at random valid scales.
	for (std::size_t i = 0; i < 500; ++i) {
		const std::uint8_t scale = static_cast<std::uint8_t>(rng.next() % 19U);
		const std::int64_t a = static_cast<std::int64_t>(rng.next());
		const std::int64_t b = static_cast<std::int64_t>(rng.next());
		const std::int64_t sa =
			kalshi::FixedPoint::parse(format_scaled(a, scale, 0U))->scaled_integer(scale).value();
		const std::int64_t sb =
			kalshi::FixedPoint::parse(format_scaled(b, scale, 0U))->scaled_integer(scale).value();
		EXPECT_EQ(a < b, sa < sb);
		EXPECT_EQ(a == b, sa == sb);
	}
}
