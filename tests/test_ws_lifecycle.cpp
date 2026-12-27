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
#include "orphans.hpp"
#include "reconnect.hpp"
#include "test_signer_fixture.hpp"
#include "ws_endpoint.hpp"

namespace {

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
	kalshi::Signer signer = kalshi::test::make_signer();
	kalshi::WebSocketClient ws(signer);
	EXPECT_FALSE(ws.is_connected());
}

TEST(WsLifecycle, ConfigAccessorReturnsConfig) {
	kalshi::Signer signer = kalshi::test::make_signer();
	kalshi::WsConfig cfg;
	cfg.url = "wss://example.test/ws";
	kalshi::WebSocketClient ws(signer, cfg);
	EXPECT_EQ(ws.config().url, "wss://example.test/ws");
}

TEST(WsLifecycle, InvalidUrlReturnsErrorWithoutNetworkOrExceptions) {
	kalshi::Signer signer = kalshi::test::make_signer();

	for (const char* url : {"https://example.test/ws",
							"wss://",
							"wss:///ws",
							"wss://user@example.test/ws",
							"wss://example.test:/ws",
							"wss://example.test:not-a-port/ws",
							"wss://example.test:0/ws",
							"wss://example.test:65536/ws",
							"wss://example.test:70000/ws",
							"wss://::1/ws",
							"wss://[::1/ws",
							"wss://[]/ws",
							"wss://[::1]x/ws",
							"wss://exa mple.test/ws",
							"wss://example.test/ws#fragment",
							"wss://example.test?token=value#fragment",
							"ws://+probe.sock/trade-api/ws/v2",
							"wss://+probe.sock/trade-api/ws/v2",
							"ws://[+probe.sock]/trade-api/ws/v2",
							"wss://[::1]:8443/trade-api/ws/v2"}) {
		kalshi::WsConfig cfg;
		cfg.url = url;
		kalshi::WebSocketClient ws(signer, cfg);
		kalshi::Result<void> result;
		EXPECT_NO_THROW(result = ws.connect()) << url;
		ASSERT_FALSE(result.has_value()) << url;
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest) << url;
		EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected) << url;
	}
}

