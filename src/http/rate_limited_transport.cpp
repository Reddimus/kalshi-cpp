#include "kalshi/rate_limit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

#include "../json.hpp"
#include "endpoint_costs.hpp"

namespace kalshi {

namespace http_detail {

// Glaze reflection needs a type with linkage, so this is not in an unnamed namespace.
struct BatchBody {
	std::vector<glz::skip> orders; // Only the count matters, so nothing is copied.
};

} // namespace http_detail

namespace {

/// Items in a batch request body, or 1 for any other body.
std::size_t batch_items(std::string_view route, std::string_view body) {
	if (!route.ends_with("/batched") || body.empty()) {
		return 1;
	}
	http_detail::BatchBody batch;
	// `body` is a view, so no terminator is guaranteed after it. The strict read
	// rejects empty array slots and content after the object, so a malformed body
	// takes the fallback instead of being charged for orders it does not hold.
	constexpr detail::JsonReadOptions options{
		{.null_terminated = false, .error_on_unknown_keys = false}};
	if (glz::read<options>(batch, body) || batch.orders.empty()) {
		return 1;
	}
	return batch.orders.size();
}

// Prefix of `text` up to `delimiter`. Built from the pointer so it cannot throw.
std::string_view until(std::string_view text, char delimiter) noexcept {
	const std::size_t end = text.find(delimiter);
	return end == std::string_view::npos ? text : std::string_view{text.data(), end};
}

/// The operation `path` names, without its query or fragment, a `trade-api/v2`
/// prefix, or its leading slash. HttpClient adds a missing leading slash, so
/// `portfolio/balance` and `/portfolio/balance` are the same operation.
/// Only a single leading slash is stripped because Kalshi rejects double
/// slashes with 404 instead of normalizing them to the same operation.
std::string_view route_of(std::string_view path) noexcept {
	if (const std::size_t end = path.find_first_of("?#"); end != std::string_view::npos) {
		path = std::string_view{path.data(), end};
	}
	if (path.starts_with('/')) {
		path.remove_prefix(1);
	}
	constexpr std::string_view prefix = "trade-api/v2";
	if (path.starts_with(prefix) && (path.size() == prefix.size() || path[prefix.size()] == '/')) {
		path.remove_prefix(prefix.size());
		if (path.starts_with('/')) {
			path.remove_prefix(1);
		}
	}
	return path;
}

/// Matches a rule such as `/a/{id}/b` against a route_of() result such as
/// `a/123/b`, and returns how many of the rule's segments are wildcards, or -1
/// when it does not match. The rule is read with route_of() too, so its leading
/// slash or `/trade-api/v2` prefix is ignored. `{id}` and `:id` match one
/// segment, and a final `*rest` matches one or more: GET /account/endpoint_costs
/// writes paths as `/trade-api/v2/a/:id` and `/trade-api/v2/a/*rest`.
int match_route(std::string_view rule, std::string_view route) noexcept {
	rule = route_of(rule);
	int wildcards = 0;
	while (true) {
		const std::string_view rule_segment = until(rule, '/');
		const std::string_view route_segment = until(route, '/');
		if (rule_segment.size() > 1 && rule_segment.front() == '*' &&
			rule_segment.size() == rule.size()) {
			return route_segment.empty() ? -1 : wildcards + 1;
		}
		const bool wildcard = (rule_segment.size() > 2 && rule_segment.starts_with('{') &&
							   rule_segment.ends_with('}')) ||
							  (rule_segment.size() > 1 && rule_segment.front() == ':');
		if (wildcard ? route_segment.empty() : rule_segment != route_segment) {
			return -1;
		}
		wildcards += wildcard ? 1 : 0;
		rule.remove_prefix(rule_segment.size());
		route.remove_prefix(route_segment.size());
		if (rule.empty() || route.empty()) {
			return rule.empty() && route.empty() ? wildcards : -1;
		}
		// Both now start with the '/' before their next segment.
		rule.remove_prefix(1);
		route.remove_prefix(1);
	}
}

bool route_matches(std::string_view rule, std::string_view route) noexcept {
	return match_route(rule, route) >= 0;
}

bool is_write_route(HttpMethod method, std::string_view route) noexcept {
	if (method == HttpMethod::GET) {
		return false;
	}
	// Kalshi assigns buckets per operation; see its rate limits guide. Proposing,
	// rejecting, and canceling a block trade use Read.
	constexpr std::array<std::string_view, 6> write_prefixes{
		"portfolio/events/orders", "portfolio/orders",			 "portfolio/order_groups",
		"communications/rfqs",	   "communications/rfq_batches", "communications/quotes",
	};
	for (const std::string_view prefix : write_prefixes) {
		if (route.starts_with(prefix) &&
			(route.size() == prefix.size() || route[prefix.size()] == '/')) {
			return true;
		}
	}
	constexpr std::array<std::string_view, 8> write_routes{
		"portfolio/order_group_multipliers",
		"portfolio/positions/{ticker}/exit_trigger",
		"communications/block-trade-proposals/{block_trade_proposal_id}/accept",
		"weather_point_markets",
		"concert_cancellation_markets",
		"flight_disruption_markets",
		"portfolio/target_balance_allocation",
		"account/api_usage_level/upgrade",
	};
	return std::any_of(write_routes.begin(), write_routes.end(),
					   [route](std::string_view rule) { return route_matches(rule, route); });
}

/// Operations Kalshi meters one call at a time in their own bucket.
bool is_one_call_route(HttpMethod method, std::string_view route) noexcept {
	return method == HttpMethod::GET &&
		   (route == "portfolio/balance" || route == "communications/quotes/stats");
}

double cost_for_route(const RateLimitConfig& config, HttpMethod method, std::string_view route,
					  std::string_view body) {
	if (is_one_call_route(method, route)) {
		return 1.0;
	}
	// As in Kalshi's router, a fixed segment beats a path parameter, and an
	// operation's fixed path is its own even when no rule names it.
	const bool fixed_route = detail::is_shadowed_fixed_route(method, route);
	double unit_cost = config.default_cost;
	int best = std::numeric_limits<int>::max();
	for (const EndpointCostRule& rule : config.costs) {
		if (rule.method != method) {
			continue;
		}
		const int wildcards = match_route(rule.path, route);
		if (wildcards >= 0 && wildcards < best && (wildcards == 0 || !fixed_route)) {
			unit_cost = rule.cost;
			best = wildcards;
		}
	}
	return unit_cost * static_cast<double>(batch_items(route, body));
}

} // namespace

RateLimitedTransport::RateLimitedTransport(std::shared_ptr<const HttpTransport> inner,
										   RateLimitConfig config)
	: inner_(std::move(inner)), config_(std::move(config)), read_(config_.read),
	  write_(config_.write), balance_(config_.balance), transfer_(config_.transfer),
	  fcm_transfer_(config_.fcm_transfer), quote_stats_(config_.quote_stats) {}

bool RateLimitedTransport::is_write(HttpMethod method, std::string_view path) noexcept {
	return is_write_route(method, route_of(path));
}

double RateLimitedTransport::cost(HttpMethod method, std::string_view path,
								  std::string_view body) const {
	return cost_for_route(config_, method, route_of(path), body);
}

Result<HttpResponse> RateLimitedTransport::request(HttpMethod method, std::string_view path,
												   std::string_view body) const {
	if (!inner_) {
		return std::unexpected(Error::network("RateLimitedTransport has no inner transport"));
	}
	const std::string_view route = route_of(path);
	// Kalshi meters these four operations in dedicated buckets, not Read or Write.
	TokenBucket& bucket =
		method == HttpMethod::GET && route == "portfolio/balance" ? balance_
		: method == HttpMethod::POST && route == "portfolio/intra_exchange_instance_transfer"
			? transfer_
		: method == HttpMethod::POST && route == "fcm/positions/transfers" ? fcm_transfer_
		: method == HttpMethod::GET && route == "communications/quotes/stats"
			? quote_stats_
			: (is_write_route(method, route) ? write_ : read_);
	const double tokens = cost_for_route(config_, method, route, body);
	if (!std::isfinite(tokens) || tokens < 0.0) {
		return std::unexpected(
			Error{ErrorCode::InvalidRequest, "Token costs must be finite and non-negative"});
	}
	if (tokens > bucket.config().capacity) {
		return std::unexpected(Error{
			ErrorCode::InvalidRequest,
			"Request costs " + std::to_string(tokens) + " tokens but the rate-limit bucket holds " +
				std::to_string(bucket.config().capacity) + "; split the batch"});
	}
	const std::chrono::nanoseconds max_wait =
		config_.max_wait >= std::chrono::duration_cast<std::chrono::milliseconds>(
								std::chrono::nanoseconds::max())
			? std::chrono::nanoseconds::max()
			: std::chrono::duration_cast<std::chrono::nanoseconds>(
				  std::max(config_.max_wait, std::chrono::milliseconds::zero()));
	if (!bucket.acquire_for(tokens, max_wait)) {
		// No server answered, so http_status stays 0.
		return std::unexpected(Error{
			ErrorCode::RateLimited, "Rate-limit tokens would not refill within max_wait", 0, {}});
	}
	return inner_->request(method, path, body);
}

} // namespace kalshi
