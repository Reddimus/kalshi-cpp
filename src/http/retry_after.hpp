#pragma once

#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace kalshi::detail {

/// Reads a delta-seconds `Retry-After` value. HTTP dates, negative numbers, and
/// values of 2^31 seconds or more read as unset, so converting the result to
/// milliseconds cannot overflow.
[[nodiscard]] inline std::optional<std::chrono::seconds>
parse_retry_after(std::optional<std::string_view> value) noexcept {
	if (!value) {
		return std::nullopt;
	}
	std::int32_t seconds = 0;
	const char* end = value->data() + value->size();
	const std::from_chars_result parsed = std::from_chars(value->data(), end, seconds);
	if (parsed.ec != std::errc{} || parsed.ptr != end || seconds < 0) {
		return std::nullopt;
	}
	return std::chrono::seconds{seconds};
}

} // namespace kalshi::detail
