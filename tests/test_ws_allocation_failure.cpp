// Sustained allocation failure must not escape libwebsockets' C callback.
#include "kalshi/websocket.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <variant>

#include "orphans.hpp"
#include "support/allocation_counter.hpp"
#include "support/loopback_server.hpp"
#include "support/ws_frames.hpp"
#include "support/ws_test_server.hpp"
#include "test_signer_fixture.hpp"

namespace {

using namespace std::chrono_literals;

TEST(WsAllocationFailure, DisconnectWithPendingUpdateStopsWithoutAllocatingAgain) {
	kalshi::test::WsTestServer server;
	ASSERT_TRUE(server.running());
	std::promise<void> acknowledged;
	std::promise<void> armed;
	std::promise<std::uint64_t> disconnected;
	std::future<void> ack = acknowledged.get_future();
	std::future<void> ready = armed.get_future();
	std::future<std::uint64_t> stopped = disconnected.get_future();
	kalshi::WsConfig config;
	config.url = server.url();
	config.connect_timeout = 5s;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	ws.on_message([&](const kalshi::WsMessage& message) {
		if (std::holds_alternative<kalshi::ws::Subscribed>(message)) {
			acknowledged.set_value();
		} else if (std::holds_alternative<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>(
					   message)) {
			armed.set_value();
			kalshi::test::set_allocation_failure(true);
		}
	});
	ws.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected) {
			kalshi::test::set_allocation_failure(false);
			disconnected.set_value(kalshi::test::allocation_failures());
		}
	});
	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	const kalshi::Result<kalshi::ws::Subscription> subscription =
		ws.subscribe(kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXA"}});
	ASSERT_TRUE(subscription.has_value());
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	server.send(kalshi::test::subscribed(kalshi::test::id_of(*command), "orderbook_delta", 1));
	ASSERT_EQ(ack.wait_for(5s), std::future_status::ready);
	// No acknowledgement: disconnect must merge this pending update, allocating
	// a larger market list. Recovery must clear it without repeating that merge.
	ASSERT_TRUE(ws.add_markets(*subscription, {"KXB"}).has_value());
	ASSERT_TRUE(server.next_command().has_value());
	server.send(kalshi::test::delta_frame(1, 1));
	ASSERT_EQ(ready.wait_for(5s), std::future_status::ready);
	server.drop();
	ASSERT_EQ(stopped.wait_for(5s), std::future_status::ready);
	EXPECT_GT(stopped.get(), 0u);
	EXPECT_FALSE(ws.is_connected());
	EXPECT_TRUE(ws.subscriptions().empty());
	// The stopped worker can be reaped and the same client used again.
	ws.on_state_change(nullptr);
	ASSERT_TRUE(ws.connect().has_value());
	EXPECT_TRUE(ws.is_connected());
	ws.disconnect();
}

struct WorkerStartFailGate {
	inline static std::atomic<bool> armed{false};

	static void trigger() {
		if (armed.exchange(false, std::memory_order_acq_rel)) {
			kalshi::test::set_allocation_failure(true);
		}
	}
};

struct WorkerStartHookGuard {
	explicit WorkerStartHookGuard(void (*hook)()) {
		kalshi::detail::set_before_worker_start_hook(hook);
	}
	~WorkerStartHookGuard() {
		WorkerStartFailGate::armed.store(false, std::memory_order_release);
		kalshi::test::set_allocation_failure(false);
		kalshi::detail::set_before_worker_start_hook(nullptr);
	}
};