// An idle timeout no longer than the ping interval drops healthy connections.
TEST(WsLifecycle, PingIntervalAndIdleTimeoutAreValidatedBeforeConnecting) {
	kalshi::Signer signer = kalshi::test::make_signer();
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
	kalshi::Signer signer = kalshi::test::make_signer();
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

TEST(WsLifecycle, ConcurrentConnectAttemptsAreSafe) {
	// Run under ThreadSanitizer, this checks connect() and disconnect()
	// share their state safely.
	kalshi::Signer signer = kalshi::test::make_signer();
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

TEST(WsLifecycle, MoveAssignLeavesMovedFromSafe) {
	kalshi::Signer signer = kalshi::test::make_signer();
	kalshi::WebSocketClient a(signer);
	kalshi::WebSocketClient b(signer);

	struct DisconnectOnRelease {
		kalshi::WebSocketClient* client;
		kalshi::WebSocketClient* source;
		~DisconnectOnRelease() {
			// A callback may be the last owner of the move source.
			EXPECT_TRUE(source->subscriptions().empty());
			client->disconnect();
		}
	};
	b.on_error(
		[release = std::make_shared<DisconnectOnRelease>(&b, &a)](const kalshi::WsError&) {});
	ASSERT_TRUE(a.subscribe(kalshi::ws::Channel::Trade));
	b = std::move(a);
	EXPECT_EQ(b.subscriptions().size(), 1U);
	EXPECT_FALSE(b.is_connected());
	EXPECT_FALSE(a.is_connected()); // NOLINT(bugprone-use-after-move)
}

TEST(WsLifecycle, MovedFromCommandsReturnErrors) {
	kalshi::Signer signer = kalshi::test::make_signer();
	kalshi::WebSocketClient a(signer);
	kalshi::WebSocketClient b(std::move(a));
	EXPECT_FALSE(b.is_connected());

	// NOLINTBEGIN(bugprone-use-after-move)
	EXPECT_FALSE(a.is_connected());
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
	kalshi::Signer signer = kalshi::test::make_signer();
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
	kalshi::Signer signer = kalshi::test::make_signer();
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
	kalshi::Signer signer = kalshi::test::make_signer();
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
	kalshi::Signer signer = kalshi::test::make_signer();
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

TEST(WsLifecycle, ClosingCallbackRejectsReregistrationDuringRelease) {
	using Slot = kalshi::detail::CallbackSlot<void()>;
	struct RegisterOnRelease {
		Slot* slot;
		~RegisterOnRelease() {
			slot->set([] { FAIL() << "callback registered during teardown"; });
		}
	};
	Slot callback;
	callback.set([release = std::make_shared<RegisterOnRelease>(&callback)] {});
	callback.close();
	callback.invoke();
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

TEST(WsEndpoint, AcceptsDnsNamesIpLiteralsAndSchemesInAnyCase) {
	struct Case {
		std::string url;
		std::string host;
		int port;
		bool use_ssl;
		std::string path{"/ws"};
	};
	const std::string max_label(63, 'a');
	for (const Case& expected : {
			 Case{kalshi::WsConfig{}.url, "external-api-ws.kalshi.com", 443, true,
				  "/trade-api/ws/v2"},
			 Case{"wss://example.test:8443/ws/v2?token=value", "example.test", 8443, true,
				  "/ws/v2?token=value"},
			 Case{"WS://example.test/ws", "example.test", 80, false},
			 Case{"wS://example.test/ws", "example.test", 80, false},
			 Case{"WSS://example.test/ws", "example.test", 443, true},
			 Case{"wSs://example.test/ws", "example.test", 443, true},
			 Case{"ws://localhost:8080/ws", "localhost", 8080, false},
			 Case{"ws://127.0.0.1:9001/ws", "127.0.0.1", 9001, false},
			 Case{"wss://EXAMPLE.Test/ws", "EXAMPLE.Test", 443, true},
			 Case{"wss://xn--bcher-kva.example/ws", "xn--bcher-kva.example", 443, true},
			 Case{"wss://example.test./ws", "example.test.", 443, true},
			 Case{"wss://" + max_label + ".test/ws", max_label + ".test", 443, true},
			 // Not a valid host name, but resolvers accept it and container
			 // service names use it.
			 Case{"ws://kalshi_mock:9001/ws", "kalshi_mock", 9001, false},
			 Case{"ws://[::1]:8443/ws", "::1", 8443, false},
			 Case{"ws://[::]/ws", "::", 80, false},
			 Case{"ws://[2001:db8::1]/ws", "2001:db8::1", 80, false},
			 Case{"ws://[2001:DB8:0:0:0:0:0:ABCD]?token=value", "2001:DB8:0:0:0:0:0:ABCD", 80,
				  false, "/?token=value"},
			 Case{"ws://[::ffff:192.0.2.1]/ws", "::ffff:192.0.2.1", 80, false},
		 }) {
		const kalshi::Result<kalshi::detail::WsEndpoint> result =
			kalshi::detail::parse_ws_endpoint(expected.url);
		ASSERT_TRUE(result) << expected.url;
		EXPECT_EQ(result->host, expected.host);
		EXPECT_EQ(result->port, expected.port) << expected.url;
		EXPECT_EQ(result->path, expected.path) << expected.url;
		EXPECT_EQ(result->use_ssl, expected.use_ssl) << expected.url;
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
// Non-blocking OS-level try_join() reaps exited workers without stalling on running ones.
TEST(WsOrphans, AdoptingJoinsFinishedOrphansAndKeepsRunningOnes) {
	kalshi::detail::Orphans orphans;
	const auto wait_for_exit = [](const std::shared_ptr<std::atomic<bool>>& done) {
		while (!done->load(std::memory_order_acquire)) {
			std::this_thread::yield();
		}
		// Give the OS kernel a moment to publish thread exit for non-blocking try_join().
		std::this_thread::sleep_for(std::chrono::milliseconds{20});
	};
	const auto finish_at_once = [&wait_for_exit] {
		std::shared_ptr<std::atomic<bool>> done = std::make_shared<std::atomic<bool>>(false);
		kalshi::detail::WorkerThread thread(
			[done] { done->store(true, std::memory_order_release); });
		wait_for_exit(done);
		return thread;
	};

	kalshi::detail::WorkerThread first = finish_at_once();
	orphans.adopt(std::move(first));
	{
		const std::chrono::steady_clock::time_point deadline =
			std::chrono::steady_clock::now() + std::chrono::seconds{5};
		while (orphans.size() != 0U && std::chrono::steady_clock::now() < deadline) {
			orphans.adopt(finish_at_once());
			std::this_thread::yield();
		}
		EXPECT_EQ(orphans.size(), 0U);
	}

	std::promise<void> release;
	std::shared_future<void> released = release.get_future().share();
	std::shared_ptr<std::atomic<bool>> exited = std::make_shared<std::atomic<bool>>(false);
	kalshi::detail::WorkerThread running([released, exited] {
		released.wait();
		exited->store(true, std::memory_order_release);
	});
	orphans.adopt(std::move(running));
	EXPECT_EQ(orphans.size(), 1U);

	// Releasing the queued worker and adopting an already-exited incoming worker
	// must still sweep and empty the orphan queue.
	release.set_value();
	wait_for_exit(exited);
	{
		const std::chrono::steady_clock::time_point deadline =
			std::chrono::steady_clock::now() + std::chrono::seconds{5};
		while (orphans.size() != 0U && std::chrono::steady_clock::now() < deadline) {
			orphans.adopt(finish_at_once());
			std::this_thread::yield();
		}
		EXPECT_EQ(orphans.size(), 0U);
	}
}

TEST(WsOrphans, AdoptingNeverBlocksOnStuckOrphanAndStillReapsLaterExits) {
	kalshi::detail::Orphans orphans;
	std::promise<void> release_stuck;
	std::shared_future<void> released = release_stuck.get_future().share();
	kalshi::detail::WorkerThread stuck([released] { released.wait(); });
	orphans.adopt(std::move(stuck));
	EXPECT_EQ(orphans.size(), 1U);

	std::shared_ptr<std::atomic<bool>> later_done = std::make_shared<std::atomic<bool>>(false);
	kalshi::detail::WorkerThread later(
		[later_done] { later_done->store(true, std::memory_order_release); });
	while (!later_done->load(std::memory_order_acquire)) {
		std::this_thread::yield();
	}
	std::this_thread::sleep_for(std::chrono::milliseconds{20});
	std::future<void> adopted =
		std::async(std::launch::async, [&] { orphans.adopt(std::move(later)); });
	EXPECT_EQ(adopted.wait_for(std::chrono::seconds{1}), std::future_status::ready);

	{
		const std::chrono::steady_clock::time_point deadline =
			std::chrono::steady_clock::now() + std::chrono::seconds{5};
		while (orphans.size() > 1U && std::chrono::steady_clock::now() < deadline) {
			std::shared_ptr<std::atomic<bool>> probe_done =
				std::make_shared<std::atomic<bool>>(false);
			kalshi::detail::WorkerThread probe(
				[probe_done] { probe_done->store(true, std::memory_order_release); });
			while (!probe_done->load(std::memory_order_acquire)) {
				std::this_thread::yield();
			}
			std::this_thread::sleep_for(std::chrono::milliseconds{10});
			orphans.adopt(std::move(probe));
		}
		EXPECT_EQ(orphans.size(), 1U);
	}

	release_stuck.set_value();
	(void)orphans.reap();
	EXPECT_EQ(orphans.size(), 0U);
}

TEST(WsOrphans, ReapExitingDetachesCurrentThreadAndLaterAdoptDetachesCleanly) {
	struct SharedState {
		std::shared_ptr<kalshi::detail::Orphans> orphans{
			std::make_shared<kalshi::detail::Orphans>()};
		std::promise<void> adopted_self;
		std::shared_future<void> adopted_future{adopted_self.get_future().share()};
		std::promise<void> release;
		std::shared_future<void> released{release.get_future().share()};
		std::promise<void> self_done;
		std::promise<void> late_release;
		std::shared_future<void> late_released{late_release.get_future().share()};
		std::promise<void> late_done;
	};
	const std::shared_ptr<SharedState> state = std::make_shared<SharedState>();
	std::future<void> self_done_future = state->self_done.get_future();
	std::future<void> late_done_future = state->late_done.get_future();

	kalshi::detail::WorkerThread self_worker([state] {
		state->adopted_future.wait();
		(void)state->orphans->reap(true);
		state->released.wait();
		state->self_done.set_value();
	});
	state->orphans->adopt(std::move(self_worker));
	state->adopted_self.set_value();
	state->release.set_value();
	ASSERT_EQ(self_done_future.wait_for(std::chrono::seconds{5}), std::future_status::ready);

	// After reap(true) completes with an empty queue, later adopt() detaches without queuing.
	EXPECT_EQ(state->orphans->size(), 0U);
	kalshi::detail::WorkerThread late_worker([state] {
		state->late_released.wait();
		state->late_done.set_value();
	});
	state->orphans->adopt(std::move(late_worker));
	EXPECT_EQ(state->orphans->size(), 0U);
	state->late_release.set_value();
	ASSERT_EQ(late_done_future.wait_for(std::chrono::seconds{5}), std::future_status::ready);
}

TEST(WsRetiredJoiner, JoinsEnqueuedWorkersAndWaitsUntilIdle) {
	const std::shared_ptr<std::atomic<int>> completed = std::make_shared<std::atomic<int>>(0);
	std::shared_ptr<kalshi::detail::RetiredJoiner> joiner =
		std::make_shared<kalshi::detail::RetiredJoiner>(16U);
	for (int i = 0; i < 16; ++i) {
		kalshi::detail::WorkerThread worker(
			[completed] { completed->fetch_add(1, std::memory_order_release); });
		ASSERT_TRUE(joiner->enqueue(worker));
		EXPECT_FALSE(worker.joinable());
	}
	joiner->wait_idle();
	EXPECT_EQ(completed->load(std::memory_order_acquire), 16);
	EXPECT_EQ(joiner->pending(), 0U);

	kalshi::detail::WorkerThread extra(
		[completed] { completed->fetch_add(1, std::memory_order_release); });
	ASSERT_TRUE(joiner->enqueue(extra));
	kalshi::detail::Orphans orphans;
	orphans.adopt_joiner(std::move(joiner));
	(void)orphans.reap(true);
	EXPECT_EQ(completed->load(std::memory_order_acquire), 17);
	EXPECT_EQ(orphans.size(), 0U);

	// Exiting from a worker currently being joined by an adopted RetiredJoiner
	// must detach the joiner rather than deadlocking in pthread_join().
	struct ExitJoinState {
		std::shared_ptr<kalshi::detail::Orphans> pool{std::make_shared<kalshi::detail::Orphans>()};
		std::promise<void> adopted;
		std::shared_future<void> adopted_future{adopted.get_future().share()};
		std::promise<void> exited;
	};
	const std::shared_ptr<ExitJoinState> exit_state = std::make_shared<ExitJoinState>();
	std::future<void> exited_future = exit_state->exited.get_future();
	std::shared_ptr<kalshi::detail::RetiredJoiner> exit_joiner =
		std::make_shared<kalshi::detail::RetiredJoiner>();
	kalshi::detail::WorkerThread exit_worker([exit_state] {
		exit_state->adopted_future.wait();
		(void)exit_state->pool->reap(true);
		exit_state->exited.set_value();
	});
	ASSERT_TRUE(exit_joiner->enqueue(exit_worker));
	exit_state->pool->adopt_joiner(exit_joiner);
	const std::chrono::steady_clock::time_point join_deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds{5};
	while (!exit_joiner->is_joining() && std::chrono::steady_clock::now() < join_deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}
	ASSERT_TRUE(exit_joiner->is_joining());
	exit_joiner.reset();
	exit_state->adopted.set_value();
	ASSERT_EQ(exited_future.wait_for(std::chrono::seconds{5}), std::future_status::ready);
	EXPECT_EQ(exit_state->pool->size(), 0U);

	std::shared_ptr<kalshi::detail::RetiredJoiner> stopped_joiner =
		std::make_shared<kalshi::detail::RetiredJoiner>();
	kalshi::detail::WorkerThread first(
		[completed] { completed->fetch_add(1, std::memory_order_release); });
	ASSERT_TRUE(stopped_joiner->enqueue(first));
	stopped_joiner->shutdown_and_join();
	EXPECT_EQ(completed->load(std::memory_order_acquire), 18);

	kalshi::detail::WorkerThread rejected(
		[completed] { completed->fetch_add(1, std::memory_order_release); });
	EXPECT_FALSE(stopped_joiner->enqueue(rejected));
	ASSERT_TRUE(rejected.joinable());
	rejected.join();
	EXPECT_EQ(completed->load(std::memory_order_acquire), 19);
}

TEST(WsRetiredJoiner, RejectsWorkersOnceCapacityIsExhaustedAndReclaimsAfterRelease) {
	std::shared_ptr<kalshi::detail::RetiredJoiner> joiner =
		std::make_shared<kalshi::detail::RetiredJoiner>(2U);
	std::promise<void> release;
	std::shared_future<void> release_future = release.get_future().share();
	const std::shared_ptr<std::atomic<int>> completed = std::make_shared<std::atomic<int>>(0);

	kalshi::detail::WorkerThread blocked([release_future, completed] {
		release_future.wait();
		completed->fetch_add(1, std::memory_order_release);
	});
	ASSERT_TRUE(joiner->enqueue(blocked));
	const std::chrono::steady_clock::time_point join_deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds{5};
	while (!joiner->is_joining() && std::chrono::steady_clock::now() < join_deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}
	ASSERT_TRUE(joiner->is_joining());

	kalshi::detail::WorkerThread queued(
		[completed] { completed->fetch_add(1, std::memory_order_release); });
	ASSERT_TRUE(joiner->enqueue(queued));
	EXPECT_EQ(joiner->pending(), 2U);

	std::promise<void> overflow_release;
	std::shared_future<void> overflow_future = overflow_release.get_future().share();
	kalshi::detail::WorkerThread overflow([overflow_future, completed] {
		overflow_future.wait();
		completed->fetch_add(1, std::memory_order_release);
	});
	EXPECT_FALSE(joiner->enqueue(overflow));
	ASSERT_TRUE(overflow.joinable());
	EXPECT_EQ(joiner->pending(), 2U);

	release.set_value();
	joiner->wait_idle();
	EXPECT_EQ(completed->load(std::memory_order_acquire), 2);
	EXPECT_EQ(joiner->pending(), 0U);

	overflow_release.set_value();
	ASSERT_TRUE(joiner->enqueue(overflow));
	EXPECT_FALSE(overflow.joinable());
	joiner->wait_idle();
	EXPECT_EQ(completed->load(std::memory_order_acquire), 3);
	joiner->shutdown_and_join();
}
