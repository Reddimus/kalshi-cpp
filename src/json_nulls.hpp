#pragma once

#include <span>
#include <string>
#include <string_view>

namespace kalshi::detail {

/// Drops object members whose value is null, at any depth, so they read as
/// absent; nulls inside arrays are kept. Non-null values at member paths listed
/// in `preserve_paths` (dot-separated keys, with `*` matching any map key) are
/// copied verbatim so free-form `RawJson` fields keep their inner nulls.
/// Kalshi sometimes sends null for fields its specs mark non-null, so parsers
/// retry with this after a parse fails.
/// Precondition: `json` is valid JSON (verified with `glz::validate_json()`).
[[nodiscard]] std::string strip_null_members(std::string_view json,
											 std::span<const std::string_view> preserve_paths = {});

} // namespace kalshi::detail