TEST(WsAllocationFailure, WorkerStartAllocationFailureReturnsErrorAndDeliversDisconnected) {
	// Where every std::string allocates, even the last-resort Error does, so
	// connect() can throw std::bad_alloc once memory runs out.
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
	GTEST_SKIP() << "MSVC debug iterators allocate for every string, so no Error can be built";
#elif defined(_GLIBCXX_USE_CXX11_ABI) && _GLIBCXX_USE_CXX11_ABI == 0
	GTEST_SKIP() << "copy-on-write strings allocate for any text, so no Error can be built";
#endif
	// Subcase 1: regular caller replacing a Reconnecting session gets a typed error
	// and observes Disconnected once.
	{
		kalshi::test::WsTestServer server;
		ASSERT_TRUE(server.running());
		std::promise<void> reconnecting;
		std::future<void> reconnecting_future = reconnecting.get_future();
		std::atomic<bool> saw_reconnecting{false};
		std::atomic<int> disconnected_count{0};
		const WorkerStartHookGuard hook_guard(&WorkerStartFailGate::trigger);

		kalshi::WsConfig config;
		config.url = server.url();
		config.connect_timeout = 5s;
		config.reconnect_delay = 5s;
		config.max_reconnect_delay = 5s;
		kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
		ws.on_state_change([&](kalshi::WsState state) {
			if (state == kalshi::WsState::Reconnecting && !saw_reconnecting.exchange(true)) {
				reconnecting.set_value();
			} else if (state == kalshi::WsState::Disconnected) {
				disconnected_count.fetch_add(1, std::memory_order_release);
			}
		});
		ASSERT_TRUE(ws.connect().has_value());
		ASSERT_TRUE(server.wait_for_connections(1));
		server.drop();
		ASSERT_EQ(reconnecting_future.wait_for(5s), std::future_status::ready);

		const std::uint64_t failures_before = kalshi::test::allocation_failures();
		WorkerStartFailGate::armed.store(true, std::memory_order_release);
		const kalshi::Result<void> replacement = ws.connect();
		kalshi::test::set_allocation_failure(false);

		ASSERT_FALSE(replacement.has_value());
		EXPECT_EQ(replacement.error().code, kalshi::ErrorCode::NetworkError);
		EXPECT_GT(kalshi::test::allocation_failures(), failures_before);
		EXPECT_EQ(disconnected_count.load(std::memory_order_acquire), 1);
		EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);

		const kalshi::Result<void> recovered = ws.connect();
		ASSERT_TRUE(recovered.has_value()) << recovered.error().message;
		EXPECT_TRUE(ws.is_connected());
		ws.disconnect();
	}

	// Subcase 2: network callback starting a backup client receives a typed error
	// instead of letting the exception vanish in the callback wrapper.
	{
		kalshi::test::WsTestServer sa;
		kalshi::test::WsTestServer sb;
		ASSERT_TRUE(sa.running());
		ASSERT_TRUE(sb.running());
		std::promise<kalshi::Result<void>> cb_result;
		std::future<kalshi::Result<void>> cb_result_future = cb_result.get_future();
		std::atomic<bool> a_once{false};
		const WorkerStartHookGuard hook_guard(&WorkerStartFailGate::trigger);

		kalshi::WsConfig b_cfg;
		b_cfg.url = sb.url();
		b_cfg.connect_timeout = 5s;
		kalshi::WebSocketClient b(kalshi::test::make_signer(), b_cfg);

		kalshi::WsConfig a_cfg;
		a_cfg.url = sa.url();
		a_cfg.connect_timeout = 5s;
		kalshi::WebSocketClient a(kalshi::test::make_signer(), a_cfg);
		a.on_error([&](const kalshi::WsError&) {
			if (!a_once.exchange(true)) {
				kalshi::Result<void> res = b.connect();
				kalshi::test::set_allocation_failure(false);
				cb_result.set_value(std::move(res));
			}
		});
		ASSERT_TRUE(a.connect().has_value());
		ASSERT_TRUE(sa.wait_for_connections(1));

		WorkerStartFailGate::armed.store(true, std::memory_order_release);
		sa.send(R"({"type":"error","id":1,"msg":{"code":1,"msg":"oom-launch"}})");

		ASSERT_EQ(cb_result_future.wait_for(5s), std::future_status::ready);
		const kalshi::Result<void> res = cb_result_future.get();
		ASSERT_FALSE(res.has_value());
		EXPECT_EQ(res.error().code, kalshi::ErrorCode::NetworkError);
		EXPECT_EQ(b.state(), kalshi::WsState::Disconnected);

		ASSERT_TRUE(b.connect().has_value());
		EXPECT_TRUE(b.is_connected());
		a.disconnect();
		b.disconnect();
	}
}

struct BeforeConnectStopFailGate {
	inline static std::atomic<bool> armed{false};

	static void trigger() {
		if (armed.exchange(false, std::memory_order_acq_rel)) {
			kalshi::test::set_allocation_failure(true);
		}
	}
};

struct BeforeConnectStopHookGuard {
	explicit BeforeConnectStopHookGuard(void (*hook)()) {
		kalshi::detail::set_before_connect_stop_hook(hook);
	}
	~BeforeConnectStopHookGuard() {
		BeforeConnectStopFailGate::armed.store(false, std::memory_order_release);
		kalshi::test::set_allocation_failure(false);
		kalshi::detail::set_before_connect_stop_hook(nullptr);
	}
};

