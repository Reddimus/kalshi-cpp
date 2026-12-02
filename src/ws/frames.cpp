#include "frames.hpp"

#include <string_view>
#include <utility>

#include "wire.hpp"

namespace kalshi::detail {

// Named, not anonymous: Glaze reflection needs types with linkage.
namespace frame_wire {

// Control frames are read with kControlReadOptions, which makes every member
// that is not std::optional required. The split follows the `required` lists
// of the response payloads in spec/asyncapi.yaml, except where noted.

struct SubscribedWire {
	std::optional<std::int64_t> id;
	struct Msg {
		std::string channel;
		std::int64_t sid{0};
	} msg;
	std::optional<std::int64_t> sending_ts_ms;
};

struct UnsubscribedWire {
	std::optional<std::int64_t> id;
	std::int64_t sid{0};
	// The spec requires `seq`, but nothing reads it here. Requiring it would
	// drop a confirmation without one, leaving the unsubscribe unfinished.
	std::optional<std::int64_t> seq;
	std::optional<std::int64_t> sending_ts_ms;
};

// The replies that share the type `ok` require different members, and only the
// command they answer tells them apart, so nothing but `type` is required here.
struct OkWire {
	std::optional<std::int64_t> id;
	std::optional<std::int64_t> sid;
	std::optional<std::int64_t> seq;
	std::optional<glz::raw_json> msg;
	std::optional<std::int64_t> sending_ts_ms;
};

struct ErrorWire {
	std::optional<std::int64_t> id;
	std::optional<std::int64_t> sid;
	std::optional<std::int64_t> seq;
	struct Msg {
		std::int64_t code{0};
		std::string msg;
	} msg;
	std::optional<std::int64_t> sending_ts_ms;
};

struct UpdatedWire {
	std::optional<std::vector<std::string>> market_tickers;
	std::optional<std::vector<std::string>> market_ids;
	std::optional<std::vector<std::string>> index_ids;
	std::optional<std::vector<std::string>> underlying_tickers;
	std::optional<std::vector<std::string>> match_ids;
};

} // namespace frame_wire

using namespace frame_wire;

namespace {

/// Fails a read when a member the wire struct requires is absent, instead of
/// leaving that member at its default. Data frames keep kWsReadOptions.
constexpr JsonReadOptions kControlReadOptions{
	{.error_on_unknown_keys = false, .error_on_missing_keys = true}};

/// The spec's `subscriptionId` and `sequenceNumber` start at 1. The registry
/// keeps 0 for an unconfirmed subscription.
constexpr bool is_positive(std::int64_t value) noexcept {
	return value >= 1;
}

constexpr bool is_positive_or_absent(const std::optional<std::int64_t>& value) noexcept {
	return !value || is_positive(*value);
}

MalformedFrame malformed_with_envelope(std::string_view type, const std::string& json) {
	const PartialEnvelope envelope = partial_envelope(type, json);
	return MalformedFrame{std::string(type), envelope.sid, envelope.seq, envelope.id};
}

} // namespace

Frame parse_frame(const std::string& json) {
	const std::string_view type = envelope_type(json);
	if (type == "subscribed") {
		SubscribedWire wire;
		if (glz::read<kControlReadOptions>(wire, json) || !is_positive(wire.msg.sid)) {
			return malformed_with_envelope(type, json);
		}
		return SubscribedFrame{wire.id, std::move(wire.msg.channel), wire.msg.sid,
							   wire.sending_ts_ms};
	}
	if (type == "unsubscribed") {
		UnsubscribedWire wire;
		if (glz::read<kControlReadOptions>(wire, json) || !is_positive(wire.sid) ||
			!is_positive_or_absent(wire.seq)) {
			return malformed_with_envelope(type, json);
		}
		return UnsubscribedFrame{wire.id, wire.sid, wire.seq, wire.sending_ts_ms};
	}
	if (type == "ok") {
		OkWire wire;
		if (glz::read<kControlReadOptions>(wire, json) || !is_positive_or_absent(wire.sid) ||
			!is_positive_or_absent(wire.seq)) {
			return malformed_with_envelope(type, json);
		}
		return OkFrame{wire.id, wire.sid, wire.seq,
					   wire.msg ? std::move(wire.msg->str) : std::string{}, wire.sending_ts_ms};
	}
	if (type == "error") {
		ErrorWire wire;
		if (glz::read<kControlReadOptions>(wire, json) || !is_positive_or_absent(wire.sid) ||
			!is_positive_or_absent(wire.seq)) {
			return malformed_with_envelope(type, json);
		}
		return ErrorFrame{
			wire.id,		   wire.sid, wire.seq, wire.msg.code, std::move(wire.msg.msg),
			wire.sending_ts_ms};
	}
	bool known_type = false;
	if (std::optional<WsMessage> message = parse_data_frame(type, json, &known_type)) {
		return std::move(*message);
	}
	if (known_type) {
		return malformed_with_envelope(type, json);
	}
	return {};
}

std::optional<WsMessage> parse_message(const std::string& json) {
	return parse_data_frame(envelope_type(json), json);
}

ParsedUpdated parse_updated_fields(const std::string& msg) {
	if (msg.empty()) {
		return {};
	}
	UpdatedWire wire;
	if (glz::read<kWsReadOptions>(wire, msg)) {
		if (glz::validate_json(msg)) {
			return {};
		}
		const std::string stripped = strip_null_members(msg);
		wire = UpdatedWire{};
		if (glz::read<kWsReadOptions>(wire, stripped)) {
			return {};
		}
	}
	ParsedUpdated parsed;
	parsed.has_market_tickers = wire.market_tickers.has_value();
	parsed.has_market_ids = wire.market_ids.has_value();
	parsed.has_index_ids = wire.index_ids.has_value();
	parsed.has_underlying_tickers = wire.underlying_tickers.has_value();
	parsed.has_match_ids = wire.match_ids.has_value();
	parsed.updated = ws::Updated{
		{},
		wire.market_tickers ? std::move(*wire.market_tickers) : std::vector<std::string>{},
		wire.market_ids ? std::move(*wire.market_ids) : std::vector<std::string>{},
		wire.index_ids ? std::move(*wire.index_ids) : std::vector<std::string>{},
		wire.underlying_tickers ? std::move(*wire.underlying_tickers) : std::vector<std::string>{},
		std::nullopt,
		wire.match_ids ? std::move(*wire.match_ids) : std::vector<std::string>{}};
	return parsed;
}

ws::Updated parse_updated(const std::string& msg) {
	return parse_updated_fields(msg).updated;
}

std::optional<std::vector<ws::ListedSubscription>> parse_subscription_list(const std::string& msg) {
	std::vector<ws::ListedSubscription> list;
	if (glz::read<kControlReadOptions>(list, msg)) {
		return std::nullopt;
	}
	for (const ws::ListedSubscription& subscription : list) {
		if (subscription.channel.empty() || !is_positive(subscription.sid)) {
			return std::nullopt;
		}
	}
	return list;
}

} // namespace kalshi::detail
