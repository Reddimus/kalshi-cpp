// WebSocketClient behavior that needs no server: URL validation, moved-from
// objects, and concurrent calls.

#include "kalshi/signer.hpp"
#include "kalshi/websocket.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "callback_slot.hpp"
#include "http_path.hpp"
#include "orphans.hpp"
#include "reconnect.hpp"
#include "test_signer_fixture.hpp"
#include "ws_endpoint.hpp"

namespace {

kalshi::Signer make_test_signer() {
	return kalshi::test::make_signer();
}

/// Reports every accepted URL, not only the first.
void expect_invalid_url(const std::string& url) {
	const kalshi::Result<kalshi::detail::WsEndpoint> result =
		kalshi::detail::parse_ws_endpoint(url);
	if (result) {
		ADD_FAILURE() << url << " parsed to host " << result->host;
		return;
	}
	EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest) << url;
}

} // namespace

TEST(WsLifecycle, DefaultIsDisconnected) {
	kalshi::Signer signer = make_test_signer();
	kalshi::WebSocketClient ws(signer);
	EXPECT_FALSE(ws.is_connected());
}

TEST(WsLifecycle, ConfigAccessorReturnsConfig) {
	kalshi::Signer signer = make_test_signer();
	kalshi::WsConfig cfg;
	cfg.url = "wss://example.test/ws";
	kalshi::WebSocketClient ws(signer, cfg);
	EXPECT_EQ(ws.config().url, "wss://example.test/ws");
}

TEST(WsLifecycle, InvalidUrlReturnsErrorWithoutNetworkOrExceptions) {
	kalshi::Signer signer = make_test_signer();

	for (const char* url :
		 {"https://example.test/ws", "wss://", "wss:///ws", "wss://user@example.test/ws",
		  "wss://example.test:/ws", "wss://example.test:not-a-port/ws", "wss://example.test:0/ws",
		  "wss://example.test:65536/ws", "wss://example.test:70000/ws", "wss://::1/ws",
		  "wss://[::1/ws", "wss://[]/ws", "wss://[::1]x/ws", "wss://exa mple.test/ws",
		  "wss://example.test/ws#fragment", "wss://example.test?token=value#fragment",
		  "ws://+probe.sock/trade-api/ws/v2", "wss://+probe.sock/trade-api/ws/v2",
		  "ws://[+probe.sock]/trade-api/ws/v2"}) {
		kalshi::WsConfig cfg;
		cfg.url = url;
		kalshi::WebSocketClient ws(signer, cfg);
		kalshi::Result<void> result;
		EXPECT_NO_THROW(result = ws.connect()) << url;
		ASSERT_FALSE(result.has_value()) << url;
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest) << url;
	}
}

// An idle timeout no longer than the ping interval drops healthy connections.
TEST(WsLifecycle, PingIntervalAndIdleTimeoutAreValidatedBeforeConnecting) {
	kalshi::Signer signer = make_test_signer();
	const std::vector<std::pair<std::chrono::seconds, std::chrono::seconds>> invalid{
		{std::chrono::seconds{15}, std::chrono::seconds{15}},
		{std::chrono::seconds{15}, std::chrono::seconds{5}},
		{std::chrono::seconds{0}, std::chrono::seconds{30}},
		{std::chrono::seconds{-1}, std::chrono::seconds{30}},
		{std::chrono::seconds{70000}, std::chrono::seconds{80000}}, // both clamp to 65535
	};
	for (const auto& [ping, idle] : invalid) {
		kalshi::WsConfig cfg;
		cfg.url = "wss://127.0.0.1:1/trade-api/ws/v2";
		cfg.ping_interval = ping;
		cfg.idle_timeout = idle;
		kalshi::WebSocketClient ws(signer, cfg);
		const kalshi::Result<void> result = ws.connect();
		ASSERT_FALSE(result.has_value()) << ping.count() << "/" << idle.count();
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest);
		EXPECT_NE(result.error().message.find("idle_timeout"), std::string::npos);
	}
}

TEST(WsLifecycle, NonPositiveConnectTimeoutIsRejectedBeforeConnecting) {
	kalshi::Signer signer = make_test_signer();
	for (const std::chrono::milliseconds timeout :
		 {std::chrono::milliseconds{0}, std::chrono::milliseconds{-500}}) {
		kalshi::WsConfig cfg;
		cfg.url = "wss://127.0.0.1:1/trade-api/ws/v2";
		cfg.connect_timeout = timeout;
		kalshi::WebSocketClient ws(signer, cfg);
		const kalshi::Result<void> result = ws.connect();
		ASSERT_FALSE(result.has_value()) << timeout.count();
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest);
		EXPECT_NE(result.error().message.find("connect_timeout"), std::string::npos);
	}
}

