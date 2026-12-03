// Transport decorators, token buckets, and pagination, tested against an
// in-memory transport with scripted responses.

#include "kalshi/api.hpp"
#include "kalshi/pagination.hpp"
#include "kalshi/rate_limit.hpp"
#include "kalshi/retry.hpp"

#include <chrono>
#include <deque>
#include <gtest/gtest.h>
#include <latch>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;

class ScriptedTransport final : public kalshi::HttpTransport {
public:
	mutable std::deque<kalshi::Result<kalshi::HttpResponse>> responses;
	mutable int calls{0};

	[[nodiscard]] kalshi::Result<kalshi::HttpResponse> request(kalshi::HttpMethod, std::string_view,
															   std::string_view) const override {
		++calls;
		if (responses.empty()) {
			return kalshi::HttpResponse{200, "{}", {}};
		}
		kalshi::Result<kalshi::HttpResponse> next = std::move(responses.front());
		responses.pop_front();
		return next;
	}
};

kalshi::HttpResponse status(int code) {
	return kalshi::HttpResponse{code, "{}", {}};
}

kalshi::RetryPolicy fast_policy() {
	kalshi::RetryPolicy policy;
	policy.initial_delay = 1ms;
	policy.max_delay = 5ms;
	policy.jitter_factor = 0.0;
	policy.max_attempts = 3;
	return policy;
}

} // namespace

TEST(Retry, DelayGrowsExponentiallyAndCaps) {
	kalshi::RetryPolicy policy;
	policy.initial_delay = 100ms;
	policy.max_delay = 250ms;
	policy.jitter_factor = 0.0;
	EXPECT_EQ(kalshi::retry_delay(1, policy), 100ms);
	EXPECT_EQ(kalshi::retry_delay(2, policy), 200ms);
	EXPECT_EQ(kalshi::retry_delay(3, policy), 250ms);
	EXPECT_EQ(kalshi::retry_delay(200, policy), 250ms);
}

TEST(Retry, JitterStaysWithinTheConfiguredSpread) {
	kalshi::RetryPolicy policy;
	policy.initial_delay = 1000ms;
	policy.max_delay = 5000ms;
	policy.jitter_factor = 0.1;
	for (int i = 0; i < 100; ++i) {
		const std::chrono::milliseconds delay = kalshi::retry_delay(1, policy);
		EXPECT_GE(delay, 900ms);
		EXPECT_LE(delay, 1100ms);
	}
}

TEST(Retry, WritesRetryOnlyWhenTheServerRejectedThem) {
	const kalshi::RetryPolicy policy;
	const kalshi::Error reset = kalshi::Error::network("reset");
	for (const kalshi::HttpMethod write :
		 {kalshi::HttpMethod::POST, kalshi::HttpMethod::PUT, kalshi::HttpMethod::DEL}) {
		EXPECT_TRUE(kalshi::should_retry(write, status(429), policy));
		EXPECT_FALSE(kalshi::should_retry(write, status(503), policy));
		EXPECT_FALSE(kalshi::should_retry(write, reset, policy));
	}
	EXPECT_TRUE(kalshi::should_retry(kalshi::HttpMethod::GET, status(503), policy));
	EXPECT_TRUE(kalshi::should_retry(kalshi::HttpMethod::GET, reset, policy));
	EXPECT_FALSE(kalshi::should_retry(kalshi::HttpMethod::GET, status(404), policy));

	kalshi::RetryPolicy writes = policy;
	writes.retry_writes = true;
	EXPECT_TRUE(kalshi::should_retry(kalshi::HttpMethod::POST, status(503), writes));
	EXPECT_TRUE(kalshi::should_retry(kalshi::HttpMethod::DEL, reset, writes));
}

// Error classifies 408 as NetworkError, so the response follows the same rule.
TEST(Retry, RequestTimeoutRetriesLikeANetworkError) {
	const kalshi::RetryPolicy policy;
	EXPECT_TRUE(kalshi::should_retry(kalshi::HttpMethod::GET, status(408), policy));
	EXPECT_FALSE(kalshi::should_retry(kalshi::HttpMethod::POST, status(408), policy));

	kalshi::RetryPolicy writes = policy;
	writes.retry_writes = true;
	EXPECT_TRUE(kalshi::should_retry(kalshi::HttpMethod::POST, status(408), writes));

	kalshi::RetryPolicy no_network = policy;
	no_network.retry_on_network_error = false;
	EXPECT_FALSE(kalshi::should_retry(kalshi::HttpMethod::GET, status(408), no_network));

	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	inner->responses.emplace_back(status(408));
	inner->responses.emplace_back(status(200));
	const kalshi::RetryingTransport transport(inner, fast_policy());
	const kalshi::Result<kalshi::HttpResponse> response = transport.get("/markets");
	ASSERT_TRUE(response.has_value());
	EXPECT_EQ(response->status_code, 200);
	EXPECT_EQ(inner->calls, 2);
}

TEST(Retry, TransportRetriesTransientFailuresThenReturnsTheResult) {
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	inner->responses.emplace_back(std::unexpected(kalshi::Error::network("reset")));
	inner->responses.emplace_back(status(503));
	inner->responses.emplace_back(status(200));
	const kalshi::RetryingTransport transport(inner, fast_policy());

	const kalshi::Result<kalshi::HttpResponse> response = transport.get("/markets");

	ASSERT_TRUE(response.has_value());
	EXPECT_EQ(response->status_code, 200);
	EXPECT_EQ(inner->calls, 3);
}

TEST(Retry, TransportStopsAtMaxAttemptsAndNeverRepeatsAnAmbiguousPost) {
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	for (int i = 0; i < 5; ++i) {
		inner->responses.emplace_back(status(500));
	}
	const kalshi::RetryingTransport transport(inner, fast_policy());

	const kalshi::Result<kalshi::HttpResponse> get = transport.get("/markets");
	ASSERT_TRUE(get.has_value());
	EXPECT_EQ(get->status_code, 500);
	EXPECT_EQ(inner->calls, 3);

	inner->calls = 0;
	const kalshi::Result<kalshi::HttpResponse> post = transport.post("/portfolio/events/orders");
	ASSERT_TRUE(post.has_value());
	EXPECT_EQ(inner->calls, 1);
}

