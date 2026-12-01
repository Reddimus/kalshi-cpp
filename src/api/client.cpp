#include "kalshi/api.hpp"

#include "support.hpp"

namespace kalshi {

namespace {

/// What transport() returns once the client has been moved from.
class MovedFromTransport final : public HttpTransport {
public:
	[[nodiscard]] Result<HttpResponse> request(HttpMethod /*method*/, std::string_view /*path*/,
											   std::string_view /*body*/) const override {
		return std::unexpected(Error::network("KalshiClient is empty (moved-from)"));
	}
};

const MovedFromTransport kMovedFromTransport;

} // namespace

KalshiClient::KalshiClient(HttpClient client)
	: impl_(std::make_unique<Impl>(Impl{std::make_shared<const HttpClient>(std::move(client))})) {}

KalshiClient::KalshiClient(std::shared_ptr<const HttpTransport> transport)
	: impl_(std::make_unique<Impl>(
		  Impl{transport ? std::move(transport) : std::make_shared<const HttpClient>()})) {}

KalshiClient::~KalshiClient() = default;
KalshiClient::KalshiClient(KalshiClient&&) noexcept = default;
KalshiClient& KalshiClient::operator=(KalshiClient&&) noexcept = default;

const HttpTransport& KalshiClient::transport() const noexcept {
	return impl_ ? *impl_->transport : kMovedFromTransport;
}

RateLimitConfig rate_limit_config(const GetAccountApiLimitsResponse& limits,
								  const GetAccountEndpointCostsResponse& costs) {
	RateLimitConfig config;
	// Keep the Basic-tier defaults for any bucket the response did not describe.
	if (limits.read.bucket_capacity > 0 && limits.read.refill_rate > 0) {
		config.read = {.capacity = static_cast<double>(limits.read.bucket_capacity),
					   .refill_per_second = static_cast<double>(limits.read.refill_rate),
					   .initial_tokens = std::nullopt};
	}
	if (limits.write.bucket_capacity > 0 && limits.write.refill_rate > 0) {
		config.write = {.capacity = static_cast<double>(limits.write.bucket_capacity),
						.refill_per_second = static_cast<double>(limits.write.refill_rate),
						.initial_tokens = std::nullopt};
	}
	if (limits.usage_tier == "expert" || limits.usage_tier == "premier" ||
		limits.usage_tier == "paragon" || limits.usage_tier == "prime" ||
		limits.usage_tier == "prestige") {
		config.balance = {.capacity = 5.0, .refill_per_second = 5.0, .initial_tokens = {}};
	}
	if (costs.default_cost > 0) {
		config.default_cost = static_cast<double>(costs.default_cost);
	}
	// A response replaces the documented costs, which may be out of date.
	if (costs.default_cost > 0 || !costs.endpoint_costs.empty()) {
		config.costs.clear();
	}
	for (const EndpointTokenCost& cost : costs.endpoint_costs) {
		EndpointCostRule rule;
		if (cost.method == "GET") {
			rule.method = HttpMethod::GET;
		} else if (cost.method == "POST") {
			rule.method = HttpMethod::POST;
		} else if (cost.method == "PUT") {
			rule.method = HttpMethod::PUT;
		} else if (cost.method == "DELETE") {
			rule.method = HttpMethod::DEL;
		} else {
			continue;
		}
		rule.path = cost.path;
		rule.cost = static_cast<double>(cost.cost);
		config.costs.push_back(std::move(rule));
	}
	return config;
}

} // namespace kalshi
