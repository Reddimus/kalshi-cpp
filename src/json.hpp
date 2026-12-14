#pragma once

// Private JSON support. Glaze stays out of installed headers.

#include "kalshi/raw_json.hpp"

#include <array>
#include <concepts>
#include <cstddef>
#include <glaze/core/feature_test.hpp>
#include <glaze/glaze.hpp>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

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

template <typename T>
struct IsOptional : std::false_type {};

template <typename T>
struct IsOptional<std::optional<T>> : std::true_type {};

template <typename T>
struct IsVector : std::false_type {};

template <typename T, typename Alloc>
struct IsVector<std::vector<T, Alloc>> : std::true_type {};

template <typename T>
struct IsStdArray : std::false_type {};

template <typename T, std::size_t N>
struct IsStdArray<std::array<T, N>> : std::true_type {};

template <typename T>
struct IsMap : std::false_type {};

template <typename K, typename V, typename Comp, typename Alloc>
struct IsMap<std::map<K, V, Comp, Alloc>> : std::true_type {};

template <typename K, typename V, typename Hash, typename Eq, typename Alloc>
struct IsMap<std::unordered_map<K, V, Hash, Eq, Alloc>> : std::true_type {};

template <typename T>
concept ReflectedJsonStruct =
	std::is_aggregate_v<std::remove_cvref_t<T>> && glz::reflectable<std::remove_cvref_t<T>> &&
	!std::same_as<std::remove_cvref_t<T>, RawJson> && !IsStdArray<std::remove_cvref_t<T>>::value;

template <typename T>
[[nodiscard]] constexpr bool has_raw_json() noexcept;

template <ReflectedJsonStruct T, std::size_t... Is>
[[nodiscard]] constexpr bool struct_has_raw_json(std::index_sequence<Is...>) noexcept {
	return (has_raw_json<std::remove_cvref_t<glz::field_t<T, Is>>>() || ...);
}

template <typename T>
[[nodiscard]] constexpr bool has_raw_json() noexcept {
	using Plain = std::remove_cvref_t<T>;
	if constexpr (std::same_as<Plain, RawJson>) {
		return true;
	} else if constexpr (IsOptional<Plain>::value || IsVector<Plain>::value ||
						 IsStdArray<Plain>::value) {
		return has_raw_json<typename Plain::value_type>();
	} else if constexpr (IsMap<Plain>::value) {
		return has_raw_json<typename Plain::mapped_type>();
	} else if constexpr (ReflectedJsonStruct<Plain>) {
		return struct_has_raw_json<Plain>(std::make_index_sequence<glz::reflect<Plain>::size>{});
	} else {
		return false;
	}
}

template <typename T>
void collect_raw_json_paths(std::string_view prefix, std::vector<std::string>& out);

template <ReflectedJsonStruct T, std::size_t I>
void collect_field_raw_json_paths(std::string_view prefix, std::vector<std::string>& out) {
	using Field = std::remove_cvref_t<glz::field_t<T, I>>;
	if constexpr (has_raw_json<Field>()) {
		constexpr std::string_view key = glz::reflect<T>::keys[I];
		std::string child;
		child.reserve(prefix.size() + (prefix.empty() ? 0U : 1U) + key.size());
		if (!prefix.empty()) {
			child.append(prefix);
			child.push_back('.');
		}
		child.append(key);
		collect_raw_json_paths<Field>(child, out);
	}
}

template <ReflectedJsonStruct T, std::size_t... Is>
void collect_struct_raw_json_paths(std::string_view prefix, std::vector<std::string>& out,
								   std::index_sequence<Is...>) {
	(collect_field_raw_json_paths<T, Is>(prefix, out), ...);
}

template <typename T>
void collect_raw_json_paths(std::string_view prefix, std::vector<std::string>& out) {
	using Plain = std::remove_cvref_t<T>;
	if constexpr (!has_raw_json<Plain>()) {
		return;
	} else if constexpr (std::same_as<Plain, RawJson>) {
		if (!prefix.empty()) {
			out.emplace_back(prefix);
		}
	} else if constexpr (IsOptional<Plain>::value || IsVector<Plain>::value ||
						 IsStdArray<Plain>::value) {
		collect_raw_json_paths<typename Plain::value_type>(prefix, out);
	} else if constexpr (IsMap<Plain>::value) {
		std::string child;
		child.reserve(prefix.size() + (prefix.empty() ? 1U : 2U));
		if (!prefix.empty()) {
			child.append(prefix);
			child.push_back('.');
		}
		child.push_back('*');
		collect_raw_json_paths<typename Plain::mapped_type>(child, out);
	} else if constexpr (ReflectedJsonStruct<Plain>) {
		collect_struct_raw_json_paths<Plain>(prefix, out,
											 std::make_index_sequence<glz::reflect<Plain>::size>{});
	}
}

struct RawJsonPathTable {
	std::vector<std::string> storage;
	std::vector<std::string_view> views;

	explicit RawJsonPathTable(std::vector<std::string> paths) : storage(std::move(paths)) {
		views.reserve(storage.size());
		for (const std::string& path : storage) {
			views.emplace_back(path);
		}
	}
	RawJsonPathTable(const RawJsonPathTable&) = delete;
	RawJsonPathTable& operator=(const RawJsonPathTable&) = delete;
};

/// Member key paths inside `T` whose leaf type is `kalshi::RawJson`, computed
/// once per type via Glaze reflection. Types without any `RawJson` field return
/// an empty span without instantiating storage.
template <typename T>
[[nodiscard]] std::span<const std::string_view> raw_json_paths() {
	if constexpr (!has_raw_json<T>()) {
		return {};
	} else {
		static const RawJsonPathTable table{[] {
			std::vector<std::string> paths;
			collect_raw_json_paths<T>({}, paths);
			return paths;
		}()};
		return table.views;
	}
}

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
	static constexpr auto read = [](kalshi::RawJson& value, const glz::raw_json_view& raw) {
		value.text = raw.str;
	};
	static constexpr auto write = [](const kalshi::RawJson& value) {
		return glz::raw_json_view{value.text.empty() ? std::string_view{"null"}
													 : std::string_view{value.text}};
	};
	static constexpr auto value = glz::custom<read, write>; // auto-ok: Glaze wrapper type
};