TEST(Retry, TransportHonorsRetryAfterUpToMaxDelay) {
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	inner->responses.emplace_back(kalshi::HttpResponse{429, "{}", {{"retry-after", "3600"}}});
	inner->responses.emplace_back(status(200));
	const kalshi::RetryingTransport capped(inner, fast_policy()); // max_delay is 5 ms
	const std::chrono::steady_clock::time_point capped_start = std::chrono::steady_clock::now();
	const kalshi::Result<kalshi::HttpResponse> capped_response = capped.get("/markets");
	ASSERT_TRUE(capped_response);
	EXPECT_EQ(capped_response->status_code, 200);
	EXPECT_EQ(inner->calls, 2);
	EXPECT_LT(std::chrono::steady_clock::now() - capped_start, 500ms);

	inner->responses.emplace_back(kalshi::HttpResponse{429, "{}", {{"retry-after", "1"}}});
	inner->responses.emplace_back(status(200));
	kalshi::RetryPolicy policy = fast_policy();
	policy.max_delay = 2s;
	const kalshi::RetryingTransport transport(inner, policy);

	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	const kalshi::Result<kalshi::HttpResponse> response = transport.get("/markets");

	ASSERT_TRUE(response.has_value());
	EXPECT_EQ(response->status_code, 200);
	EXPECT_GE(std::chrono::steady_clock::now() - start, 900ms);
}

TEST(TokenBucket, StartsFullAndSpendsFractionalCosts) {
	kalshi::TokenBucket bucket({.capacity = 20.0, .refill_per_second = 0.0, .initial_tokens = {}});
	EXPECT_DOUBLE_EQ(bucket.available(), 20.0);
	EXPECT_TRUE(bucket.try_acquire(10.0));
	EXPECT_TRUE(bucket.try_acquire(9.5));
	EXPECT_FALSE(bucket.try_acquire(1.0));
	EXPECT_EQ(bucket.wait_time(1.0), std::chrono::nanoseconds::max());
	bucket.reset();
	EXPECT_DOUBLE_EQ(bucket.available(), 20.0);
}

TEST(TokenBucket, RefillsContinuouslyWithoutLosingPartialTime) {
	// Tokens accrue continuously: an empty bucket refills within its wait time
	// and then stops at capacity. Use a 100 ms refill window so normal OS
	// scheduling pauses cannot exhaust it before try_acquire runs.
	kalshi::TokenBucket bucket(
		{.capacity = 10.0, .refill_per_second = 100.0, .initial_tokens = 0.0});
	EXPECT_FALSE(bucket.try_acquire(10.0));
	EXPECT_LE(bucket.wait_time(10.0), 100ms);
	EXPECT_TRUE(bucket.acquire_for(10.0, 500ms));
	std::this_thread::sleep_for(150ms);
	EXPECT_DOUBLE_EQ(bucket.available(), 10.0); // capped at capacity
}

TEST(TokenBucket, AcquireForGivesUpWhenTokensCannotArriveInTime) {
	kalshi::TokenBucket bucket(
		{.capacity = 100.0, .refill_per_second = 10.0, .initial_tokens = 0.0});
	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	EXPECT_FALSE(bucket.acquire_for(50.0, 100ms));			 // needs 5 s
	EXPECT_LT(std::chrono::steady_clock::now() - start, 1s); // fails fast instead of sleeping
	EXPECT_FALSE(bucket.acquire_for(500.0, 10s));			 // more than capacity
}

TEST(TokenBucket, WaitersReserveTokensSoLaterCallersQueueBehindThem) {
	// 5 tokens on hand, 10 needed: the waiter reserves all 10 and sleeps 0.5 s.
	kalshi::TokenBucket bucket(
		{.capacity = 10.0, .refill_per_second = 10.0, .initial_tokens = 5.0});
	std::latch started(1);
	// std::thread, not std::jthread: libc++ 18 ships jthread only as experimental.
	std::thread waiter([&] {
		started.count_down();
		EXPECT_TRUE(bucket.acquire_for(10.0, 5s));
	});
	started.wait();
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + 5s;
	while (bucket.available() > 0.0 && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(1ms);
	}
	// EXPECT, not ASSERT: returning before join() would terminate.
	EXPECT_DOUBLE_EQ(bucket.available(), 0.0) << "waiter did not reserve its tokens";
	// Without the reservation, the 5 tokens on hand would let this through.
	EXPECT_FALSE(bucket.try_acquire(1.0));
	EXPECT_DOUBLE_EQ(bucket.available(), 0.0);
	waiter.join();
}

TEST(TokenBucket, ExtremeWaitsSaturateInsteadOfOverflowing) {
	kalshi::TokenBucket bucket(
		{.capacity = 10.0, .refill_per_second = 1e-15, .initial_tokens = 0.0});
	EXPECT_EQ(bucket.wait_time(10.0), std::chrono::nanoseconds::max());
	EXPECT_FALSE(bucket.acquire_for(10.0, std::chrono::nanoseconds::max()));
}