TEST(WsLifecycle, UrlParserPreservesConnectionPathAndCustomPort) {
	const kalshi::Result<kalshi::detail::WsEndpoint> result =
		kalshi::detail::parse_ws_endpoint("wss://example.test:8443/ws/v2?token=value");
	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(result->host, "example.test");
	EXPECT_EQ(result->path, "/ws/v2?token=value");
	EXPECT_EQ(result->port, 8443);
	EXPECT_TRUE(result->use_ssl);
}

TEST(WsLifecycle, UrlSchemesIgnoreAsciiCase) {
	for (const std::string& scheme :
		 {std::string{"WS"}, std::string{"wS"}, std::string{"WSS"}, std::string{"wSs"}}) {
		const kalshi::Result<kalshi::detail::WsEndpoint> result =
			kalshi::detail::parse_ws_endpoint(scheme + "://example.test/ws");
		ASSERT_TRUE(result) << scheme;
		EXPECT_EQ(result->use_ssl, scheme.size() == 3);
		EXPECT_EQ(result->port, scheme.size() == 3 ? 443 : 80);
	}
}

TEST(WsLifecycle, UrlParserSupportsBracketedIpv6AndQueryOnlyPath) {
	const kalshi::Result<kalshi::detail::WsEndpoint> result =
		kalshi::detail::parse_ws_endpoint("ws://[::1]?token=value");
	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(result->host, "::1");
	EXPECT_EQ(result->path, "/?token=value");
	EXPECT_EQ(result->port, 80);
	EXPECT_FALSE(result->use_ssl);
}

TEST(WsLifecycle, DefaultConfigUrlParsesToTheProductionEndpoint) {
	const kalshi::WsConfig defaults;
	const kalshi::Result<kalshi::detail::WsEndpoint> result =
		kalshi::detail::parse_ws_endpoint(defaults.url);
	ASSERT_TRUE(result.has_value());
	EXPECT_EQ(result->host, "external-api-ws.kalshi.com");
	EXPECT_EQ(result->path, "/trade-api/ws/v2");
	EXPECT_EQ(result->port, 443);
	EXPECT_TRUE(result->use_ssl);

	// The signature covers the path without its query string.
	EXPECT_EQ(kalshi::detail::request_signing_path("", result->path), "/trade-api/ws/v2");
}

TEST(WsLifecycle, ConcurrentConnectAttemptsAreSafe) {
	// Run under ThreadSanitizer, this checks connect() and disconnect()
	// share their state safely.
	kalshi::Signer signer = make_test_signer();
	kalshi::WsConfig cfg;
	cfg.url = "not-a-websocket-url";
	kalshi::WebSocketClient ws(signer, cfg);

	std::atomic<int> unexpected_successes{0};
	std::vector<std::thread> threads;
	threads.reserve(8);
	for (int worker = 0; worker < 8; ++worker) {
		threads.emplace_back([&ws, &unexpected_successes]() {
			for (int attempt = 0; attempt < 200; ++attempt) {
				if (ws.connect().has_value()) {
					unexpected_successes.fetch_add(1);
				}
				ws.disconnect();
			}
		});
	}
	for (std::thread& thread : threads) {
		thread.join();
	}

	EXPECT_EQ(unexpected_successes.load(), 0);
	EXPECT_FALSE(ws.is_connected());
}

TEST(WsLifecycle, MoveConstructLeavesMovedFromSafe) {
	kalshi::Signer signer = make_test_signer();
	kalshi::WebSocketClient a(signer);

	kalshi::WebSocketClient b(std::move(a));
	EXPECT_FALSE(b.is_connected());
	EXPECT_FALSE(a.is_connected()); // NOLINT(bugprone-use-after-move): moved-from must stay safe
}

TEST(WsLifecycle, MoveAssignLeavesMovedFromSafe) {
	kalshi::Signer signer = make_test_signer();
	kalshi::WebSocketClient a(signer);
	kalshi::WebSocketClient b(signer);

	b = std::move(a);
	EXPECT_FALSE(b.is_connected());
	EXPECT_FALSE(a.is_connected()); // NOLINT(bugprone-use-after-move)
}

