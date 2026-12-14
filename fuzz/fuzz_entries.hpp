#pragma once

// Shared fuzz targets for opt-in libFuzzer binaries and deterministic corpus
// replay tests. Each entry returns an empty string on success or describes a
// violated fail-closed invariant.

#include "kalshi/api.hpp"
#include "kalshi/websocket.hpp"

#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <variant>

#include "api/support.hpp"
#include "json.hpp"
#include "json_nulls.hpp"
#include "ws/frames.hpp"

namespace kalshi::fuzz {

inline constexpr std::size_t kMaxFuzzInputBytes = 64U * 1024U;

[[nodiscard]] inline std::string check_strip_nulls(std::string_view input) {
	if (input.size() > kMaxFuzzInputBytes) {
		return {};
	}
	constexpr std::array<std::string_view, 4> kPaths{
		"custom_strike", "events.markets.custom_strike", "additional_metadata.custom_strike",
		"by_key.*"};
	const std::string stripped_all = detail::strip_null_members(input);
	const std::string stripped_preserved = detail::strip_null_members(input, kPaths);

	// Valid JSON must stay valid JSON after null stripping. glz::validate_json
	// defaults to null_terminated = true, so copy into a std::string first.
	const std::string owned{input};
	if (!glz::validate_json(owned)) {
		if (const glz::error_ctx err = glz::validate_json(stripped_all)) {
			return "strip_null_members produced invalid JSON: " + glz::format_error(err);
		}
		if (const glz::error_ctx err = glz::validate_json(stripped_preserved)) {
			return "strip_null_members(preserve_paths) produced invalid JSON: " +
				   glz::format_error(err);
		}
	}
	return {};
}

template <typename T>
[[nodiscard]] inline std::string check_decode_type(const std::string& input, bool valid_json) {
	const HttpResponse response{200, input, {}};
	const Result<T> decoded = detail::decode<T>(response);
	if (!valid_json && decoded.has_value()) {
		// Glaze's unknown-key skipper accepts control bytes inside skipped key names
		// on the first pass; verify that invalid JSON never slipped through the
		// strip_null_members() retry path.
		T direct{};
		if (glz::read<detail::kJsonReadOptions>(direct, response.body)) {
			return "decode<T> repaired invalid JSON via strip_null_members retry";
		}
	}
	return {};
}

[[nodiscard]] inline std::string check_rest_decode(std::string_view input) {
	if (input.size() > kMaxFuzzInputBytes) {
		return {};
	}
	const std::string owned{input};
	const bool valid_json = !glz::validate_json(owned);
	for (const std::string& err : {check_decode_type<Market>(owned, valid_json),
								   check_decode_type<GetEventsResponse>(owned, valid_json),
								   check_decode_type<Milestone>(owned, valid_json),
								   check_decode_type<GetBalanceResponse>(owned, valid_json)}) {
		if (!err.empty()) {
			return err;
		}
	}
	const Error http_err = detail::http_error(HttpResponse{400, owned, {}}, "fuzz");
	if (http_err.code != ErrorCode::InvalidRequest || http_err.http_status != 400) {
		return "http_error(400) produced unexpected error metadata";
	}
	return {};
}

[[nodiscard]] inline std::string check_ws_frames(std::string_view input) {
	if (input.size() > kMaxFuzzInputBytes) {
		return {};
	}
	const std::string json{input};
	const detail::Frame frame = detail::parse_frame(json);
	if (const WsMessage* message = std::get_if<WsMessage>(&frame)) {
		const bool valid_envelope = std::visit(
			[](const auto& msg) -> bool {
				if constexpr (requires { msg.sid; }) {
					if (msg.sid < 1) {
						return false;
					}
				}
				if constexpr (requires { msg.seq; }) {
					if (msg.seq.has_value() && *msg.seq < 1) {
						return false;
					}
				}
				return true;
			},
			*message);
		if (!valid_envelope) {
			return "parse_frame produced non-positive sid or seq";
		}
	} else if (const detail::SubscribedFrame* sub = std::get_if<detail::SubscribedFrame>(&frame)) {
		if (sub->sid < 1) {
			return "parse_frame produced SubscribedFrame with sid < 1";
		}
	} else if (const detail::UnsubscribedFrame* unsub =
				   std::get_if<detail::UnsubscribedFrame>(&frame)) {
		if (unsub->sid < 1 || (unsub->seq.has_value() && *unsub->seq < 1)) {
			return "parse_frame produced UnsubscribedFrame with non-positive sid or seq";
		}
	} else if (const detail::OkFrame* ok = std::get_if<detail::OkFrame>(&frame)) {
		if ((ok->sid.has_value() && *ok->sid < 1) || (ok->seq.has_value() && *ok->seq < 1)) {
			return "parse_frame produced OkFrame with non-positive sid or seq";
		}
	} else if (const detail::ErrorFrame* err = std::get_if<detail::ErrorFrame>(&frame)) {
		if ((err->sid.has_value() && *err->sid < 1) || (err->seq.has_value() && *err->seq < 1)) {
			return "parse_frame produced ErrorFrame with non-positive sid or seq";
		}
	}

	(void)detail::parse_updated_fields(json);
	const std::optional<std::vector<ws::ListedSubscription>> subs =
		detail::parse_subscription_list(json);
	if (subs.has_value()) {
		for (const ws::ListedSubscription& sub : *subs) {
			if (sub.channel.empty() || sub.sid < 1) {
				return "parse_subscription_list accepted empty channel or sid < 1";
			}
		}
	}
	return {};
}

} // namespace kalshi::fuzz