TEST(TokenBucket, RejectsNegativeAndNonFiniteConfiguration) {
	for (const double bad :
		 {-5.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
		  -std::numeric_limits<double>::infinity()}) {
		kalshi::TokenBucket bucket(
			{.capacity = bad, .refill_per_second = bad, .initial_tokens = bad});
		EXPECT_DOUBLE_EQ(bucket.config().capacity, 0.0) << bad;
		EXPECT_DOUBLE_EQ(bucket.config().refill_per_second, 0.0) << bad;
		EXPECT_DOUBLE_EQ(bucket.available(), 0.0) << bad;
		EXPECT_TRUE(bucket.try_acquire(0.0)) << bad;
		EXPECT_FALSE(bucket.try_acquire(1.0)) << bad;
	}

	// A bad initial balance on an otherwise valid bucket starts it empty.
	for (const double bad :
		 {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
		const kalshi::TokenBucket bucket(
			{.capacity = 10.0, .refill_per_second = 0.0, .initial_tokens = bad});
		EXPECT_DOUBLE_EQ(bucket.available(), 0.0) << bad;
	}
}

TEST(RateLimitedTransport, RoutesWritesAndChargesEndpointCosts) {
	EXPECT_TRUE(kalshi::RateLimitedTransport::is_write(kalshi::HttpMethod::POST,
													   "/portfolio/events/orders"));
	EXPECT_TRUE(kalshi::RateLimitedTransport::is_write(
		kalshi::HttpMethod::DEL, "/portfolio/events/orders/abc?subaccount=1"));
	EXPECT_TRUE(kalshi::RateLimitedTransport::is_write(kalshi::HttpMethod::PUT,
													   "/communications/quotes/q/accept"));
	EXPECT_FALSE(kalshi::RateLimitedTransport::is_write(kalshi::HttpMethod::GET,
														"/portfolio/events/orders"));
	EXPECT_FALSE(kalshi::RateLimitedTransport::is_write(kalshi::HttpMethod::POST, "/api_keys"));

	kalshi::RateLimitConfig config;
	config.costs = {
		{kalshi::HttpMethod::DEL, "/trade-api/v2/portfolio/events/orders/{order_id}", 2.0},
		{kalshi::HttpMethod::DEL, "/portfolio/events/orders/batched", 2.0}};
	const kalshi::RateLimitedTransport transport(std::make_shared<ScriptedTransport>(), config);

	EXPECT_DOUBLE_EQ(transport.cost(kalshi::HttpMethod::GET, "/markets?limit=5", ""), 10.0);
	EXPECT_DOUBLE_EQ(
		transport.cost(kalshi::HttpMethod::DEL, "/portfolio/events/orders/abc?subaccount=2", ""),
		2.0);
	EXPECT_DOUBLE_EQ(transport.cost(kalshi::HttpMethod::DEL, "/portfolio/events/orders/a/b", ""),
					 10.0);
	EXPECT_DOUBLE_EQ(
		transport.cost(kalshi::HttpMethod::DEL, "/portfolio/events/orders/batched",
					   R"({"orders":[{"order_id":"a"},{"order_id":"b"},{"order_id":"c"}]})"),
		6.0);
	EXPECT_DOUBLE_EQ(transport.cost(kalshi::HttpMethod::POST, "/portfolio/events/orders/batched",
									R"({"orders":[{"ticker":"A"},{"ticker":"B"}]})"),
					 20.0);
}

TEST(RateLimitedTransport, FailsFastInsteadOfWaitingPastMaxWait) {
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	kalshi::RateLimitConfig config;
	config.read = {.capacity = 10.0, .refill_per_second = 1.0, .initial_tokens = {}};
	config.max_wait = 50ms;
	const kalshi::RateLimitedTransport transport(inner, config);

	ASSERT_TRUE(transport.get("/markets").has_value());
	const kalshi::Result<kalshi::HttpResponse> limited = transport.get("/markets");

	ASSERT_FALSE(limited.has_value());
	EXPECT_EQ(limited.error().code, kalshi::ErrorCode::RateLimited);
	EXPECT_EQ(inner->calls, 1);
}

TEST(RateLimitedTransport, CountsBatchItemsWhateverTheyContain) {
	const kalshi::RateLimitedTransport transport(std::make_shared<ScriptedTransport>(),
												 kalshi::RateLimitConfig{});
	const std::string body =
		R"({"orders":[{"ticker":"A,]}","tags":[1,[2,3]],"note":"say \"hi\""},{},)"
		R"({"ticker":"B","nested":{"orders":[{},{}]}}],"extra":{"orders":[]}})";

	EXPECT_DOUBLE_EQ(
		transport.cost(kalshi::HttpMethod::POST, "/portfolio/events/orders/batched", body), 30.0);
}

TEST(RateLimitedTransport, MalformedBatchBodiesCostOneItem) {
	// Empty array slots must not count as orders, and nothing but whitespace may
	// follow the object, so these bodies take the one-item fallback.
	const kalshi::RateLimitedTransport transport(std::make_shared<ScriptedTransport>(),
												 kalshi::RateLimitConfig{});
	const std::string_view path = "/portfolio/events/orders/batched";
	std::string trailing_nul = R"({"orders":[1,2,3]})";
	trailing_nul.push_back('\0');
	const std::vector<std::string> malformed = {
		R"({"orders":[1,]})",
		R"({"orders":[1,2,]})",
		R"({"orders":[,]})",
		R"({"orders":[,,]})",
		R"({"orders":[1,,2]})",
		R"({"orders":[1,2,3]} garbage)",
		R"({"orders":[1,2,3]}{"orders":[1]})",
		trailing_nul,
	};

	for (const std::string& body : malformed) {
		EXPECT_DOUBLE_EQ(transport.cost(kalshi::HttpMethod::POST, path, body), 10.0) << body;
	}
	EXPECT_DOUBLE_EQ(transport.cost(kalshi::HttpMethod::POST, path, R"({"orders":[1,2]})"), 20.0);
	EXPECT_DOUBLE_EQ(transport.cost(kalshi::HttpMethod::POST, path, " {\"orders\":[1,2]} \r\n\t"),
					 20.0);
}

TEST(RateLimitedTransport, CountsOnlyTheBodyItIsGiven) {
	// The view stops before the closing brace, so it is truncated JSON and
	// costs one unit. Reading past the view would find the brace and count two.
	const std::string buffer = R"({"orders":[{},{}]})";
	const kalshi::RateLimitedTransport transport(std::make_shared<ScriptedTransport>(),
												 kalshi::RateLimitConfig{});

	EXPECT_DOUBLE_EQ(transport.cost(kalshi::HttpMethod::POST, "/portfolio/events/orders/batched",
									std::string_view{buffer.data(), buffer.size() - 1}),
					 10.0);
}