TEST(WsAllocationFailure, PreLaunchAllocationFailureReturnsErrorAndDeliversDisconnected) {
	// Where every std::string allocates, even the last-resort Error does, so
	// connect() can throw std::bad_alloc once memory runs out.
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
	GTEST_SKIP() << "MSVC debug iterators allocate for every string, so no Error can be built";
#elif defined(_GLIBCXX_USE_CXX11_ABI) && _GLIBCXX_USE_CXX11_ABI == 0
	GTEST_SKIP() << "copy-on-write strings allocate for any text, so no Error can be built";
#endif
	kalshi::test::WsTestServer server;
	ASSERT_TRUE(server.running());
	std::promise<void> acknowledged;
	std::future<void> ack = acknowledged.get_future();
	std::promise<void> reconnecting;
	std::future<void> reconnecting_future = reconnecting.get_future();
	std::atomic<bool> saw_reconnecting{false};
	std::atomic<int> disconnected_count{0};

	kalshi::WsConfig config;
	config.url = server.url();
	config.connect_timeout = 5s;
	config.reconnect_delay = 5s;
	config.max_reconnect_delay = 5s;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	ws.on_message([&](const kalshi::WsMessage& message) {
		if (std::holds_alternative<kalshi::ws::Subscribed>(message)) {
			acknowledged.set_value();
		}
	});
	ws.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Reconnecting && !saw_reconnecting.exchange(true)) {
			reconnecting.set_value();
		} else if (state == kalshi::WsState::Disconnected) {
			disconnected_count.fetch_add(1, std::memory_order_release);
		}
	});
	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	// Queue an unacknowledged market update so stop(PreserveSubscriptions) must
	// allocate while merging held updates during the replacement connect().
	const kalshi::Result<kalshi::ws::Subscription> subscription =
		ws.subscribe(kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXA"}});
	ASSERT_TRUE(subscription.has_value());
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	server.send(kalshi::test::subscribed(kalshi::test::id_of(*command), "orderbook_delta", 1));
	ASSERT_EQ(ack.wait_for(5s), std::future_status::ready);
	ASSERT_TRUE(ws.add_markets(*subscription, {"KXB"}).has_value());
	ASSERT_TRUE(server.next_command().has_value());
	server.drop();
	ASSERT_EQ(reconnecting_future.wait_for(5s), std::future_status::ready);

	struct AllocationFailureGuard {
		~AllocationFailureGuard() { kalshi::test::set_allocation_failure(false); }
	};
	const std::uint64_t failures_before = kalshi::test::allocation_failures();
	const AllocationFailureGuard failure_guard;
	kalshi::test::set_allocation_failure(true);
	const kalshi::Result<void> replacement = ws.connect();
	kalshi::test::set_allocation_failure(false);

	ASSERT_FALSE(replacement.has_value());
	EXPECT_EQ(replacement.error().code, kalshi::ErrorCode::NetworkError);
	EXPECT_GT(kalshi::test::allocation_failures(), failures_before);
	EXPECT_EQ(disconnected_count.load(std::memory_order_acquire), 1);
	EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);
	EXPECT_TRUE(ws.subscriptions().empty());

	const kalshi::Result<void> recovered = ws.connect();
	ASSERT_TRUE(recovered.has_value()) << recovered.error().message;
	EXPECT_TRUE(ws.is_connected());
	ws.disconnect();
}

TEST(WsAllocationFailure, HandshakeTimeoutAllocationFailureStopsWorkerCleanly) {
	// Where every std::string allocates, even the last-resort Error does, so
	// connect() can throw std::bad_alloc once memory runs out.
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
	GTEST_SKIP() << "MSVC debug iterators allocate for every string, so no Error can be built";
#elif defined(_GLIBCXX_USE_CXX11_ABI) && _GLIBCXX_USE_CXX11_ABI == 0
	GTEST_SKIP() << "copy-on-write strings allocate for any text, so no Error can be built";
#endif
	const kalshi::test::LoopbackServer silent("");
	kalshi::test::WsTestServer helper_server;
	ASSERT_TRUE(helper_server.running());
	const BeforeConnectStopHookGuard hook_guard(&BeforeConnectStopFailGate::trigger);
	std::promise<kalshi::Result<void>> cb_result;
	std::future<kalshi::Result<void>> cb_future = cb_result.get_future();
	std::atomic<bool> a_once{false};

	kalshi::WsConfig config;
	config.url = "ws://127.0.0.1:" + std::to_string(silent.port()) + "/ws";
	config.connect_timeout = 150ms;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);

	kalshi::WsConfig helper_config;
	helper_config.url = helper_server.url();
	helper_config.connect_timeout = 5s;
	kalshi::WebSocketClient helper(kalshi::test::make_signer(), helper_config);
	helper.on_error([&](const kalshi::WsError&) {
		if (!a_once.exchange(true)) {
			cb_result.set_value(ws.connect());
		}
	});

	const std::uint64_t failures_before = kalshi::test::allocation_failures();
	BeforeConnectStopFailGate::armed.store(true, std::memory_order_release);
	const kalshi::Result<void> timed_out = ws.connect();
	kalshi::test::set_allocation_failure(false);

	ASSERT_FALSE(timed_out.has_value());
	EXPECT_EQ(timed_out.error().code, kalshi::ErrorCode::NetworkError);
	EXPECT_GT(kalshi::test::allocation_failures(), failures_before);
	EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);

	// Confirm the timed-out worker was stopped and joined rather than left active.
	ASSERT_TRUE(helper.connect().has_value());
	ASSERT_TRUE(helper_server.wait_for_connections(1));
	helper_server.send(R"({"type":"error","id":1,"msg":{"code":1,"msg":"check-stopped"}})");
	ASSERT_EQ(cb_future.wait_for(5s), std::future_status::ready);
	const kalshi::Result<void> res = cb_future.get();
	ASSERT_FALSE(res.has_value());
	EXPECT_EQ(res.error().message.find("still active"), std::string::npos) << res.error().message;

	helper.disconnect();
	ws.disconnect();
}

} // namespace