TEST(WsLifecycle, MovedFromCommandsReturnErrors) {
	kalshi::Signer signer = make_test_signer();
	kalshi::WebSocketClient a(signer);
	kalshi::WebSocketClient b(std::move(a));

	// NOLINTBEGIN(bugprone-use-after-move)
	EXPECT_FALSE(a.subscribe(kalshi::ws::Channel::Ticker).has_value());
	EXPECT_FALSE(a.unsubscribe({1, kalshi::ws::Channel::Ticker}).has_value());
	EXPECT_FALSE(a.update_subscription(
					  {1, kalshi::ws::Channel::Ticker},
					  {.market_ticker = "KXA", .action = kalshi::ws::UpdateAction::AddMarkets})
					 .has_value());
	EXPECT_FALSE(a.add_markets({1, kalshi::ws::Channel::Ticker}, {"KXA"}).has_value());
	EXPECT_FALSE(a.remove_markets({1, kalshi::ws::Channel::Ticker}, {"KXA"}).has_value());
	EXPECT_FALSE(a.request_snapshot({1, kalshi::ws::Channel::OrderbookDelta}, {"KXA"}).has_value());
	EXPECT_FALSE(a.list_subscriptions().has_value());
	EXPECT_FALSE(a.connect().has_value());
	EXPECT_TRUE(a.subscriptions().empty());
	EXPECT_EQ(a.state(), kalshi::WsState::Disconnected);
	// NOLINTEND(bugprone-use-after-move)
}

TEST(WsLifecycle, MovedFromAccessorsAndSettersAreSafe) {
	kalshi::Signer signer = make_test_signer();
	kalshi::WebSocketClient a(signer);
	kalshi::WebSocketClient b(std::move(a));

	// NOLINTBEGIN(bugprone-use-after-move)
	EXPECT_EQ(a.config().url, kalshi::WsConfig{}.url);
	a.on_message([](const kalshi::WsMessage&) {});
	a.on_error([](const kalshi::WsError&) {});
	a.on_state_change([](kalshi::WsState) {});
	a.disconnect();
	// NOLINTEND(bugprone-use-after-move)
}

TEST(WsLifecycle, SubscriptionsWaitForAConnection) {
	kalshi::Signer signer = make_test_signer();
	kalshi::WebSocketClient ws(signer);
	const kalshi::Result<kalshi::ws::Subscription> ticker = ws.subscribe(
		kalshi::ws::Channel::Ticker, kalshi::ws::SubscribeParams{.market_tickers = {"A"}});
	ASSERT_TRUE(ticker.has_value());
	EXPECT_EQ(ws.subscriptions(), (std::vector<kalshi::ws::Subscription>{*ticker}));
	EXPECT_TRUE(ws.add_markets(*ticker, {"B"}).has_value());
	EXPECT_FALSE(ws.list_subscriptions().has_value()); // needs a connection
	EXPECT_FALSE(ws.subscribe(kalshi::ws::Channel::Unknown).has_value());

	EXPECT_TRUE(ws.unsubscribe(*ticker).has_value());
	EXPECT_TRUE(ws.subscriptions().empty());
	EXPECT_FALSE(ws.unsubscribe(*ticker).has_value());
}

TEST(WsLifecycle, InvalidOrderbookIntervalsDoNotCreateSubscriptions) {
	kalshi::Signer signer = make_test_signer();
	kalshi::WebSocketClient ws(signer);
	for (const kalshi::ws::UpdateIntervalMs interval :
		 {kalshi::ws::UpdateIntervalMs::Unknown, static_cast<kalshi::ws::UpdateIntervalMs>(1)}) {
		const kalshi::Result<kalshi::ws::Subscription> result =
			ws.subscribe(kalshi::ws::Channel::OrderbookDelta,
						 {.market_ticker = "A", .update_interval_ms = interval});
		ASSERT_FALSE(result);
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest);
		EXPECT_TRUE(ws.subscriptions().empty());
	}
	for (const kalshi::ws::UpdateIntervalMs interval :
		 {kalshi::ws::UpdateIntervalMs::V0, kalshi::ws::UpdateIntervalMs::V100,
		  kalshi::ws::UpdateIntervalMs::V1000}) {
		const kalshi::Result<kalshi::ws::Subscription> result =
			ws.subscribe(kalshi::ws::Channel::OrderbookDelta,
						 {.market_ticker = "A", .update_interval_ms = interval});
		ASSERT_TRUE(result);
		ASSERT_TRUE(ws.unsubscribe(*result));
	}
}