TEST(RateLimitedTransport, CountsBatchItemsWithoutReadingPastTheBody) {
	// A truncated body that fills its buffer exactly, so a read past the view is
	// a read past the allocation, which the sanitizer build reports.
	const std::string_view text = R"({"orders":[{"ticker":"A"},{"ticker":"B"})";
	const std::vector<char> buffer(text.begin(), text.end());
	const kalshi::RateLimitedTransport transport(std::make_shared<ScriptedTransport>(),
												 kalshi::RateLimitConfig{});

	EXPECT_DOUBLE_EQ(transport.cost(kalshi::HttpMethod::POST, "/portfolio/events/orders/batched",
									std::string_view{buffer.data(), buffer.size()}),
					 10.0);
}

TEST(RateLimitedTransport, BatchesLargerThanTheBucketFailClearly) {
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	const kalshi::RateLimitedTransport transport(inner, kalshi::RateLimitConfig{});
	std::string body = R"({"orders":[)";
	for (int i = 0; i < 20; ++i) {
		body += std::string(i == 0 ? "" : ",") + R"({"ticker":"T"})";
	}
	body += "]}";

	const kalshi::Result<kalshi::HttpResponse> response =
		transport.post("/portfolio/events/orders/batched", body);

	ASSERT_FALSE(response.has_value());
	EXPECT_EQ(response.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_EQ(inner->calls, 0);
}

// The spec documents these costs; anything else costs the default 10.
TEST(RateLimitedTransport, DefaultConfigChargesDocumentedCosts) {
	using kalshi::HttpMethod;
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	const kalshi::RateLimitedTransport transport(inner, kalshi::RateLimitConfig{});
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/markets", ""), 10.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/portfolio/orders/o1", ""), 2.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::DEL, "/portfolio/events/orders/o1", ""), 2.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::POST, "/communications/quotes", "{}"), 2.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::POST, "/account/api_usage_level/upgrade", "{}"),
					 30.0);
	// An operation's fixed path is not GET /portfolio/orders/{order_id}.
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/portfolio/orders/queue_positions", ""),
					 10.0);

	// 50 cancels cost 100 tokens, which the Basic Write bucket holds.
	std::string body = R"({"orders":[)";
	for (int i = 0; i < 50; ++i) {
		body += std::string(i == 0 ? "" : ",") + R"({"order_id":"o"})";
	}
	body += "]}";
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::DEL, "/portfolio/events/orders/batched", body),
					 100.0);
	ASSERT_TRUE(transport.request(HttpMethod::DEL, "/portfolio/events/orders/batched", body));
	EXPECT_EQ(inner->calls, 1);
}

// GET /account/endpoint_costs writes paths as `/trade-api/v2/a/:id` and `/a/*rest`.
TEST(RateLimitedTransport, AccountCostsUseKalshisPathSyntax) {
	using kalshi::HttpMethod;
	kalshi::GetAccountEndpointCostsResponse costs;
	costs.default_cost = 10;
	costs.endpoint_costs = {
		{"DELETE", "/trade-api/v2/portfolio/events/orders/:order_id", 3},
		{"GET", "/trade-api/v2/cfbenchmarks/*endpoint", 50},
	};
	const kalshi::RateLimitedTransport transport(std::make_shared<ScriptedTransport>(),
												 kalshi::rate_limit_config({}, costs));

	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::DEL, "/portfolio/events/orders/abc", ""), 3.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::DEL, "/portfolio/events/orders/a/b", ""), 10.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/cfbenchmarks/x", ""), 50.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/cfbenchmarks/x/y?z=1", ""), 50.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/cfbenchmarks", ""), 10.0);
	// The account's list replaces the documented one.
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/portfolio/orders/o1", ""), 10.0);
}

// As in Kalshi's router, a fixed segment beats a path parameter, whatever the order.
TEST(RateLimitedTransport, FixedPathsBeatPathParameters) {
	using kalshi::HttpMethod;
	kalshi::GetAccountEndpointCostsResponse costs;
	costs.default_cost = 10;
	costs.endpoint_costs = {
		{"DELETE", "/trade-api/v2/portfolio/events/orders/:order_id", 5},
		{"DELETE", "/trade-api/v2/portfolio/events/orders/batched", 3},
		{"GET", "/trade-api/v2/portfolio/orders/:order_id", 2},
	};
	const kalshi::RateLimitedTransport transport(std::make_shared<ScriptedTransport>(),
												 kalshi::rate_limit_config({}, costs));

	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::DEL, "/portfolio/events/orders/o1", ""), 5.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::DEL, "/portfolio/events/orders/batched",
									R"({"orders":[{"order_id":"a"},{"order_id":"b"}]})"),
					 6.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/portfolio/orders/o1", ""), 2.0);
	// queue_positions is its own operation, which no rule names.
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/portfolio/orders/queue_positions", ""),
					 10.0);
	EXPECT_DOUBLE_EQ(
		transport.cost(HttpMethod::GET, "/portfolio/orders/queue_positions?market_tickers=A", ""),
		10.0);
}

TEST(RateLimitedTransport, MissingAccountLimitsKeepBasicTierDefaults) {
	const kalshi::RateLimitConfig config = kalshi::rate_limit_config(
		kalshi::GetAccountApiLimitsResponse{}, kalshi::GetAccountEndpointCostsResponse{});
	EXPECT_DOUBLE_EQ(config.read.refill_per_second, 200.0);
	EXPECT_DOUBLE_EQ(config.write.capacity, 100.0);
	EXPECT_DOUBLE_EQ(config.default_cost, 10.0);
	EXPECT_EQ(config.costs.size(), kalshi::documented_endpoint_costs().size());
}

