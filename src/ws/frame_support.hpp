#pragma once

// Glaze helpers the generated wire.hpp builds on.

#include "kalshi/websocket.hpp"

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../json.hpp"
#include "../json_nulls.hpp"

namespace kalshi::detail {

inline constexpr JsonReadOptions kWsReadOptions{{.error_on_unknown_keys = false}};
inline constexpr JsonReadOptions kWsEnvelopeReadOptions{
	{.error_on_unknown_keys = false, .error_on_missing_keys = true}};
inline constexpr glz::opts kWsPartialOptions{.error_on_unknown_keys = false, .partial_read = true};

struct DataFrameEnvelope {
	std::int64_t sid{0};
	std::optional<std::int64_t> seq;
	std::optional<std::int64_t> id;
	std::optional<std::int64_t> sending_ts_ms;
	glz::raw_json_view msg;
};

struct PartialEnvelope {
	std::optional<std::int64_t> sid;
	std::optional<std::int64_t> seq;
	std::optional<std::int64_t> id;
};

/// A `subscribed` frame keeps its sid in `msg`.
struct PartialSubscribed {
	std::optional<std::int64_t> id;
	struct Msg {
		std::optional<std::int64_t> sid;
	};
	std::optional<Msg> msg;
};

template <typename T>
struct UnwrapOptional {
	using type = T;
};

template <typename T>
struct UnwrapOptional<std::optional<T>> {
	using type = T;
};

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

/// An enum whose `Unset` stands for the empty string on the wire.
template <typename T>
concept EnumWithUnset = std::is_enum_v<T> && requires { T::Unset; };

/// Whether an enum member holds a value this SDK knows. `Unknown`, the
/// value-initialized default, and `Unset`, the empty string, carry no content.
template <typename E>
	requires std::is_enum_v<E>
[[nodiscard]] constexpr bool enum_has_content(E value) noexcept {
	if constexpr (requires { E::Unknown; }) {
		static_assert(E{} == E::Unknown, "Unknown must be the value-initialized default");
	}
	if constexpr (EnumWithUnset<E>) {
		if (value == E::Unset) {
			return false;
		}
	}
	return value != E{};
}

template <typename T>
concept ReflectedWsStruct =
	std::is_aggregate_v<std::remove_cvref_t<T>> && glz::reflectable<std::remove_cvref_t<T>> &&
	!IsStdArray<std::remove_cvref_t<T>>::value;

[[nodiscard]] inline char trimmed_first_char(std::string_view raw) noexcept {
	const std::size_t first = raw.find_first_not_of(" \t\n\r");
	return first == std::string_view::npos ? '\0' : raw[first];
}

[[nodiscard]] inline bool is_non_empty_json_object(std::string_view raw) noexcept {
	constexpr std::string_view kWhitespace = " \t\n\r";
	const std::size_t first = raw.find_first_not_of(kWhitespace);
	if (first == std::string_view::npos || raw[first] != '{') {
		return false;
	}
	const std::size_t inner = raw.find_first_not_of(kWhitespace, first + 1);
	return inner != std::string_view::npos && raw[inner] != '}';
}

[[nodiscard]] inline bool raw_json_has_content(const RawJson& raw) noexcept {
	const char first = trimmed_first_char(raw.text);
	return first != '\0' && first != 'n';
}

/// Whether a raw JSON value is the empty string. No member of a message holds
/// one as content: tickers, IDs, prices, counts, and timestamps are never empty.
[[nodiscard]] inline bool is_empty_json_string(std::string_view raw) noexcept {
	constexpr std::string_view kWhitespace = " \t\n\r";
	const std::size_t first = raw.find_first_not_of(kWhitespace);
	return first != std::string_view::npos && raw.substr(first, 2) == R"("")" &&
		   raw.find_first_not_of(kWhitespace, first + 2) == std::string_view::npos;
}

template <ReflectedWsStruct T>
[[nodiscard]] inline bool struct_has_non_default(T& value);

template <typename Field>
[[nodiscard]] inline bool field_has_content(Field& field) {
	using Plain = std::remove_cvref_t<Field>;
	if constexpr (IsOptional<Plain>::value) {
		if (!field.has_value()) {
			return false;
		}
		using Inner = std::remove_cvref_t<typename UnwrapOptional<Plain>::type>;
		if constexpr (std::same_as<Inner, RawJson>) {
			return raw_json_has_content(*field);
		} else if constexpr (std::same_as<Inner, std::string>) {
			return !field->empty();
		} else if constexpr (std::is_enum_v<Inner>) {
			return enum_has_content(*field);
		} else if constexpr (ReflectedWsStruct<Inner>) {
			return struct_has_non_default(*field);
		} else {
			return true;
		}
	} else if constexpr (std::same_as<Plain, RawJson>) {
		return raw_json_has_content(field);
	} else if constexpr (std::same_as<Plain, std::string> || IsVector<Plain>::value) {
		return !field.empty();
	} else if constexpr (ReflectedWsStruct<Plain>) {
		return struct_has_non_default(field);
	} else if constexpr (std::is_enum_v<Plain>) {
		return enum_has_content(field);
	} else {
		return field != Plain{};
	}
}

template <ReflectedWsStruct T, std::size_t I = 0>
[[nodiscard]] inline bool struct_members_have_non_default(T& value) {
	if constexpr (I == glz::reflect<T>::size) {
		return false;
	} else {
		constexpr std::string_view kKey = glz::reflect<T>::keys[I];
		if constexpr (kKey != "event_type") {
			using Tie = decltype(glz::to_tie(value));
			Tie members = glz::to_tie(value);
			if (field_has_content(glz::get<I>(members))) {
				return true;
			}
		}
		return struct_members_have_non_default<T, I + 1>(value);
	}
}

template <ReflectedWsStruct T>
[[nodiscard]] inline bool struct_has_non_default(T& value) {
	return struct_members_have_non_default<T, 0>(value);
}

template <ReflectedWsStruct T>
[[nodiscard]] inline bool json_has_recognized_non_null(std::string_view raw);

template <ReflectedWsStruct T, std::size_t I = 0>
[[nodiscard]] inline bool json_member_is_recognized_non_null(std::string_view key,
															 std::string_view raw_value,
															 char first_char) {
	if constexpr (I == glz::reflect<T>::size) {
		return false;
	} else {
		constexpr std::string_view kFieldKey = glz::reflect<T>::keys[I];
		if constexpr (kFieldKey != "event_type") {
			if (key == kFieldKey) {
				using Field = std::remove_cvref_t<glz::field_t<T, I>>;
				using Inner = std::remove_cvref_t<typename UnwrapOptional<Field>::type>;
				if constexpr (ReflectedWsStruct<Inner>) {
					return first_char == '{' && json_has_recognized_non_null<Inner>(raw_value);
				} else if constexpr (std::is_enum_v<Inner>) {
					// Every known value differs from the default, so the struct
					// check decides; an unknown string reads as Unknown.
					return false;
				} else {
					return true;
				}
			}
		}
		return json_member_is_recognized_non_null<T, I + 1>(key, raw_value, first_char);
	}
}

template <ReflectedWsStruct T>
[[nodiscard]] inline bool json_has_recognized_non_null(std::string_view raw) {
	std::unordered_map<std::string, glz::raw_json_view> members;
	constexpr JsonReadOptions kMapOptions{
		{.null_terminated = false, .error_on_unknown_keys = false}};
	if (glz::read<kMapOptions>(members, raw)) {
		return false;
	}
	for (const std::pair<const std::string, glz::raw_json_view>& entry : members) {
		const char first = trimmed_first_char(entry.second.str);
		if (first == '\0' || first == 'n' || is_empty_json_string(entry.second.str)) {
			continue;
		}
		if (json_member_is_recognized_non_null<T>(entry.first, entry.second.str, first)) {
			return true;
		}
	}
	return false;
}

/// Whether `msg` carries a value for any member `T` knows. An explicit 0, false,
/// or [] is a value; null, "", and an enum value this SDK does not know are not.
template <ReflectedWsStruct T>
[[nodiscard]] inline bool has_recognized_content(T& msg, std::string_view msg_json) {
	if (struct_has_non_default(msg)) {
		return true;
	}
	return json_has_recognized_non_null<T>(msg_json);
}

/// Best-effort extraction of `sid`, `seq`, and `id` (each >= 1) from a malformed
/// frame so the registry can attach errors and resync streams. A `subscribed`
/// frame's sid is the one in its `msg`.
[[nodiscard]] inline PartialEnvelope partial_envelope(std::string_view type,
													  const std::string& json) {
	PartialEnvelope envelope;
	if (type == "subscribed") {
		// A partial read would stop at the end of `msg`, before an `id` after it.
		PartialSubscribed confirmation;
		(void)glz::read<kWsReadOptions>(confirmation, json);
		envelope.id = confirmation.id;
		envelope.sid = confirmation.msg ? confirmation.msg->sid : std::nullopt;
	} else {
		// Use kWsReadOptions (not kWsPartialOptions): malformed frames are rare,
		// kWsReadOptions applies JsonReadOptions's depth limit, recovers fields
		// after `msg`, and avoids a GCC 15 -O3 misoptimization on partial reads
		// into std::optional fields.
		(void)glz::read<kWsReadOptions>(envelope, json);
	}
	const auto drop_below_one = [](std::optional<std::int64_t>& value) {
		if (value && *value < 1) {
			value.reset();
		}
	};
	drop_below_one(envelope.sid);
	drop_below_one(envelope.seq);
	drop_below_one(envelope.id);
	return envelope;
}

/// Reads a data frame into ws::Update<T>, retrying msg without null members when
/// Kalshi sends null for a field its spec marks non-null.
template <typename T, bool RequireSeq = false>
[[nodiscard]] std::optional<WsMessage> read_update(const std::string& json) {
	DataFrameEnvelope envelope;
	if (glz::read<kWsEnvelopeReadOptions>(envelope, json) || envelope.sid < 1) {
		return std::nullopt;
	}
	if constexpr (RequireSeq) {
		if (!envelope.seq || *envelope.seq < 1) {
			return std::nullopt;
		}
	} else {
		if (envelope.seq && *envelope.seq < 1) {
			return std::nullopt;
		}
	}
	if (!is_non_empty_json_object(envelope.msg.str)) {
		return std::nullopt;
	}

	constexpr JsonReadOptions kWsMsgOptions{
		{.null_terminated = false, .error_on_unknown_keys = false}};
	ws::Update<T> update;
	std::string_view effective_msg = envelope.msg.str;
	std::string stripped_msg;
	if (glz::read<kWsMsgOptions>(update.msg, envelope.msg.str)) {
		if (glz::validate_json(json)) {
			return std::nullopt;
		}
		stripped_msg = strip_null_members(envelope.msg.str);
		update.msg = T{};
		if (glz::read<kWsMsgOptions>(update.msg, stripped_msg)) {
			return std::nullopt;
		}
		effective_msg = stripped_msg;
	}
	if (!has_recognized_content(update.msg, effective_msg)) {
		return std::nullopt;
	}
	update.sid = envelope.sid;
	update.seq = envelope.seq;
	update.id = envelope.id;
	update.sending_ts_ms = envelope.sending_ts_ms;
	return WsMessage{std::move(update)};
}

struct TypeField {
	std::string_view type;
};

struct EventTypeField {
	struct Msg {
		std::string_view event_type;
	} msg;
};

/// A frame's `type`. Reading stops as soon as it is found.
[[nodiscard]] inline std::string_view envelope_type(const std::string& json) {
	TypeField field;
	return glz::read<kWsPartialOptions>(field, json) ? std::string_view{} : field.type;
}

/// `msg.event_type`, which tells apart messages that share a `type`.
[[nodiscard]] inline std::string_view msg_event_type(const std::string& json) {
	EventTypeField field;
	return glz::read<kWsPartialOptions>(field, json) ? std::string_view{} : field.msg.event_type;
}

template <typename Params>
struct Command {
	std::int64_t id{0};
	std::string cmd;
	Params params;
};

struct SidsWire {
	std::vector<std::int64_t> sids;
};

struct BareCommand {
	std::int64_t id{0};
	std::string cmd;
};

/// Serializes a command. Kalshi requires the keys in the order `id`, `cmd`,
/// `params`, which is the members' declaration order.
template <typename T>
[[nodiscard]] std::string render_command(const T& command) {
	std::string out;
	(void)glz::write<glz::opts{}>(command, out); // writing an aggregate cannot fail
	return out;
}

} // namespace kalshi::detail