TEST(WsLifecycle, RepeatedOrderbookSubscribeKeepsTheOriginalHandle) {
	kalshi::Signer signer = make_test_signer();
	kalshi::WebSocketClient ws(signer);
	const kalshi::Result<kalshi::ws::Subscription> first =
		ws.subscribe(kalshi::ws::Channel::OrderbookDelta, {.market_ticker = "A"});
	ASSERT_TRUE(first);
	const kalshi::Result<kalshi::ws::Subscription> second =
		ws.subscribe(kalshi::ws::Channel::OrderbookDelta, {.market_ticker = "B"});
	ASSERT_FALSE(second);
	EXPECT_EQ(second.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_EQ(ws.subscriptions(), (std::vector<kalshi::ws::Subscription>{*first}));
	EXPECT_TRUE(ws.add_markets(*first, {"B"}));
	ASSERT_TRUE(ws.unsubscribe(*first));
	EXPECT_TRUE(ws.subscribe(kalshi::ws::Channel::OrderbookDelta, {.market_ticker = "C"}));
}

TEST(WsLifecycle, CallbackMayReplaceItselfWithoutDeadlocking) {
	kalshi::detail::CallbackSlot<void(int)> callback;
	int observed = 0;
	callback.set([&](int value) {
		observed = value;
		callback.set([](int) {});
	});
	callback.invoke(42);
	EXPECT_EQ(observed, 42);
}

TEST(WsEndpoint, RejectsControlBytesAndWhitespaceAnywhereInTheUrl) {
	for (const char byte : {'\0', '\n', '\r', '\t', ' ', '\x7f'}) {
		const std::string url = std::string("wss://example.test/path") + byte + "suffix";
		const kalshi::Result<kalshi::detail::WsEndpoint> result =
			kalshi::detail::parse_ws_endpoint(url);
		ASSERT_FALSE(result);
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest);
	}
}

// libwebsockets reads a host that starts with `+` as a UNIX socket path, so the
// signed handshake would go to a local socket instead of the network.
TEST(WsEndpoint, RejectsHostsLibwebsocketsReadsAsUnixSocketPaths) {
	for (const char* url :
		 {"ws://+probe.sock/trade-api/ws/v2", "wss://+probe.sock/trade-api/ws/v2",
		  "ws://[+probe.sock]/trade-api/ws/v2", "wss://[+probe.sock]:8443/trade-api/ws/v2",
		  "ws://+probe.sock:8080/trade-api/ws/v2", "ws://+/trade-api/ws/v2",
		  "ws://[+]/trade-api/ws/v2"}) {
		expect_invalid_url(url);
	}
}

TEST(WsEndpoint, RejectsHostsThatAreNotDnsNamesOrIpLiterals) {
	const std::string long_label(64, 'a');
	std::string long_name;
	while (long_name.size() <= 253) {
		long_name += "abcdefgh.";
	}
	long_name += "test";
	for (const std::string& host : {
			 // Characters outside letters, digits, `-`, `_`, and `.`.
			 std::string{"exam+ple.test"},
			 std::string{"example.test+"},
			 std::string{"%2Bprobe.sock"},
			 std::string{"exam%41ple.test"},
			 std::string{"example.test,other.test"},
			 std::string{"exam!ple.test"},
			 std::string{"exam$ple.test"},
			 std::string{"exam&ple.test"},
			 std::string{"exam'ple.test"},
			 std::string{"(example).test"},
			 std::string{"*.example.test"},
			 std::string{"example.test;x"},
			 std::string{"exam=ple.test"},
			 std::string{"~example.test"},
			 std::string{"exam\\ple.test"},
			 std::string{"exam\"ple.test"},
			 std::string{"exam<ple>.test"},
			 std::string{"exam|ple.test"},
			 std::string{"exam^ple.test"},
			 std::string{"exam`ple.test"},
			 std::string{"{example}.test"},
			 std::string{"exam[ple].test"},
			 std::string{"ex\xc3\xa4"
						 "mple.test"},
			 // Empty labels and oversized names.
			 std::string{"."},
			 std::string{".."},
			 std::string{".example.test"},
			 std::string{"example..test"},
			 std::string{"example.test.."},
			 long_label + ".test",
			 long_name,
			 // Brackets hold only an IPv6 address.
			 std::string{"[example.test]"},
			 std::string{"[::g]"},
			 std::string{"[1234]"},
			 std::string{"[127.0.0.1]"},
			 std::string{"[[::1]]"},
			 std::string{"[::1%25en0]"},
			 std::string{"[fe80::1%en0]"},
			 std::string{"[::1-]"},
			 std::string{"[::1_]"},
			 "[" + std::string(46, ':') + "]",
		 }) {
		expect_invalid_url("wss://" + host + "/ws");
		expect_invalid_url("ws://" + host + ":8080/ws?token=value");
	}
}