TEST(RateLimitedTransport, ConfigComesFromAccountLimits) {
	kalshi::GetAccountApiLimitsResponse limits;
	limits.read = {.refill_rate = 200, .bucket_capacity = 600};
	limits.write = {.refill_rate = 100, .bucket_capacity = 100};
	kalshi::GetAccountEndpointCostsResponse costs;
	costs.default_cost = 10;
	costs.endpoint_costs = {{"DELETE", "/trade-api/v2/portfolio/events/orders/batched", 2},
							{"PATCH", "/ignored", 5}};

	const kalshi::RateLimitConfig config = kalshi::rate_limit_config(limits, costs);

	EXPECT_DOUBLE_EQ(config.read.capacity, 600.0);
	EXPECT_DOUBLE_EQ(config.read.refill_per_second, 200.0);
	EXPECT_DOUBLE_EQ(config.write.capacity, 100.0);
	ASSERT_EQ(config.costs.size(), 1U);
	EXPECT_EQ(config.costs[0].method, kalshi::HttpMethod::DEL);
	EXPECT_DOUBLE_EQ(config.costs[0].cost, 2.0);
}

TEST(RateLimitedTransport, BalanceUsesAnIndependentOneCallBucket) {
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	kalshi::RateLimitConfig config;
	config.read = {.capacity = 0.0, .refill_per_second = 0.0, .initial_tokens = {}};
	config.max_wait = 0ms;
	const kalshi::RateLimitedTransport transport(inner, config);
	EXPECT_DOUBLE_EQ(transport.cost(kalshi::HttpMethod::GET, "/portfolio/balance", {}), 1.0);
	EXPECT_TRUE(transport.get("/portfolio/balance?subaccount=1"));
	const kalshi::Result<kalshi::HttpResponse> limited =
		transport.get("/trade-api/v2/portfolio/balance");
	ASSERT_FALSE(limited);
	EXPECT_EQ(limited.error().code, kalshi::ErrorCode::RateLimited);
	EXPECT_EQ(inner->calls, 1);
}

TEST(RateLimitedTransport, BalanceBudgetDependsOnTheAccountTier) {
	for (const std::string tier :
		 {"basic", "advanced", "expert", "premier", "paragon", "prime", "prestige", "unknown"}) {
		kalshi::GetAccountApiLimitsResponse limits;
		limits.usage_tier = tier;
		const kalshi::RateLimitConfig config = kalshi::rate_limit_config(limits, {});
		const double expected =
			tier == "basic" || tier == "advanced" || tier == "unknown" ? 1.0 : 5.0;
		EXPECT_DOUBLE_EQ(config.balance.capacity, expected) << tier;
		EXPECT_DOUBLE_EQ(config.balance.refill_per_second, expected) << tier;
	}
}

// Kalshi assigns each operation to a bucket; the HTTP method does not decide it.
TEST(RateLimitedTransport, WriteBucketFollowsKalshisOperationList) {
	using kalshi::HttpMethod;
	using kalshi::RateLimitedTransport;
	for (const HttpMethod method : {HttpMethod::PUT, HttpMethod::DEL}) {
		EXPECT_TRUE(
			RateLimitedTransport::is_write(method, "/portfolio/positions/KX-1/exit_trigger"));
	}
	EXPECT_TRUE(RateLimitedTransport::is_write(HttpMethod::POST,
											   "/portfolio/events/orders/with_exit_trigger"));
	EXPECT_TRUE(RateLimitedTransport::is_write(HttpMethod::POST,
											   "/communications/block-trade-proposals/p1/accept"));
	EXPECT_TRUE(RateLimitedTransport::is_write(HttpMethod::POST, "/weather_point_markets"));
	EXPECT_TRUE(RateLimitedTransport::is_write(HttpMethod::POST, "/concert_cancellation_markets"));
	// "This endpoint is charged against your write budget."
	EXPECT_TRUE(RateLimitedTransport::is_write(HttpMethod::POST, "/flight_disruption_markets"));
	EXPECT_TRUE(
		RateLimitedTransport::is_write(HttpMethod::POST, "/portfolio/target_balance_allocation"));
	EXPECT_TRUE(RateLimitedTransport::is_write(HttpMethod::POST,
											   "/trade-api/v2/account/api_usage_level/upgrade"));

	EXPECT_FALSE(
		RateLimitedTransport::is_write(HttpMethod::POST, "/communications/block-trade-proposals"));
	EXPECT_FALSE(RateLimitedTransport::is_write(HttpMethod::POST,
												"/communications/block-trade-proposals/p1/reject"));
	EXPECT_FALSE(RateLimitedTransport::is_write(HttpMethod::DEL,
												"/communications/block-trade-proposals/p1"));
	EXPECT_FALSE(
		RateLimitedTransport::is_write(HttpMethod::POST, "/portfolio/subaccounts/transfer"));
	EXPECT_FALSE(RateLimitedTransport::is_write(HttpMethod::POST,
												"/portfolio/intra_exchange_instance_transfer"));
	EXPECT_FALSE(
		RateLimitedTransport::is_write(HttpMethod::GET, "/portfolio/positions/KX-1/exit_trigger"));
	EXPECT_FALSE(RateLimitedTransport::is_write(HttpMethod::POST,
												"/portfolio/positions/KX-1/exit_trigger/x"));
}

TEST(RateLimitedTransport, IntraAccountTransfersUseTheirOwnBucket) {
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	inner->responses.emplace_back(status(200));
	kalshi::RateLimitConfig config;
	config.read = {.capacity = 10.0, .refill_per_second = 0.001, .initial_tokens = 0.0};
	config.write = config.read;
	config.max_wait = 0ms;
	const kalshi::RateLimitedTransport transport(inner, config);

	const kalshi::Result<kalshi::HttpResponse> transfer =
		transport.post("/portfolio/intra_exchange_instance_transfer", "{}");
	ASSERT_TRUE(transfer.has_value()) << transfer.error().message;
	EXPECT_EQ(inner->calls, 1);
	const kalshi::Result<kalshi::HttpResponse> read = transport.get("/markets");
	ASSERT_FALSE(read.has_value());
	EXPECT_EQ(read.error().code, kalshi::ErrorCode::RateLimited);
	EXPECT_EQ(inner->calls, 1);
}

