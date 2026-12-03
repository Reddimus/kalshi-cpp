#pragma once

// Private JSON support. Glaze stays out of installed headers.

#include "kalshi/raw_json.hpp"

#include <glaze/core/feature_test.hpp>
#include <glaze/glaze.hpp>
#include <string>
#include <string_view>
#include <type_traits>

// Another project may have declared an older Glaze through FetchContent first.
#if !defined(glaze_v8_3_0_tuple)
#error "kalshi-cpp requires Glaze 8.3 or newer"
#endif

namespace kalshi::detail {

struct JsonReadOptions : glz::opts {
	bool validate_skipped{true};
	bool validate_trailing_whitespace{true};
};

inline constexpr JsonReadOptions kJsonReadOptions{{.error_on_unknown_keys = false}};

/// Whether a string read produced its value. Without a null terminator, a
/// string that ends the buffer reports `end_reached` after reading it whole;
/// the code stays on `ctx` so Glaze can settle it at the top level.
[[nodiscard]] inline bool string_was_read(const auto& ctx) noexcept {
	return !bool(ctx.error) || ctx.error == glz::error_code::end_reached;
}

/// Whether a raw JSON string slice contains a backslash escape or control byte
/// that needs Glaze's std::string reader instead of a string_view slice.
[[nodiscard]] inline bool needs_json_unescape(std::string_view raw) noexcept {
	for (const char ch : raw) {
		if (ch == '\\' || static_cast<unsigned char>(ch) < 0x20U) {
			return true;
		}
	}
	return false;
}

/// Parses a JSON string into an enum without allocating when the string is
/// unescaped, falling back to Glaze's std::string reader for escapes or control
/// bytes so JSON validation matches it exactly.
template <auto Opts, typename Enum, typename Parser>
inline void parse_enum_string(Enum& value, Parser&& parser, auto&& ctx, auto&& it, auto&& end) {
	using Iterator = std::decay_t<decltype(it)>;
	const Iterator saved = it;
	std::string_view raw{};
	glz::parse<glz::JSON>::op<Opts>(raw, ctx, it, end);
	if (!string_was_read(ctx)) {
		return;
	}
	if (!needs_json_unescape(raw)) {
		value = parser(raw);
		return;
	}
	it = saved;
	ctx.error = glz::error_code::none;
	std::string unescaped{};
	glz::parse<glz::JSON>::op<Opts>(unescaped, ctx, it, end);
	if (string_was_read(ctx)) {
		value = parser(unescaped);
	}
}

} // namespace kalshi::detail

template <>
struct glz::meta<kalshi::RawJson> {
	static constexpr auto read = [](kalshi::RawJson& value,
									const glz::raw_json_view& raw) { // auto-ok
		value.text = raw.str;
	};
	static constexpr auto write = [](const kalshi::RawJson& value) { // auto-ok
		return glz::raw_json_view{value.text.empty() ? std::string_view{"null"}
													 : std::string_view{value.text}};
	};
	static constexpr auto value = glz::custom<read, write>; // auto-ok: Glaze wrapper type
};