TEST(WsEndpoint, AcceptsDnsNamesAndIpLiterals) {
	struct Case {
		std::string url;
		std::string host;
		int port;
	};
	const std::string max_label(63, 'a');
	for (const Case& expected : {
			 Case{"wss://external-api-ws.kalshi.com/trade-api/ws/v2", "external-api-ws.kalshi.com",
				  443},
			 Case{"ws://localhost:8080/ws", "localhost", 8080},
			 Case{"ws://127.0.0.1:9001/ws", "127.0.0.1", 9001},
			 Case{"wss://EXAMPLE.Test/ws", "EXAMPLE.Test", 443},
			 Case{"wss://xn--bcher-kva.example/ws", "xn--bcher-kva.example", 443},
			 Case{"wss://example.test./ws", "example.test.", 443},
			 Case{"wss://" + max_label + ".test/ws", max_label + ".test", 443},
			 // Not a valid host name, but resolvers accept it and container
			 // service names use it.
			 Case{"ws://kalshi_mock:9001/ws", "kalshi_mock", 9001},
			 Case{"ws://[::1]:8443/ws", "::1", 8443},
			 Case{"ws://[::]/ws", "::", 80},
			 Case{"ws://[2001:db8::1]/ws", "2001:db8::1", 80},
			 Case{"ws://[2001:DB8:0:0:0:0:0:ABCD]?token=value", "2001:DB8:0:0:0:0:0:ABCD", 80},
			 Case{"ws://[::ffff:192.0.2.1]/ws", "::ffff:192.0.2.1", 80},
		 }) {
		const kalshi::Result<kalshi::detail::WsEndpoint> result =
			kalshi::detail::parse_ws_endpoint(expected.url);
		ASSERT_TRUE(result) << expected.url;
		EXPECT_EQ(result->host, expected.host);
		EXPECT_EQ(result->port, expected.port) << expected.url;
	}
}

TEST(WsEndpoint, RejectsIpv6AddressesOverTls) {
	// libwebsockets before 5.1 checks such a server's certificate against no
	// name, so a trusted certificate for any host would pass.
	for (const char* url : {"wss://[::1]/ws", "wss://[::1]:8443/ws", "WSS://[2001:db8::1]/ws",
							"wss://[::ffff:192.0.2.1]:443/ws?token=value"}) {
		const kalshi::Result<kalshi::detail::WsEndpoint> result =
			kalshi::detail::parse_ws_endpoint(url);
		ASSERT_FALSE(result) << url;
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest) << url;
		EXPECT_NE(result.error().message.find("IPv6"), std::string::npos) << url;
	}
}

TEST(WsEndpoint, AuthorityBracketsIpv6AndOmitsOnlyTheSchemesDefaultPort) {
	struct Case {
		std::string url;
		std::string authority;
	};
	for (const Case& expected : {
			 Case{"wss://external-api-ws.kalshi.com/trade-api/ws/v2", "external-api-ws.kalshi.com"},
			 Case{"wss://example.test:443/ws", "example.test"},
			 Case{"wss://example.test:8443/ws", "example.test:8443"},
			 Case{"wss://example.test:80/ws", "example.test:80"},
			 Case{"ws://example.test/ws", "example.test"},
			 Case{"ws://example.test:80/ws", "example.test"},
			 Case{"ws://example.test:443/ws", "example.test:443"},
			 Case{"ws://127.0.0.1:9001/ws", "127.0.0.1:9001"},
			 Case{"wss://127.0.0.1/ws", "127.0.0.1"},
			 Case{"ws://[::1]/ws", "[::1]"},
			 Case{"ws://[::1]:80?token=value", "[::1]"},
			 Case{"ws://[2001:db8::1]:8080/ws", "[2001:db8::1]:8080"},
		 }) {
		const kalshi::Result<kalshi::detail::WsEndpoint> result =
			kalshi::detail::parse_ws_endpoint(expected.url);
		ASSERT_TRUE(result) << expected.url;
		EXPECT_EQ(result->authority, expected.authority) << expected.url;
	}
}