// Kalshi meters FCM position transfers in their own bucket, neither Read nor
// Write (#137).
TEST(RateLimitedTransport, FcmPositionTransfersDoNotDrawOnRead) {
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	inner->responses.emplace_back(status(200));
	inner->responses.emplace_back(status(200));
	kalshi::RateLimitConfig config;
	config.read = {.capacity = 10.0, .refill_per_second = 0.001, .initial_tokens = 10.0};
	config.write = {.capacity = 10.0, .refill_per_second = 0.001, .initial_tokens = 0.0};
	config.max_wait = 0ms;
	const kalshi::RateLimitedTransport transport(inner, config);

	const kalshi::Result<kalshi::HttpResponse> transfer =
		transport.post("/trade-api/v2/fcm/positions/transfers", "{}");
	ASSERT_TRUE(transfer.has_value()) << transfer.error().message;
	const kalshi::Result<kalshi::HttpResponse> read = transport.get("/markets");
	ASSERT_TRUE(read.has_value()) << read.error().message;
	EXPECT_EQ(inner->calls, 2);
}

TEST(RateLimitedTransport, FcmPositionTransfersArePacedByTheirOwnBucket) {
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	inner->responses.emplace_back(status(200));
	inner->responses.emplace_back(status(200));
	kalshi::RateLimitConfig config;
	config.fcm_transfer = {.capacity = 10.0, .refill_per_second = 0.001, .initial_tokens = {}};
	config.max_wait = 0ms;
	const kalshi::RateLimitedTransport transport(inner, config);

	ASSERT_TRUE(transport.post("/fcm/positions/transfers", "{}").has_value());
	const kalshi::Result<kalshi::HttpResponse> second =
		transport.post("/fcm/positions/transfers?x=1", "{}");
	ASSERT_FALSE(second.has_value());
	EXPECT_EQ(second.error().code, kalshi::ErrorCode::RateLimited);
	EXPECT_EQ(inner->calls, 1);
	// Only the POST is a transfer; reading the route draws on Read.
	EXPECT_TRUE(transport.get("/fcm/positions/transfers").has_value());
	EXPECT_EQ(inner->calls, 2);

	const kalshi::RateLimitConfig defaults;
	EXPECT_DOUBLE_EQ(defaults.fcm_transfer.capacity, 600.0);
	EXPECT_DOUBLE_EQ(defaults.fcm_transfer.refill_per_second, 10.0);
}

// HttpClient adds a missing leading slash, so a relative path is the same
// operation and must reach the same bucket at the same cost.
TEST(RateLimitedTransport, RelativePathsUseTheSameBucketsAndCosts) {
	using kalshi::HttpMethod;
	using kalshi::RateLimitedTransport;
	EXPECT_TRUE(RateLimitedTransport::is_write(HttpMethod::POST, "portfolio/orders"));
	EXPECT_TRUE(RateLimitedTransport::is_write(HttpMethod::POST, "trade-api/v2/portfolio/orders"));
	EXPECT_TRUE(
		RateLimitedTransport::is_write(HttpMethod::PUT, "portfolio/positions/KX-1/exit_trigger"));
	EXPECT_FALSE(RateLimitedTransport::is_write(HttpMethod::POST, "portfolio/orders_other"));

	kalshi::RateLimitConfig config;
	config.costs = {
		{.method = HttpMethod::DEL, .path = "/portfolio/orders/{order_id}", .cost = 2.0}};
	config.read = {.capacity = 10.0, .refill_per_second = 0.001, .initial_tokens = 0.0};
	config.write = config.read;
	config.max_wait = 0ms;
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	for (int i = 0; i < 3; ++i) {
		inner->responses.emplace_back(status(200));
	}
	const RateLimitedTransport transport(inner, config);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::DEL, "portfolio/orders/o1", ""), 2.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "portfolio/balance", ""), 1.0);

	// Read and Write are empty, so each request passes only through its own bucket.
	EXPECT_TRUE(transport.post("fcm/positions/transfers", "{}").has_value());
	EXPECT_TRUE(transport.post("portfolio/intra_exchange_instance_transfer", "{}").has_value());
	EXPECT_TRUE(transport.get("portfolio/balance?subaccount=0").has_value());
	EXPECT_EQ(inner->calls, 3);
}

TEST(RateLimitedTransport, WriteRoutesRespectPathSegmentsAndApiPrefixes) {
	EXPECT_TRUE(kalshi::RateLimitedTransport::is_write(kalshi::HttpMethod::POST,
													   "/communications/rfq_batches"));
	EXPECT_TRUE(kalshi::RateLimitedTransport::is_write(kalshi::HttpMethod::POST,
													   "/trade-api/v2/portfolio/orders"));
	EXPECT_FALSE(kalshi::RateLimitedTransport::is_write(kalshi::HttpMethod::POST,
														"/portfolio/orders_other"));
}

TEST(Retry, InvalidAndExtremePoliciesRemainBounded) {
	kalshi::RetryPolicy policy;
	policy.jitter_factor = 0.0;
	policy.max_delay = std::chrono::milliseconds{-1};
	EXPECT_EQ(kalshi::retry_delay(2, policy), std::chrono::milliseconds::zero());
	policy.max_delay = std::chrono::milliseconds::max();
	policy.initial_delay = policy.max_delay;
	EXPECT_EQ(kalshi::retry_delay(1, policy), policy.max_delay);
	policy.initial_delay = std::chrono::milliseconds{10};
	policy.backoff_multiplier = std::numeric_limits<double>::quiet_NaN();
	policy.jitter_factor = std::numeric_limits<double>::infinity();
	EXPECT_EQ(kalshi::retry_delay(2, policy), std::chrono::milliseconds{10});
	policy.backoff_multiplier = std::numeric_limits<double>::max();
	EXPECT_EQ(kalshi::retry_delay(255, policy), policy.max_delay);
}

TEST(RateLimitedTransport, InvalidCostsNeverBypassPacing) {
	for (const double cost : {-1.0, std::numeric_limits<double>::infinity(),
							  std::numeric_limits<double>::quiet_NaN()}) {
		const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
		kalshi::RateLimitConfig config;
		config.default_cost = cost;
		const kalshi::RateLimitedTransport transport(inner, config);
		const kalshi::Result<kalshi::HttpResponse> result = transport.get("/markets");
		ASSERT_FALSE(result);
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest);
		EXPECT_EQ(inner->calls, 0);
	}
}

TEST(RateLimitedTransport, MaximumWaitDoesNotOverflow) {
	kalshi::RateLimitConfig config;
	config.max_wait = std::chrono::milliseconds::max();
	const kalshi::RateLimitedTransport transport(std::make_shared<ScriptedTransport>(), config);
	EXPECT_TRUE(transport.get("/markets"));
}

TEST(Retry, CappedBackoffStillHasJitter) {
	kalshi::RetryPolicy policy;
	policy.initial_delay = std::chrono::milliseconds{200};
	policy.max_delay = std::chrono::milliseconds{1000};
	policy.jitter_factor = 0.25;
	bool saw_shorter = false;
	for (int sample = 0; sample < 100; ++sample) {
		const std::chrono::milliseconds delay = kalshi::retry_delay(10, policy);
		EXPECT_GE(delay.count(), 750);
		EXPECT_LE(delay, policy.max_delay);
		saw_shorter = saw_shorter || delay < policy.max_delay;
	}
	EXPECT_TRUE(saw_shorter);
}

TEST(RateLimitedTransport, WildcardsRejectEmptyPathSegmentsAndDoubleSlashesDoNotAlias) {
	using kalshi::HttpMethod;
	using kalshi::RateLimitedTransport;

	EXPECT_FALSE(
		RateLimitedTransport::is_write(HttpMethod::POST, "/portfolio/positions//exit_trigger"));
	EXPECT_FALSE(RateLimitedTransport::is_write(HttpMethod::POST,
												"/communications/block-trade-proposals//accept"));
	EXPECT_FALSE(RateLimitedTransport::is_write(HttpMethod::POST, "//portfolio/orders"));
	EXPECT_FALSE(
		RateLimitedTransport::is_write(HttpMethod::POST, "/trade-api/v2//portfolio/orders"));

	kalshi::RateLimitConfig config;
	config.costs = {
		{.method = HttpMethod::DEL, .path = "/portfolio/orders/{order_id}", .cost = 2.0},
		{.method = HttpMethod::GET, .path = "/empty/{}/rule", .cost = 3.0}};
	config.read = {.capacity = 10.0, .refill_per_second = 0.001, .initial_tokens = 10.0};
	config.write = {.capacity = 10.0, .refill_per_second = 0.001, .initial_tokens = 10.0};
	config.max_wait = 0ms;
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	const RateLimitedTransport transport(inner, config);

	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::DEL, "/portfolio/orders/abc", ""), 2.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::DEL, "/portfolio/orders/", ""), 10.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/empty/x/rule", ""), 10.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "//portfolio/balance", ""), 10.0);
	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/trade-api/v2//portfolio/balance", ""), 10.0);

	// Double-slash balance paths are rejected with 404 by Kalshi rather than routed
	// to Balance, so they drain Read at default_cost rather than the balance bucket.
	EXPECT_TRUE(transport.get("//portfolio/balance").has_value());
	const kalshi::Result<kalshi::HttpResponse> next_read = transport.get("/markets");
	ASSERT_FALSE(next_read.has_value());
	EXPECT_EQ(next_read.error().code, kalshi::ErrorCode::RateLimited);
	EXPECT_TRUE(transport.get("/portfolio/balance").has_value());
	EXPECT_EQ(inner->calls, 2);
}

TEST(TokenBucket, RejectsNegativeAndNonFiniteCostsAndAllowsZeroBehindWaiters) {
	kalshi::TokenBucket bucket(
		{.capacity = 10.0, .refill_per_second = 10.0, .initial_tokens = 5.0});
	for (const double invalid :
		 {-1.0, std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
		  std::numeric_limits<double>::quiet_NaN()}) {
		EXPECT_EQ(bucket.wait_time(invalid), std::chrono::nanoseconds::max());
		EXPECT_FALSE(bucket.try_acquire(invalid));
		EXPECT_FALSE(bucket.acquire_for(invalid, 10ms));
	}

	std::latch started(1);
	std::thread waiter([&] {
		started.count_down();
		EXPECT_TRUE(bucket.acquire_for(10.0, 5s));
	});
	started.wait();
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + 5s;
	while (bucket.available() > 0.0 && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(1ms);
	}
	EXPECT_EQ(bucket.wait_time(0.0), std::chrono::nanoseconds::zero());
	EXPECT_TRUE(bucket.try_acquire(0.0));
	EXPECT_TRUE(bucket.acquire_for(0.0, 0ms));
	waiter.join();
}

TEST(RateLimitedTransport, StripsFragmentsAndRejectsMissingInnerTransport) {
	using kalshi::HttpMethod;
	using kalshi::RateLimitedTransport;

	EXPECT_TRUE(RateLimitedTransport::is_write(HttpMethod::POST, "/portfolio/orders#fragment"));
	EXPECT_TRUE(RateLimitedTransport::is_write(HttpMethod::POST,
											   "/trade-api/v2/portfolio/orders#fragment"));
	EXPECT_FALSE(RateLimitedTransport::is_write(HttpMethod::GET, "/portfolio/balance#fragment"));

	const RateLimitedTransport missing(nullptr, {});
	const kalshi::Result<kalshi::HttpResponse> no_inner = missing.get("/markets");
	ASSERT_FALSE(no_inner.has_value());
	EXPECT_EQ(no_inner.error().code, kalshi::ErrorCode::NetworkError);

	kalshi::RateLimitConfig config;
	config.read = {.capacity = 10.0, .refill_per_second = 0.001, .initial_tokens = 0.0};
	config.write = config.read;
	config.transfer = {.capacity = 10.0, .refill_per_second = 0.001, .initial_tokens = {}};
	config.fcm_transfer = {.capacity = 10.0, .refill_per_second = 0.001, .initial_tokens = {}};
	config.max_wait = 0ms;
	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	const RateLimitedTransport transport(inner, config);

	EXPECT_DOUBLE_EQ(transport.cost(HttpMethod::GET, "/portfolio/balance#section", ""), 1.0);
	EXPECT_TRUE(transport.get("/portfolio/balance#section").has_value());
	EXPECT_TRUE(
		transport.post("/portfolio/intra_exchange_instance_transfer#frag", "{}").has_value());
	EXPECT_FALSE(
		transport.post("/portfolio/intra_exchange_instance_transfer?a=1#frag", "{}").has_value());
	EXPECT_TRUE(transport.post("/fcm/positions/transfers#frag", "{}").has_value());
	EXPECT_FALSE(transport.post("/fcm/positions/transfers?a=1#frag", "{}").has_value());
	EXPECT_EQ(inner->calls, 3);
}