TEST(WsLifecycle, ConnectRejectsAnIpv6AddressOverTls) {
	kalshi::WsConfig cfg;
	cfg.url = "wss://[::1]:8443/trade-api/ws/v2";
	kalshi::WebSocketClient ws(make_test_signer(), cfg);
	const kalshi::Result<void> result = ws.connect();
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_NE(result.error().message.find("IPv6"), std::string::npos);
	EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);
}

TEST(WsReconnect, BoundsNegativeAndExtremeTimerDurations) {
	kalshi::WsConfig config;
	config.reconnect_delay = std::chrono::milliseconds{-1};
	config.max_reconnect_delay = std::chrono::milliseconds{-1};
	EXPECT_EQ(kalshi::detail::reconnect_delay(config, 100, 1.0), std::chrono::milliseconds::zero());
	config.reconnect_delay = std::chrono::milliseconds::max();
	config.max_reconnect_delay = std::chrono::milliseconds::max();
	const std::chrono::milliseconds delay = kalshi::detail::reconnect_delay(config, 100, 1.0);
	EXPECT_GT(delay, std::chrono::milliseconds::zero());
	EXPECT_LE(std::chrono::duration_cast<std::chrono::microseconds>(delay),
			  std::chrono::microseconds::max() / 2);
	config.reconnect_delay = std::chrono::milliseconds{100};
	config.max_reconnect_delay = std::chrono::milliseconds{400};
	EXPECT_EQ(kalshi::detail::reconnect_delay(config, 10, 0.5), std::chrono::milliseconds{200});
}

TEST(WsReconnect, PositiveMillisecondDelayNeverRoundsDownToZero) {
	kalshi::WsConfig config;
	config.reconnect_delay = std::chrono::milliseconds{1};
	config.max_reconnect_delay = std::chrono::milliseconds{1};
	EXPECT_EQ(kalshi::detail::reconnect_delay(config, 0, 0.5), std::chrono::milliseconds{1});
}

TEST(CallbackSlot, ReplacedCapturesCanReenterRegistration) {
	kalshi::detail::CallbackSlot<void()> slot;
	bool released = false;
	struct Reenter {
		kalshi::detail::CallbackSlot<void()>* slot;
		bool* released;
		~Reenter() {
			slot->set({});
			*released = true;
		}
	};
	std::shared_ptr<Reenter> capture = std::make_shared<Reenter>();
	capture->slot = &slot;
	capture->released = &released;
	slot.set([capture] {});
	capture.reset();
	slot.set({});
	EXPECT_TRUE(released);
	slot.invoke();
}

// A client destroyed in its own callback leaves its network thread behind.
// Adopting the next one joins those that have finished, so they don't pile up.
TEST(WsOrphans, AdoptingJoinsFinishedOrphansAndKeepsRunningOnes) {
	kalshi::detail::Orphans orphans;
	const auto finish_at_once = [] { // auto-ok: lambda
		std::shared_ptr<std::atomic<bool>> finished = std::make_shared<std::atomic<bool>>(false);
		std::thread thread([finished] { finished->store(true, std::memory_order_release); });
		while (!finished->load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		return std::pair{std::move(thread), std::move(finished)};
	};

	auto [first, first_finished] = finish_at_once(); // auto-ok: structured binding
	orphans.adopt(std::move(first), std::move(first_finished));
	EXPECT_EQ(orphans.size(), 1U);

	std::promise<void> release;
	std::shared_future<void> released = release.get_future().share();
	std::shared_ptr<std::atomic<bool>> running_finished =
		std::make_shared<std::atomic<bool>>(false);
	std::thread running([released, running_finished] {
		released.wait();
		running_finished->store(true, std::memory_order_release);
	});
	orphans.adopt(std::move(running), running_finished);
	EXPECT_EQ(orphans.size(), 1U); // the first was joined; the running one stays

	auto [third, third_finished] = finish_at_once(); // auto-ok: structured binding
	orphans.adopt(std::move(third), std::move(third_finished));
	EXPECT_EQ(orphans.size(), 2U); // still running, so not joined

	release.set_value();
	while (!running_finished->load(std::memory_order_acquire)) {
		std::this_thread::yield();
	}
	auto [fourth, fourth_finished] = finish_at_once(); // auto-ok: structured binding
	orphans.adopt(std::move(fourth), std::move(fourth_finished));
	EXPECT_EQ(orphans.size(), 1U);

	EXPECT_TRUE(orphans.reap());
	EXPECT_EQ(orphans.size(), 0U);
}