TEST(Pagination, CollectPagesHandlesOptionalItemContainers) {
	int calls = 0;
	const kalshi::Result<std::vector<kalshi::StructuredTarget>> collected = kalshi::collect_pages(
		[&](std::string_view cursor) -> kalshi::Result<kalshi::GetStructuredTargetsResponse> {
			++calls;
			if (calls == 1) {
				EXPECT_TRUE(cursor.empty());
				return kalshi::GetStructuredTargetsResponse{
					.structured_targets =
						std::vector<kalshi::StructuredTarget>{{.id = "t1"}, {.id = "t2"}},
					.cursor = "c1"};
			}
			if (calls == 2) {
				EXPECT_EQ(cursor, "c1");
				return kalshi::GetStructuredTargetsResponse{.structured_targets = std::nullopt,
															.cursor = "c2"};
			}
			EXPECT_EQ(cursor, "c2");
			return kalshi::GetStructuredTargetsResponse{
				.structured_targets = std::vector<kalshi::StructuredTarget>{{.id = "t3"}},
				.cursor = std::nullopt};
		},
		&kalshi::GetStructuredTargetsResponse::structured_targets);
	ASSERT_TRUE(collected.has_value()) << collected.error().message;
	ASSERT_EQ(collected->size(), 3U);
	EXPECT_EQ((*collected)[0].id, "t1");
	EXPECT_EQ((*collected)[1].id, "t2");
	EXPECT_EQ((*collected)[2].id, "t3");

	const kalshi::Result<std::vector<kalshi::StructuredTarget>> single = kalshi::collect_pages(
		[](std::string_view) -> kalshi::Result<kalshi::GetStructuredTargetsResponse> {
			return kalshi::GetStructuredTargetsResponse{
				.structured_targets = std::vector<kalshi::StructuredTarget>{{.id = "only"}},
				.cursor = std::nullopt};
		},
		&kalshi::GetStructuredTargetsResponse::structured_targets);
	ASSERT_TRUE(single.has_value());
	ASSERT_EQ(single->size(), 1U);
	EXPECT_EQ((*single)[0].id, "only");

	const kalshi::Result<std::vector<kalshi::StructuredTarget>> empty = kalshi::collect_pages(
		[](std::string_view) -> kalshi::Result<kalshi::GetStructuredTargetsResponse> {
			return kalshi::GetStructuredTargetsResponse{.structured_targets = std::nullopt,
														.cursor = std::nullopt};
		},
		&kalshi::GetStructuredTargetsResponse::structured_targets);
	ASSERT_TRUE(empty.has_value());
	EXPECT_TRUE(empty->empty());

	// Error on page 2 propagates immediately; max_pages = 0 stops without fetching.
	int err_calls = 0;
	const kalshi::Result<std::vector<kalshi::StructuredTarget>> failed = kalshi::collect_pages(
		[&](std::string_view) -> kalshi::Result<kalshi::GetStructuredTargetsResponse> {
			++err_calls;
			if (err_calls == 1) {
				return kalshi::GetStructuredTargetsResponse{
					.structured_targets = std::vector<kalshi::StructuredTarget>{{.id = "t1"}},
					.cursor = "c1"};
			}
			return std::unexpected(kalshi::Error::network("boom"));
		},
		&kalshi::GetStructuredTargetsResponse::structured_targets);
	ASSERT_FALSE(failed.has_value());
	EXPECT_EQ(failed.error().code, kalshi::ErrorCode::NetworkError);

	int zero_calls = 0;
	const kalshi::Result<std::vector<kalshi::StructuredTarget>> capped = kalshi::collect_pages(
		[&](std::string_view) -> kalshi::Result<kalshi::GetStructuredTargetsResponse> {
			++zero_calls;
			return kalshi::GetStructuredTargetsResponse{};
		},
		&kalshi::GetStructuredTargetsResponse::structured_targets, 0);
	ASSERT_TRUE(capped.has_value());
	EXPECT_TRUE(capped->empty());
	EXPECT_EQ(zero_calls, 0);
}

TEST(Retry, NullInnerAndDisabledRetryFlagsReturnImmediately) {
	const kalshi::RetryingTransport null_transport(nullptr, {});
	const kalshi::Result<kalshi::HttpResponse> null_result = null_transport.get("/markets");
	ASSERT_FALSE(null_result.has_value());
	EXPECT_EQ(null_result.error().code, kalshi::ErrorCode::NetworkError);

	const std::shared_ptr<ScriptedTransport> inner = std::make_shared<ScriptedTransport>();
	inner->responses = {status(429), status(503), status(200)};
	kalshi::RetryPolicy policy = fast_policy();
	policy.retry_on_rate_limit = false;
	policy.retry_on_server_error = false;
	const kalshi::RetryingTransport transport(inner, policy);
	const kalshi::Result<kalshi::HttpResponse> rate_limited = transport.get("/markets");
	ASSERT_TRUE(rate_limited.has_value());
	EXPECT_EQ(rate_limited->status_code, 429);
	const kalshi::Result<kalshi::HttpResponse> server_err = transport.get("/markets");
	ASSERT_TRUE(server_err.has_value());
	EXPECT_EQ(server_err->status_code, 503);
	EXPECT_EQ(inner->calls, 2);
}
