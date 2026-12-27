// WebSocketClient against a local server: the handshake, subscriptions,
// reconnects, and callbacks that tear the client down.

#include "kalshi/websocket.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "orphans.hpp"
#include "support/loopback_server.hpp"
#include "support/ws_frames.hpp"
#include "support/ws_recorder.hpp"
#include "support/ws_test_server.hpp"
#include "test_signer_fixture.hpp"

#ifndef _WIN32
#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace {

using namespace std::chrono_literals;
using kalshi::test::delta_frame;
using kalshi::test::id_of;
using kalshi::test::Recorder;
using kalshi::test::subscribed;
using kalshi::test::WsTestServer;

kalshi::WsConfig local(const WsTestServer& server) {
	kalshi::WsConfig config;
	config.url = server.url();
	config.connect_timeout = 5s;
	config.reconnect_delay = 20ms;
	config.max_reconnect_delay = 100ms;
	return config;
}

bool has(const std::string& text, std::string_view part) {
	return text.find(part) != std::string::npos;
}

/// Subscribes and acknowledges with `sid`, returning the handle.
kalshi::ws::Subscription subscribe_acked(kalshi::WebSocketClient& ws, WsTestServer& server,
										 Recorder& recorder, kalshi::ws::Channel channel,
										 kalshi::ws::SubscribeParams params, std::int64_t sid) {
	const kalshi::Result<kalshi::ws::Subscription> subscription =
		ws.subscribe(channel, std::move(params));
	EXPECT_TRUE(subscription.has_value());
	const std::optional<std::string> command = server.next_command();
	EXPECT_TRUE(command.has_value());
	server.send(subscribed(id_of(command.value_or("")), kalshi::ws::to_string(channel), sid));
	EXPECT_TRUE(recorder.next<kalshi::ws::Subscribed>().has_value());
	return subscription.value_or(kalshi::ws::Subscription{});
}

/// Checks that the client sent no command since the server last read one.
/// Commands go out in order, so the next one must be this list request.
void expect_no_command(kalshi::WebSocketClient& ws, WsTestServer& server) {
	const kalshi::Result<std::int64_t> id = ws.list_subscriptions();
	ASSERT_TRUE(id.has_value());
	EXPECT_EQ(server.next_command().value_or(""),
			  R"({"id":)" + std::to_string(*id) + R"(,"cmd":"list_subscriptions"})");
}

class WsClient : public ::testing::Test {
protected:
	void SetUp() override {
		if (!server.running()) {
			GTEST_SKIP() << "could not start a local WebSocket server";
		}
	}

	WsTestServer server;
};

} // namespace

TEST_F(WsClient, HandshakeCarriesSignedHeadersAndNoOrigin) {
	kalshi::WsConfig config = local(server);
	config.url += "?shard=3";
	kalshi::WebSocketClient ws(kalshi::test::make_signer("key-123"), config);
	ASSERT_TRUE(ws.connect().has_value());
	EXPECT_EQ(ws.state(), kalshi::WsState::Connected);
	// The client can see the 101 before the server thread records the handshake.
	ASSERT_TRUE(server.wait_for_connections(1));

	std::map<std::string, std::string> headers = server.headers();
	EXPECT_EQ(headers["path"], "/trade-api/ws/v2");
	if (!WsTestServer::kCapturesCustomHeaders) {
		GTEST_SKIP() << "libwebsockets was built without custom header support";
	}
	EXPECT_EQ(headers["kalshi-access-key:"], "key-123");
	EXPECT_FALSE(headers["kalshi-access-signature:"].empty());
	EXPECT_EQ(headers["kalshi-access-timestamp:"].size(), 13U); // milliseconds
	EXPECT_TRUE(headers["origin:"].empty());

	// Kalshi verifies the signature over the timestamp, GET, and the path it
	// received, without the query. A signature over anything else is refused.
	const std::string& key = kalshi::test::private_key_pem();
	const std::string& timestamp = headers["kalshi-access-timestamp:"];
	const std::string& signature = headers["kalshi-access-signature:"];
	EXPECT_TRUE(
		kalshi::test::signature_verifies(key, timestamp + "GET" + headers["path"], signature));
	EXPECT_FALSE(kalshi::test::signature_verifies(
		key, timestamp + "GET" + headers["path"] + "?shard=3", signature));
	EXPECT_FALSE(
		kalshi::test::signature_verifies(key, timestamp + "POST" + headers["path"], signature));
	EXPECT_FALSE(kalshi::test::signature_verifies(key, timestamp + "GET/", signature));
}

TEST_F(WsClient, HandshakeHostCarriesANonDefaultPort) {
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));

	EXPECT_EQ(server.headers()["host:"], "127.0.0.1:" + std::to_string(server.port()));
}

TEST(WsClientIpv6, HandshakeHostBracketsTheAddress) {
	WsTestServer server{std::nullopt, "::1"};
	if (!server.running()) {
		GTEST_SKIP() << "could not start a local WebSocket server on [::1]";
	}
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	const kalshi::Result<void> connected = ws.connect();
	ASSERT_TRUE(connected.has_value()) << connected.error().message;
	ASSERT_TRUE(server.wait_for_connections(1));

	EXPECT_EQ(server.headers()["host:"], "[::1]:" + std::to_string(server.port()));
}

TEST_F(WsClient, RefusedHandshakeFailsFastWithTheReason) {
	server.reject(true);
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	const kalshi::Result<void> result = ws.connect();
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, kalshi::ErrorCode::NetworkError);
	// Not "Timed out": the refusal ended the attempt.
	EXPECT_TRUE(has(result.error().message, "connection failed")) << result.error().message;
	EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);

	server.reject(false);
	EXPECT_TRUE(ws.connect().has_value()); // a failed connect leaves the client reusable
}

TEST_F(WsClient, ConnectTimesOutWhenTheHandshakeNeverFinishes) {
	// Accepts the connection and reads the upgrade request, but never answers.
	const kalshi::test::LoopbackServer silent("");
	kalshi::WsConfig config;
	config.url = "ws://127.0.0.1:" + std::to_string(silent.port()) + "/ws";
	config.connect_timeout = 300ms;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	const kalshi::Result<void> result = ws.connect();
	ASSERT_FALSE(result.has_value());
	EXPECT_TRUE(has(result.error().message, "Timed out")) << result.error().message;
}

#ifndef _WIN32
TEST_F(WsClient, NetworkThreadBlocksSigpipe) {
	// The network thread inherits this thread's mask, so start with SIGPIPE unblocked
	// and restore the previous mask on exit.
	sigset_t pipe{};
	sigset_t previous{};
	sigemptyset(&pipe);
	sigaddset(&pipe, SIGPIPE);
	ASSERT_EQ(pthread_sigmask(SIG_UNBLOCK, &pipe, &previous), 0);
	struct SigmaskGuard {
		sigset_t saved;
		~SigmaskGuard() { pthread_sigmask(SIG_SETMASK, &saved, nullptr); }
	} const restore_mask{previous};

	std::promise<bool> blocked;
	std::future<bool> result = blocked.get_future();
	std::once_flag once;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	ws.on_message([&](const kalshi::WsMessage& /*message*/) {
		std::call_once(once, [&] {
			sigset_t current{};
			pthread_sigmask(SIG_BLOCK, nullptr, &current);
			blocked.set_value(sigismember(&current, SIGPIPE) == 1);
		});
	});
	ASSERT_TRUE(ws.connect().has_value());
	const kalshi::Result<std::int64_t> id = ws.list_subscriptions();
	ASSERT_TRUE(id.has_value());
	ASSERT_TRUE(server.next_command().has_value());
	server.send(R"({"id":)" + std::to_string(*id) + R"(,"type":"ok","msg":[]})");
	ASSERT_EQ(result.wait_for(5s), std::future_status::ready);
	EXPECT_TRUE(result.get());
}
#endif

#if defined(SO_NOSIGPIPE)
// Where a write's SIGPIPE goes to the whole process, blocking it on one thread isn't
// enough, so the socket itself must opt out.
TEST_F(WsClient, SocketsSetNoSigpipe) {
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	ASSERT_TRUE(ws.connect().has_value());
	// The client's socket is the only one whose peer is the server's port. Descriptors
	// are handed out lowest first, so it is far below 1024.
	int client = -1;
	for (int fd = 0; fd < 1024 && client < 0; ++fd) {
		sockaddr_in peer{};
		socklen_t length = sizeof(peer);
		if (::getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &length) == 0 &&
			peer.sin_family == AF_INET && ntohs(peer.sin_port) == server.port()) {
			client = fd;
		}
	}
	ASSERT_GE(client, 0);
	int enabled = 0;
	socklen_t size = sizeof(enabled);
	ASSERT_EQ(::getsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &enabled, &size), 0);
	EXPECT_NE(enabled, 0);
}
#endif

TEST_F(WsClient, OpenSslStillWorksAfterASessionEnds) {
	{
		kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
		ASSERT_TRUE(ws.connect().has_value());
		ws.disconnect();
	}
	// libwebsockets 4.4+ shuts OpenSSL down when its last TLS context goes away.
	const kalshi::Result<kalshi::Signer> signer =
		kalshi::Signer::from_pem("key", kalshi::test::ed25519_private_key_pem());
	ASSERT_TRUE(signer.has_value()) << signer.error().message;
	EXPECT_TRUE(signer->sign("GET", "/trade-api/v2/portfolio/balance").has_value());
}

TEST_F(WsClient, DataCarriesTheSubscriptionThatProducedIt) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());

	const kalshi::Result<kalshi::ws::Subscription> ticker =
		ws.subscribe(kalshi::ws::Channel::Ticker, {.market_tickers = {"KXA"}});
	ASSERT_TRUE(ticker.has_value());
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	EXPECT_TRUE(has(
		*command, R"("cmd":"subscribe","params":{"channels":["ticker"],"market_tickers":["KXA"]})"))
		<< *command;

	server.send(subscribed(id_of(*command), "ticker", 42));
	const std::optional<kalshi::ws::Subscribed> ack = recorder.next<kalshi::ws::Subscribed>();
	ASSERT_TRUE(ack.has_value());
	EXPECT_EQ(ack->subscription, *ticker);
	EXPECT_EQ(ack->sid, 42);

	server.send(
		R"({"type":"ticker","sid":42,"msg":{"market_ticker":"KXA","price_dollars":"0.5000"}})");
	const std::optional<kalshi::ws::Update<kalshi::ws::Ticker>> update =
		recorder.next<kalshi::ws::Update<kalshi::ws::Ticker>>();
	ASSERT_TRUE(update.has_value());
	EXPECT_EQ(update->subscription, ticker->id);
	EXPECT_EQ(update->msg.price_dollars, "0.5000");
}

TEST_F(WsClient, SubscriptionsMadeBeforeConnectAreSentOnceConnected) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	const kalshi::Result<kalshi::ws::Subscription> ticker =
		ws.subscribe(kalshi::ws::Channel::Ticker, {.market_tickers = {"KXA"}});
	ASSERT_TRUE(ticker.has_value());
	ASSERT_TRUE(ws.connect().has_value());

	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	EXPECT_TRUE(has(*command, R"("channels":["ticker"],"market_tickers":["KXA"])")) << *command;
	server.send(subscribed(id_of(*command), "ticker", 11));
	const std::optional<kalshi::ws::Subscribed> ack = recorder.next<kalshi::ws::Subscribed>();
	ASSERT_TRUE(ack.has_value());
	EXPECT_EQ(ack->subscription, *ticker);

	ws.disconnect(); // forgets them
	EXPECT_TRUE(ws.subscriptions().empty());
}

TEST_F(WsClient, UnsubscribeBeforeTheAckWaitsForTheServersSid) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());

	const kalshi::Result<kalshi::ws::Subscription> trades =
		ws.subscribe(kalshi::ws::Channel::Trade);
	ASSERT_TRUE(trades.has_value());
	const std::optional<std::string> subscribe = server.next_command();
	ASSERT_TRUE(subscribe.has_value());
	ASSERT_TRUE(ws.unsubscribe(*trades).has_value());
	expect_no_command(ws, server); // nothing to name yet

	server.send(subscribed(id_of(*subscribe), "trade", 7));
	const std::optional<std::string> unsubscribe = server.next_command();
	ASSERT_TRUE(unsubscribe.has_value());
	EXPECT_TRUE(has(*unsubscribe, R"("cmd":"unsubscribe","params":{"sids":[7]})")) << *unsubscribe;

	server.send(R"({"id":)" + std::to_string(id_of(*unsubscribe)) +
				R"(,"sid":7,"seq":1,"type":"unsubscribed"})");
	const std::optional<kalshi::ws::Unsubscribed> done = recorder.next<kalshi::ws::Unsubscribed>();
	ASSERT_TRUE(done.has_value());
	EXPECT_EQ(done->subscription, *trades);
	EXPECT_TRUE(ws.subscriptions().empty());
}

// An update the old connection never answered follows the resubscribe on its
// own, so the server rejecting it does not end the subscription.
TEST_F(WsClient, ReconnectsAndResubscribesWithTheCurrentMarkets) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());
	const kalshi::ws::Subscription book = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXA"}}, 1);

	ASSERT_TRUE(ws.add_markets(book, {"KXB"}).has_value());
	const std::optional<std::string> update = server.next_command();
	ASSERT_TRUE(update.has_value());
	EXPECT_TRUE(
		has(*update, R"("params":{"sid":1,"market_tickers":["KXB"],"action":"add_markets"})"))
		<< *update;

	recorder.forget_states();
	server.drop();
	ASSERT_TRUE(recorder.reached(kalshi::WsState::Reconnecting));
	ASSERT_TRUE(recorder.reached(kalshi::WsState::Connected));
	const std::optional<std::string> resubscribe = server.next_command();
	ASSERT_TRUE(resubscribe.has_value());
	EXPECT_TRUE(has(*resubscribe, R"("channels":["orderbook_delta"],"market_tickers":["KXA"]})"))
		<< *resubscribe;

	server.send(subscribed(id_of(*resubscribe), "orderbook_delta", 2));
	const std::optional<kalshi::ws::Subscribed> ack = recorder.next<kalshi::ws::Subscribed>();
	ASSERT_TRUE(ack.has_value());
	EXPECT_EQ(ack->subscription, book);
	EXPECT_EQ(ack->sid, 2);
	const std::optional<std::string> resent = server.next_command();
	ASSERT_TRUE(resent.has_value());
	EXPECT_TRUE(
		has(*resent, R"("params":{"sid":2,"market_tickers":["KXB"],"action":"add_markets"})"))
		<< *resent;
	server.send(R"({"id":)" + std::to_string(id_of(*resent)) +
				R"(,"sid":2,"type":"error","msg":{"code":11,"msg":"Invalid parameter"}})");
	const std::optional<kalshi::WsError> rejected = recorder.next_error();
	ASSERT_TRUE(rejected.has_value());
	EXPECT_EQ(rejected->subscription, book);
	EXPECT_EQ(ws.subscriptions(), (std::vector<kalshi::ws::Subscription>{book}));

	server.send(delta_frame(2, 1));
	const std::optional<kalshi::ws::Update<kalshi::ws::OrderbookDelta>> data =
		recorder.next<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>();
	ASSERT_TRUE(data.has_value());
	EXPECT_EQ(data->subscription, book.id);
	EXPECT_EQ(server.connections(), 2);
}

TEST_F(WsClient, SequenceGapsAreReportedAndResynced) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());
	const kalshi::ws::Subscription book = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXA"}}, 3);

	server.send(delta_frame(3, 1));
	server.send(delta_frame(3, 2));
	server.send(delta_frame(3, 5));
	const std::optional<kalshi::WsError> gap = recorder.next_error();
	ASSERT_TRUE(gap.has_value());
	EXPECT_EQ(gap->code, 0);
	EXPECT_EQ(gap->seq, 5);
	EXPECT_EQ(gap->subscription, book);
	EXPECT_TRUE(has(gap->message, "expected seq 3, got 5")) << gap->message;

	const std::optional<std::string> resync = server.next_command();
	ASSERT_TRUE(resync.has_value());
	EXPECT_TRUE(has(*resync, R"("sid":3,"market_tickers":["KXA"],"action":"get_snapshot")"))
		<< *resync;
}

TEST_F(WsClient, ServerErrorsNameTheirCommandAndSubscription) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());

	const kalshi::Result<kalshi::ws::Subscription> fills = ws.subscribe(kalshi::ws::Channel::Fill);
	ASSERT_TRUE(fills.has_value());
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	server.send(R"({"id":)" + std::to_string(id_of(*command)) +
				R"(,"type":"error","msg":{"code":9,"msg":"Authentication required"}})");

	const std::optional<kalshi::WsError> error = recorder.next_error();
	ASSERT_TRUE(error.has_value());
	EXPECT_EQ(error->code, 9);
	EXPECT_EQ(error->message, "Authentication required");
	EXPECT_EQ(error->id, id_of(*command));
	EXPECT_EQ(error->subscription, *fills);
	EXPECT_TRUE(ws.subscriptions().empty());
}

TEST_F(WsClient, AcksMissingRequiredMembersAreReportedAndNeverActedOn) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());

	const kalshi::Result<kalshi::ws::Subscription> trades =
		ws.subscribe(kalshi::ws::Channel::Trade);
	ASSERT_TRUE(trades.has_value());
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());

	// An ack nobody asked for is answered with an unsubscribe naming its sid, and
	// an ack for the pending subscribe confirms it. Neither may happen without a sid.
	server.send(R"({"id":999,"type":"subscribed"})");
	server.send(R"({"id":)" + std::to_string(id_of(*command)) +
				R"(,"type":"subscribed","msg":{"channel":"trade"}})");
	for (int frame = 0; frame < 2; ++frame) {
		const std::optional<kalshi::WsError> error = recorder.next_error();
		ASSERT_TRUE(error.has_value());
		EXPECT_EQ(error->message, "Could not parse a subscribed frame");
	}
	ASSERT_TRUE(recorder.fence(server));
	EXPECT_FALSE(recorder.next<kalshi::ws::Subscribed>(0ms).has_value());
	expect_no_command(ws, server);

	// The subscription is still waiting, so a well-formed ack completes it.
	server.send(subscribed(id_of(*command), "trade", 7));
	const std::optional<kalshi::ws::Subscribed> confirmed = recorder.next<kalshi::ws::Subscribed>();
	ASSERT_TRUE(confirmed.has_value());
	EXPECT_EQ(confirmed->subscription, *trades);
	EXPECT_EQ(confirmed->sid, 7);
}

TEST_F(WsClient, ListSubscriptionsRepliesWithTheCommandId) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());

	const kalshi::Result<std::int64_t> id = ws.list_subscriptions();
	ASSERT_TRUE(id.has_value());
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	EXPECT_EQ(*command, R"({"id":)" + std::to_string(*id) + R"(,"cmd":"list_subscriptions"})");

	server.send(R"({"id":)" + std::to_string(*id) +
				R"(,"type":"ok","msg":[{"channel":"ticker","sid":2},{"channel":"fill","sid":3}]})");
	const std::optional<kalshi::ws::SubscriptionList> list =
		recorder.next<kalshi::ws::SubscriptionList>();
	ASSERT_TRUE(list.has_value());
	EXPECT_EQ(list->id, *id);
	ASSERT_EQ(list->subscriptions.size(), 2U);
	EXPECT_EQ(list->subscriptions[1].channel, "fill");
	EXPECT_EQ(list->subscriptions[1].sid, 3);
}

TEST_F(WsClient, GivesUpAfterMaxReconnectAttempts) {
	kalshi::WsConfig config = local(server);
	config.max_reconnect_attempts = 2;
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));

	recorder.forget_states();
	server.reject(true);
	server.drop();
	ASSERT_TRUE(recorder.reached(kalshi::WsState::Disconnected));
	std::optional<kalshi::WsError> error;
	while ((error = recorder.next_error(2s)) && !has(error->message, "Gave up")) {
	}
	ASSERT_TRUE(error.has_value());
	EXPECT_TRUE(has(error->message, "after 2 attempts")) << error->message;
	EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);
}

// connect() while Reconnecting ends that session. When the new attempt fails,
// observers that last heard Reconnecting hear Disconnected.
TEST_F(WsClient, AFailedConnectWhileReconnectingReportsDisconnected) {
	kalshi::WsConfig config = local(server);
	config.reconnect_delay = 200ms;
	config.max_reconnect_delay = 200ms;
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	server.reject(true);
	server.drop();
	ASSERT_TRUE(recorder.reached(kalshi::WsState::Reconnecting));

	recorder.forget_states();
	EXPECT_FALSE(ws.connect().has_value());
	EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);
	const std::vector<kalshi::WsState> states = recorder.states_snapshot();
	ASSERT_FALSE(states.empty());
	EXPECT_EQ(states.back(), kalshi::WsState::Disconnected);
	EXPECT_EQ(std::count(states.begin(), states.end(), kalshi::WsState::Disconnected), 1);
}

// disconnect() and a failed connect() report Disconnected on the caller's
// thread. connect() fails inside that callback as it does on the network thread.
TEST_F(WsClient, ConnectFailsInsideStateCallbacksOnTheCallersThread) {
	kalshi::WsConfig config = local(server);
	config.reconnect_delay = 200ms;
	config.max_reconnect_delay = 200ms;
	// Declared before the client, so a failed assertion stops it before these go.
	std::mutex mutex;
	std::condition_variable changed;
	std::vector<kalshi::WsState> states;
	std::vector<std::string> inner;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	ws.on_state_change([&](kalshi::WsState state) {
		std::string error;
		if (state == kalshi::WsState::Disconnected) {
			const kalshi::Result<void> again = ws.connect();
			error = again ? "connected" : again.error().message;
		}
		const std::lock_guard lock(mutex);
		states.push_back(state);
		if (!error.empty()) {
			inner.push_back(std::move(error));
		}
		changed.notify_all();
	});
	const auto seen = [&](kalshi::WsState state) {
		std::unique_lock lock(mutex);
		return changed.wait_for(lock, 5s, [&] {
			return std::find(states.begin(), states.end(), state) != states.end();
		});
	};

	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	ws.disconnect();
	ASSERT_TRUE(seen(kalshi::WsState::Disconnected));

	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(2));
	server.reject(true);
	server.drop();
	ASSERT_TRUE(seen(kalshi::WsState::Reconnecting));
	EXPECT_FALSE(ws.connect().has_value());

	const std::lock_guard lock(mutex);
	ASSERT_EQ(inner.size(), 2U);
	for (const std::string& error : inner) {
		EXPECT_TRUE(has(error, "inside a WebSocket callback")) << error;
	}
	EXPECT_EQ(std::count(states.begin(), states.end(), kalshi::WsState::Disconnected), 2);
	EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);
}

// disconnect() and destroying the client still work in those callbacks.
TEST_F(WsClient, CallerThreadStateCallbacksMayDisconnectOrDestroyTheClient) {
	std::atomic<int> disconnects{0};
	std::unique_ptr<kalshi::WebSocketClient> ws =
		std::make_unique<kalshi::WebSocketClient>(kalshi::test::make_signer(), local(server));
	ws->on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected) {
			++disconnects;
			ws->disconnect();
		}
	});
	ASSERT_TRUE(ws->connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	ws->disconnect();
	EXPECT_EQ(disconnects.load(), 1);

	ASSERT_TRUE(ws->connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(2));
	ws->on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected) {
			ws.reset();
		}
	});
	ws->disconnect();
	EXPECT_EQ(ws, nullptr);
}

// disconnect() owes a Disconnected for any session it stops, even one still
// connecting that observers have heard nothing of yet.
TEST_F(WsClient, DisconnectDuringTheFirstConnectReportsDisconnected) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	server.hold_handshakes(true);
	std::future<kalshi::Result<void>> connecting =
		std::async(std::launch::async, [&] { return ws.connect(); });
	ASSERT_TRUE(server.wait_for_held_handshake());

	ws.disconnect();
	server.hold_handshakes(false);
	EXPECT_FALSE(connecting.get().has_value());
	EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);
	const std::vector<kalshi::WsState> states = recorder.states_snapshot();
	EXPECT_EQ(std::count(states.begin(), states.end(), kalshi::WsState::Disconnected), 1);
	EXPECT_EQ(std::count(states.begin(), states.end(), kalshi::WsState::Connected), 0);
}

// A's Disconnected callback, on the caller's thread, disconnects B, whose network
// thread is in a callback disconnecting A. Neither waits on a lock the other holds.
TEST_F(WsClient, ClientsMayDisconnectEachOtherFromCallbacks) {
	WsTestServer other_server;
	ASSERT_TRUE(other_server.running());
	std::promise<void> go;
	const std::shared_future<void> go_signal = go.get_future().share();
	std::promise<void> entered;
	std::future<void> entered_signal = entered.get_future();
	std::atomic<bool> once{false};
	kalshi::WebSocketClient a(kalshi::test::make_signer(), local(server));
	kalshi::WebSocketClient b(kalshi::test::make_signer(), local(other_server));
	b.on_error([&](const kalshi::WsError&) {
		if (once.exchange(true)) {
			return;
		}
		entered.set_value();
		// Bounded, so a failed assertion below cannot leave this thread waiting.
		if (go_signal.wait_for(10s) == std::future_status::ready) {
			a.disconnect();
		}
	});
	a.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected) {
			go.set_value();
			b.disconnect();
		}
	});
	ASSERT_TRUE(a.connect().has_value());
	ASSERT_TRUE(b.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	ASSERT_TRUE(other_server.wait_for_connections(1));
	other_server.send(R"({"type":"error","id":99,"msg":{"code":1,"msg":"hold"}})");
	ASSERT_EQ(entered_signal.wait_for(5s), std::future_status::ready);

	std::future<void> done = std::async(std::launch::async, [&] { a.disconnect(); });
	if (done.wait_for(10s) != std::future_status::ready) {
		ADD_FAILURE() << "a.disconnect() and b.disconnect() deadlocked";
		std::_Exit(1); // the deadlocked threads would hang the test binary
	}
	EXPECT_EQ(a.state(), kalshi::WsState::Disconnected);
	EXPECT_EQ(b.state(), kalshi::WsState::Disconnected);
}

TEST_F(WsClient, ConnectionsThatDropAtOnceCountAsFailedAttempts) {
	kalshi::WsConfig config = local(server);
	config.max_reconnect_attempts = 2;
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));

	recorder.forget_states();
	server.drop_on_connect(true); // accepted, then closed: no backoff reset
	server.drop();
	ASSERT_TRUE(recorder.reached(kalshi::WsState::Disconnected));
	EXPECT_EQ(server.connections(), 3); // the first connection and two attempts
}

TEST_F(WsClient, DestroyingTheClientInsideItsCallbackIsSafe) {
	std::shared_ptr<std::promise<void>> destroyed = std::make_shared<std::promise<void>>();
	std::future<void> destroyed_future = destroyed->get_future();
	std::shared_ptr<std::unique_ptr<kalshi::WebSocketClient>> ws =
		std::make_shared<std::unique_ptr<kalshi::WebSocketClient>>(
			std::make_unique<kalshi::WebSocketClient>(kalshi::test::make_signer(), local(server)));
	ASSERT_TRUE((*ws)->connect().has_value());
	(*ws)->on_message([ws, destroyed](const kalshi::WsMessage&) {
		ws->reset();
		destroyed->set_value();
	});
	const kalshi::Result<kalshi::ws::Subscription> trades =
		(*ws)->subscribe(kalshi::ws::Channel::Trade);
	ASSERT_TRUE(trades.has_value());
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	server.send(subscribed(id_of(*command), "trade", 5));
	ASSERT_EQ(destroyed_future.wait_for(5s), std::future_status::ready);
}

TEST_F(WsClient, DisconnectInsideACallbackThenReconnect) {
	std::atomic<bool> disconnect_returned{false};
	std::promise<bool> disconnected;
	std::future<bool> disconnected_future = disconnected.get_future();
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	ASSERT_TRUE(ws.connect().has_value());
	ws.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected) {
			ws.disconnect(); // Repeating the old disconnect must preserve the new subscription.
			disconnected.set_value(disconnect_returned.load());
		}
	});
	ws.on_message([&](const kalshi::WsMessage&) {
		ws.disconnect();
		EXPECT_FALSE(ws.connect().has_value()); // not from the network thread
		EXPECT_TRUE(ws.subscribe(kalshi::ws::Channel::Trade).has_value());
		disconnect_returned = true;
	});
	const kalshi::Result<kalshi::ws::Subscription> trades =
		ws.subscribe(kalshi::ws::Channel::Trade);
	ASSERT_TRUE(trades.has_value());
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	server.send(subscribed(id_of(*command), "trade", 5));
	ASSERT_EQ(disconnected_future.wait_for(5s), std::future_status::ready);
	EXPECT_TRUE(disconnected_future.get());

	ws.on_message(nullptr);
	EXPECT_TRUE(ws.connect().has_value());
	EXPECT_TRUE(server.wait_for_connections(2));
	EXPECT_TRUE(server.next_command().has_value());
}

TEST_F(WsClient, ThrowingUserCallbacksAreContainedWithoutInterruptingTheSession) {
	std::promise<void> connected;
	std::promise<void> message;
	std::promise<void> error;
	std::future<void> connected_future = connected.get_future();
	std::future<void> message_future = message.get_future();
	std::future<void> error_future = error.get_future();
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	ws.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Connected) {
			connected.set_value();
		}
		throw std::runtime_error("state callback");
	});
	ws.on_message([&](const kalshi::WsMessage&) {
		message.set_value();
		throw std::runtime_error("message callback");
	});
	ws.on_error([&](const kalshi::WsError&) {
		error.set_value();
		throw std::runtime_error("error callback");
	});
	ASSERT_TRUE(ws.connect());
	ASSERT_EQ(connected_future.wait_for(5s), std::future_status::ready);
	ASSERT_TRUE(ws.subscribe(kalshi::ws::Channel::Trade));
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command);
	server.send(subscribed(id_of(*command), "trade", 7));
	ASSERT_EQ(message_future.wait_for(5s), std::future_status::ready);
	server.send(R"({"type":"error","msg":{"code":1,"msg":"test"}})");
	ASSERT_EQ(error_future.wait_for(5s), std::future_status::ready);
	EXPECT_TRUE(ws.is_connected());
	ws.disconnect();
	EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);
}

TEST_F(WsClient, DataFramesForUnknownOrUnsubscribedSidsAreDropped) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());

	const kalshi::ws::Subscription ticker = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::Ticker, {.market_ticker = "KXA"}, 5);
	ASSERT_TRUE(ws.unsubscribe(ticker).has_value());
	const std::optional<std::string> unsub = server.next_command();
	ASSERT_TRUE(unsub.has_value());
	server.send(R"({"id":)" + std::to_string(id_of(*unsub)) +
				R"(,"sid":5,"seq":1,"type":"unsubscribed"})");
	ASSERT_TRUE(recorder.next<kalshi::ws::Unsubscribed>().has_value());

	// Both the unsubscribed sid 5 and a never-subscribed sid 99 must be dropped.
	server.send(
		R"({"type":"ticker","sid":5,"msg":{"market_ticker":"KXA","price_dollars":"0.5000"}})");
	server.send(
		R"({"type":"ticker","sid":99,"msg":{"market_ticker":"KXB","price_dollars":"0.6000"}})");
	ASSERT_TRUE(recorder.fence(server));
	EXPECT_FALSE(recorder.next<kalshi::ws::Update<kalshi::ws::Ticker>>(0ms).has_value());
}

TEST_F(WsClient, MalformedOrderbookSnapshotResyncsAutomatically) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());

	const kalshi::ws::Subscription book = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXA"}}, 3);
	server.send(
		R"({"type":"orderbook_snapshot","sid":3,"seq":1,"msg":{"market_ticker":"KXA","market_id":"m","yes_dollars_fp":[["0.4500",null]]}})");

	const std::optional<kalshi::WsError> error = recorder.next_error();
	ASSERT_TRUE(error.has_value());
	EXPECT_EQ(error->subscription, book);
	EXPECT_EQ(error->sid, 3);
	EXPECT_EQ(error->seq, 1);

	const std::optional<std::string> resync = server.next_command();
	ASSERT_TRUE(resync.has_value());
	EXPECT_TRUE(has(*resync, R"("sid":3,"market_tickers":["KXA"],"action":"get_snapshot")"))
		<< *resync;
}

TEST_F(WsClient, MalformedFrameThatSkipsASeqReportsTheGapFirst) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());
	const kalshi::ws::Subscription book = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXA"}}, 3);

	server.send(delta_frame(3, 1));
	ASSERT_TRUE(recorder.next<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>().has_value());
	// Seq 2 never arrives, and seq 3 has a wrong-typed member.
	server.send(R"({"type":"orderbook_delta","sid":3,"seq":3,"msg":{"market_ticker":123}})");

	const std::optional<kalshi::WsError> gap = recorder.next_error();
	ASSERT_TRUE(gap.has_value());
	EXPECT_TRUE(has(gap->message, "expected seq 2, got 3")) << gap->message;
	EXPECT_EQ(gap->subscription, book);
	const std::optional<kalshi::WsError> malformed = recorder.next_error();
	ASSERT_TRUE(malformed.has_value());
	EXPECT_TRUE(has(malformed->message, "Could not parse a orderbook_delta frame"))
		<< malformed->message;
	EXPECT_EQ(malformed->seq, 3);

	const std::optional<std::string> resync = server.next_command();
	ASSERT_TRUE(resync.has_value());
	EXPECT_TRUE(has(*resync, R"("action":"get_snapshot")")) << *resync;
	expect_no_command(ws, server);
}

TEST_F(WsClient, ConfirmationOfAnotherChannelFailsTheSubscriptionAndEndsTheServers) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());
	const kalshi::Result<kalshi::ws::Subscription> ticker =
		ws.subscribe(kalshi::ws::Channel::Ticker, {.market_tickers = {"KXA"}});
	ASSERT_TRUE(ticker.has_value());
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	server.send(subscribed(id_of(*command), "trade", 5));

	const std::optional<kalshi::WsError> error = recorder.next_error();
	ASSERT_TRUE(error.has_value());
	EXPECT_EQ(error->subscription, *ticker);
	EXPECT_EQ(error->sid, 5);
	EXPECT_TRUE(has(error->message, "on channel trade, not ticker")) << error->message;
	const std::optional<std::string> unsubscribe = server.next_command();
	ASSERT_TRUE(unsubscribe.has_value());
	EXPECT_TRUE(has(*unsubscribe, R"("cmd":"unsubscribe","params":{"sids":[5]})")) << *unsubscribe;
	EXPECT_TRUE(ws.subscriptions().empty());

	// The trade the server streams on that sid is not delivered as the ticker's.
	server.send(
		R"({"type":"trade","sid":5,"seq":1,"msg":{"trade_id":"T1","market_ticker":"KXA"}})");
	ASSERT_TRUE(recorder.fence(server));
	EXPECT_FALSE(recorder.next<kalshi::ws::Update<kalshi::ws::Trade>>(0ms).has_value());
}

// A data frame whose msg is empty, or holds only unknown members, is reported
// and not delivered. On the order book it also asks for a snapshot.
TEST_F(WsClient, DataFramesWithoutKnownMembersAreReportedAndResyncTheOrderbook) {
	for (const std::string body : {"{}", R"({"zzz":1})"}) {
		SCOPED_TRACE(body);
		Recorder recorder;
		kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
		recorder.attach(ws);
		ASSERT_TRUE(ws.connect().has_value());

		const kalshi::ws::Subscription ticker = subscribe_acked(
			ws, server, recorder, kalshi::ws::Channel::Ticker, {.market_ticker = "KXA"}, 5);
		server.send(R"({"type":"ticker","sid":5,"msg":)" + body + "}");
		const std::optional<kalshi::WsError> ticker_error = recorder.next_error();
		ASSERT_TRUE(ticker_error.has_value());
		EXPECT_EQ(ticker_error->subscription, ticker);
		EXPECT_EQ(ticker_error->sid, 5);
		EXPECT_TRUE(has(ticker_error->message, "Could not parse a ticker frame"))
			<< ticker_error->message;
		ASSERT_TRUE(recorder.fence(server));
		EXPECT_FALSE(recorder.next<kalshi::ws::Update<kalshi::ws::Ticker>>(0ms).has_value());

		const kalshi::ws::Subscription book =
			subscribe_acked(ws, server, recorder, kalshi::ws::Channel::OrderbookDelta,
							{.market_tickers = {"KXA"}}, 3);
		server.send(delta_frame(3, 1));
		ASSERT_TRUE(recorder.next<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>().has_value());

		server.send(R"({"type":"orderbook_delta","sid":3,"seq":2,"msg":)" + body + "}");
		const std::optional<kalshi::WsError> delta_error = recorder.next_error();
		ASSERT_TRUE(delta_error.has_value());
		EXPECT_EQ(delta_error->subscription, book);
		EXPECT_EQ(delta_error->sid, 3);
		EXPECT_EQ(delta_error->seq, 2);
		EXPECT_TRUE(has(delta_error->message, "Could not parse a orderbook_delta frame"))
			<< delta_error->message;
		ASSERT_TRUE(recorder.fence(server));
		EXPECT_FALSE(
			recorder.next<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>(0ms).has_value());
		const std::optional<std::string> resync = server.next_command();
		ASSERT_TRUE(resync.has_value());
		EXPECT_TRUE(has(*resync, R"("action":"get_snapshot")")) << *resync;
		expect_no_command(ws, server);

		// A snapshot whose only member is a null one asks again.
		server.send(
			R"({"type":"orderbook_snapshot","sid":3,"seq":3,"msg":{"yes_dollars_fp":null}})");
		const std::optional<kalshi::WsError> snapshot_error = recorder.next_error();
		ASSERT_TRUE(snapshot_error.has_value());
		EXPECT_EQ(snapshot_error->subscription, book);
		EXPECT_EQ(snapshot_error->sid, 3);
		EXPECT_EQ(snapshot_error->seq, 3);
		EXPECT_TRUE(has(snapshot_error->message, "Could not parse a orderbook_snapshot frame"))
			<< snapshot_error->message;
		ASSERT_TRUE(recorder.fence(server));
		EXPECT_FALSE(
			recorder.next<kalshi::ws::Update<kalshi::ws::OrderbookSnapshot>>(0ms).has_value());
		const std::optional<std::string> snapshot_resync = server.next_command();
		ASSERT_TRUE(snapshot_resync.has_value());
		EXPECT_TRUE(has(*snapshot_resync, R"("action":"get_snapshot")")) << *snapshot_resync;
		expect_no_command(ws, server);
	}
}

TEST_F(WsClient, DisconnectedSessionExitsCleanlyWithoutStateFlicker) {
	{
		kalshi::WsConfig config = local(server);
		config.auto_reconnect = false;
		Recorder recorder;
		kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
		recorder.attach(ws);
		ASSERT_TRUE(ws.connect().has_value());
		ASSERT_TRUE(server.wait_for_connections(1));
		ASSERT_TRUE(recorder.reached(kalshi::WsState::Connected));

		server.drop();
		ASSERT_TRUE(recorder.reached(kalshi::WsState::Disconnected));
		EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);
		const std::vector<kalshi::WsState> states = recorder.states_snapshot();
		EXPECT_EQ(std::find(states.begin(), states.end(), kalshi::WsState::Reconnecting),
				  states.end());

		// After permanent disconnect terminates the service thread, connect() starts cleanly.
		ASSERT_TRUE(ws.connect().has_value());
		ASSERT_TRUE(server.wait_for_connections(2));
	}

	{
		kalshi::WsConfig config = local(server);
		config.max_reconnect_attempts = 1;
		Recorder recorder;
		kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
		recorder.attach(ws);
		ASSERT_TRUE(ws.connect().has_value());
		ASSERT_TRUE(server.wait_for_connections(3));
		ASSERT_TRUE(recorder.reached(kalshi::WsState::Connected));

		recorder.forget_states();
		server.drop_on_connect(true);
		server.drop();
		ASSERT_TRUE(recorder.reached(kalshi::WsState::Disconnected));
		std::optional<kalshi::WsError> error;
		while ((error = recorder.next_error(5s)) && !has(error->message, "Gave up")) {
		}
		ASSERT_TRUE(error.has_value());
		const std::vector<kalshi::WsState> states = recorder.states_snapshot();
		const std::vector<kalshi::WsState> with_connected{kalshi::WsState::Reconnecting,
														  kalshi::WsState::Connected,
														  kalshi::WsState::Disconnected};
		const std::vector<kalshi::WsState> without_connected{kalshi::WsState::Reconnecting,
															 kalshi::WsState::Disconnected};
		EXPECT_TRUE(states == with_connected || states == without_connected);
	}
}

TEST_F(WsClient, RemoveMarketsRequestSnapshotAndMoveAssignConnectedClient) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());

	const kalshi::ws::Subscription book = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXA"}}, 3);
	ASSERT_TRUE(ws.remove_markets(book, {"KXA"}).has_value());
	const std::optional<std::string> remove_cmd = server.next_command();
	ASSERT_TRUE(remove_cmd.has_value());
	EXPECT_TRUE(has(*remove_cmd, R"("action":"delete_markets")")) << *remove_cmd;

	ASSERT_TRUE(ws.request_snapshot(book, {"KXA"}).has_value());
	const std::optional<std::string> snap_cmd = server.next_command();
	ASSERT_TRUE(snap_cmd.has_value());
	EXPECT_TRUE(has(*snap_cmd, R"("action":"get_snapshot")")) << *snap_cmd;

	kalshi::WebSocketClient replacement(kalshi::test::make_signer(), local(server));
	ws = std::move(replacement);
	EXPECT_FALSE(ws.is_connected());
	ASSERT_TRUE(ws.connect().has_value());
	EXPECT_TRUE(server.wait_for_connections(2));
}

TEST_F(WsClient, RedirectedHandshakeDoesNotConnectOrReplayCredentials) {
	const kalshi::test::LoopbackServer redirector(kalshi::test::http_response(
		302, "", "Location: ws://127.0.0.1:" + std::to_string(server.port()) + "/steal\r\n"));

	kalshi::WsConfig config = local(server);
	config.url = "ws://127.0.0.1:" + std::to_string(redirector.port()) + "/trade-api/ws/v2";
	config.connect_timeout = 2s;
	config.auto_reconnect = false;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	const kalshi::Result<void> result = ws.connect();
	EXPECT_FALSE(result.has_value());
	EXPECT_FALSE(ws.is_connected());
	EXPECT_EQ(server.connections(), 0);
}

TEST_F(WsClient, ConcurrentConnectAndDisconnectAreSafe) {
	kalshi::WsConfig config = local(server);
	config.auto_reconnect = false;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);

	std::atomic<bool> go{false};
	std::vector<std::thread> workers;
	workers.reserve(4);
	for (int i = 0; i < 4; ++i) {
		const bool connector = i < 2;
		workers.emplace_back([&, connector] {
			while (!go.load(std::memory_order_acquire)) {
				std::this_thread::yield();
			}
			for (int round = 0; round < 3; ++round) {
				if (connector) {
					(void)ws.connect();
				} else {
					ws.disconnect();
				}
			}
		});
	}
	go.store(true, std::memory_order_release);
	for (std::thread& worker : workers) {
		worker.join();
	}
	ws.disconnect();
	EXPECT_FALSE(ws.is_connected());
}

// max_message_bytes bounds a whole message, however it is fragmented.
TEST_F(WsClient, MaxMessageBytesBoundsReassembledMessages) {
	const std::string trade =
		R"({"type":"trade","sid":1,"seq":1,"msg":{"trade_id":"t1","market_ticker":"KXA","yes_price_dollars":"0.4000","no_price_dollars":"0.6000","count_fp":"2.00","taker_side":"yes","ts":1700000000}})";
	// Exactly at the limit, and with no limit, the message gets through.
	for (const std::size_t limit : {trade.size(), std::size_t{0}}) {
		SCOPED_TRACE(limit);
		kalshi::WsConfig config = local(server);
		config.auto_reconnect = false;
		config.max_message_bytes = limit;
		Recorder recorder;
		kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
		recorder.attach(ws);
		ASSERT_TRUE(ws.connect().has_value());
		const kalshi::ws::Subscription trades =
			subscribe_acked(ws, server, recorder, kalshi::ws::Channel::Trade, {}, 1);

		server.send_fragments({trade.substr(0, 40), trade.substr(40, 60), trade.substr(100)});
		const std::optional<kalshi::ws::Update<kalshi::ws::Trade>> update =
			recorder.next<kalshi::ws::Update<kalshi::ws::Trade>>();
		ASSERT_TRUE(update.has_value());
		EXPECT_EQ(update->subscription, trades.id);
		EXPECT_EQ(update->msg.market_ticker, "KXA");
		if (limit == 0) {
			continue;
		}

		// One byte more fails and closes the connection.
		server.send_fragments({std::string(limit, 'a'), "b"});
		const std::optional<kalshi::WsError> error = recorder.next_error();
		ASSERT_TRUE(error.has_value());
		EXPECT_TRUE(has(error->message, "max_message_bytes")) << error->message;
		EXPECT_TRUE(recorder.reached(kalshi::WsState::Disconnected));
	}
}

TEST_F(WsClient, ExtremeConnectTimeoutDoesNotOverflowOrHang) {
	kalshi::WsConfig config = local(server);
	config.connect_timeout = std::chrono::milliseconds::max();
	config.auto_reconnect = false;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);

	const kalshi::Result<void> connected = ws.connect();
	ASSERT_TRUE(connected.has_value()) << connected.error().message;
	EXPECT_TRUE(ws.is_connected());
	ws.disconnect();

	server.reject(true);
	const kalshi::Result<void> refused = ws.connect();
	ASSERT_FALSE(refused.has_value());
	EXPECT_EQ(refused.error().code, kalshi::ErrorCode::NetworkError);
	EXPECT_FALSE(ws.is_connected());
}

// Destroying a WebSocketClient from its Connected callback while connect() is
// still returning must keep Impl alive until connect() finishes.
TEST_F(WsClient, DestroyingClientInConnectedCallbackDuringConnectIsSafe) {
	for (int attempt = 0; attempt < 5; ++attempt) {
		SCOPED_TRACE(attempt);
		std::shared_ptr<std::unique_ptr<kalshi::WebSocketClient>> holder =
			std::make_shared<std::unique_ptr<kalshi::WebSocketClient>>();
		std::shared_ptr<std::promise<void>> destroyed = std::make_shared<std::promise<void>>();
		std::future<void> destroyed_future = destroyed->get_future();
		kalshi::WsConfig config = local(server);
		config.auto_reconnect = false;
		*holder = std::make_unique<kalshi::WebSocketClient>(kalshi::test::make_signer(), config);
		kalshi::WebSocketClient* raw = holder->get();
		raw->on_state_change([weak = std::weak_ptr{holder}, destroyed](kalshi::WsState state) {
			if (state == kalshi::WsState::Connected) {
				if (const std::shared_ptr owner = weak.lock()) {
					owner->reset();
					destroyed->set_value();
				}
			}
		});
		const kalshi::Result<void> result = raw->connect();
		ASSERT_EQ(destroyed_future.wait_for(5s), std::future_status::ready);
		(void)result;
	}
}

TEST_F(WsClient, DestructionDuringReconnectPreventsAReplacementWorker) {
	std::promise<void> reconnecting;
	std::future<void> ready = reconnecting.get_future();
	std::atomic<bool> replacing{false};
	std::unique_ptr<kalshi::WebSocketClient> client =
		std::make_unique<kalshi::WebSocketClient>(kalshi::test::make_signer(), local(server));
	kalshi::WebSocketClient* raw = client.get();
	raw->on_state_change([&](kalshi::WsState state) {
		if (state != kalshi::WsState::Reconnecting) {
			return;
		}
		reconnecting.set_value();
		// The second connect() stops this session before joining this callback.
		const std::chrono::steady_clock::time_point deadline =
			std::chrono::steady_clock::now() + 5s;
		while (!replacing || raw->state() != kalshi::WsState::Disconnected) {
			if (std::chrono::steady_clock::now() >= deadline) {
				FAIL() << "connect() did not stop the previous session";
			}
			std::this_thread::yield();
		}
		client.reset();
	});
	ASSERT_TRUE(raw->connect());
	ASSERT_TRUE(server.wait_for_connections(1));
	server.drop();
	ASSERT_EQ(ready.wait_for(5s), std::future_status::ready);
	replacing = true;
	EXPECT_FALSE(raw->connect());
	EXPECT_EQ(client, nullptr);
	EXPECT_EQ(server.connections(), 1);
}

// Two clients simultaneously disconnecting each other from their own network
// threads must not deadlock joining each other's service threads.
TEST_F(WsClient, ReciprocalNetworkThreadDisconnectsDoNotDeadlock) {
	WsTestServer other_server;
	ASSERT_TRUE(other_server.running());
	std::mutex rendezvous_mutex;
	std::condition_variable rendezvous_cv;
	int arrived = 0;
	const auto wait_both = [&] {
		std::unique_lock lock(rendezvous_mutex);
		++arrived;
		rendezvous_cv.notify_all();
		return rendezvous_cv.wait_for(lock, 5s, [&] { return arrived == 2; });
	};
	std::promise<void> a_done;
	std::promise<void> b_done;
	std::future<void> a_done_future = a_done.get_future();
	std::future<void> b_done_future = b_done.get_future();
	std::atomic<bool> a_once{false};
	std::atomic<bool> b_once{false};
	std::thread::id a_thread;
	std::thread::id b_thread;
	std::promise<std::thread::id> a_ended;
	std::promise<std::thread::id> b_ended;
	std::future<std::thread::id> a_end = a_ended.get_future();
	std::future<std::thread::id> b_end = b_ended.get_future();
	kalshi::WebSocketClient a(kalshi::test::make_signer(), local(server));
	kalshi::WebSocketClient b(kalshi::test::make_signer(), local(other_server));
	a.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected) {
			a_ended.set_value(std::this_thread::get_id());
		}
	});
	b.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected) {
			b_ended.set_value(std::this_thread::get_id());
		}
	});
	a.on_error([&](const kalshi::WsError&) {
		if (a_once.exchange(true)) {
			return;
		}
		a_thread = std::this_thread::get_id();
		if (wait_both()) {
			b.disconnect();
		}
		a_done.set_value();
	});
	b.on_error([&](const kalshi::WsError&) {
		if (b_once.exchange(true)) {
			return;
		}
		b_thread = std::this_thread::get_id();
		if (wait_both()) {
			a.disconnect();
		}
		b_done.set_value();
	});
	ASSERT_TRUE(a.connect().has_value());
	ASSERT_TRUE(b.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	ASSERT_TRUE(other_server.wait_for_connections(1));

	server.send(R"({"type":"error","id":1,"msg":{"code":1,"msg":"hold-a"}})");
	other_server.send(R"({"type":"error","id":2,"msg":{"code":1,"msg":"hold-b"}})");

	if (a_done_future.wait_for(5s) != std::future_status::ready ||
		b_done_future.wait_for(5s) != std::future_status::ready) {
		ADD_FAILURE() << "Reciprocal network-thread disconnect() deadlocked";
		std::_Exit(1); // the deadlocked threads would hang the test binary
	}
	EXPECT_EQ(a.state(), kalshi::WsState::Disconnected);
	EXPECT_EQ(b.state(), kalshi::WsState::Disconnected);
	ASSERT_EQ(a_end.wait_for(5s), std::future_status::ready);
	ASSERT_EQ(b_end.wait_for(5s), std::future_status::ready);
	EXPECT_EQ(a_end.get(), a_thread);
	EXPECT_EQ(b_end.get(), b_thread);
}

TEST_F(WsClient, RepeatedDisconnectFromNonReconnectingDisconnectedCallbackPreservesReplacement) {
	kalshi::WsConfig config = local(server);
	config.auto_reconnect = false;
	std::promise<void> entered;
	std::future<void> entered_future = entered.get_future();
	std::promise<void> go;
	std::shared_future<void> go_future = go.get_future().share();
	std::atomic<bool> once{false};
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	ws.on_state_change([&](kalshi::WsState state) {
		if (state != kalshi::WsState::Disconnected || once.exchange(true)) {
			return;
		}
		entered.set_value();
		if (go_future.wait_for(5s) == std::future_status::ready) {
			ws.disconnect();
		}
	});
	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	server.drop();
	ASSERT_EQ(entered_future.wait_for(5s), std::future_status::ready);
	ASSERT_TRUE(ws.subscribe(kalshi::ws::Channel::Trade).has_value());

	std::future<kalshi::Result<void>> reconnecting =
		std::async(std::launch::async, [&] { return ws.connect(); });
	std::this_thread::sleep_for(50ms);
	go.set_value();

	const kalshi::Result<void> result = reconnecting.get();
	ASSERT_TRUE(result.has_value()) << result.error().message;
	EXPECT_TRUE(ws.is_connected());
	EXPECT_EQ(ws.subscriptions().size(), 1U);
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	EXPECT_TRUE(has(*command, R"("cmd":"subscribe")")) << *command;
	ws.disconnect();
}

TEST_F(WsClient, NetworkCallbackConnectRejectsActiveWorkerAndRetriesExitedWorker) {
	WsTestServer other_server;
	ASSERT_TRUE(other_server.running());
	kalshi::WsConfig b_config = local(server);
	b_config.auto_reconnect = false;

	// Case 1: while B's worker is still active in a Disconnected callback, A's callback is
	// rejected.
	std::promise<void> b_in_cb;
	std::future<void> b_in_cb_future = b_in_cb.get_future();
	std::promise<void> b_release;
	std::shared_future<void> b_release_future = b_release.get_future().share();
	std::atomic<bool> b_once{false};
	kalshi::WebSocketClient b(kalshi::test::make_signer(), b_config);
	b.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected && !b_once.exchange(true)) {
			b_in_cb.set_value();
			(void)b_release_future.wait_for(5s);
		}
	});
	ASSERT_TRUE(b.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	server.drop();
	ASSERT_EQ(b_in_cb_future.wait_for(5s), std::future_status::ready);

	std::mutex res_mutex;
	std::condition_variable res_cv;
	std::vector<kalshi::Result<void>> results;
	kalshi::WebSocketClient a(kalshi::test::make_signer(), local(other_server));
	a.on_error([&](const kalshi::WsError&) {
		kalshi::Result<void> res = b.connect();
		const std::lock_guard lock(res_mutex);
		results.push_back(std::move(res));
		res_cv.notify_all();
	});
	ASSERT_TRUE(a.connect().has_value());
	ASSERT_TRUE(other_server.wait_for_connections(1));
	other_server.send(R"({"type":"error","id":1,"msg":{"code":1,"msg":"while-active"}})");
	{
		std::unique_lock lock(res_mutex);
		ASSERT_TRUE(res_cv.wait_for(lock, 5s, [&] { return results.size() == 1U; }));
		ASSERT_FALSE(results[0].has_value());
		EXPECT_TRUE(has(results[0].error().message, "worker is still active"))
			<< results[0].error().message;
	}

	// Case 2: once B's worker finishes run(), A's callback can retry B.connect() cleanly.
	b_release.set_value();
	const std::chrono::steady_clock::time_point retry_deadline =
		std::chrono::steady_clock::now() + 5s;
	bool connected = false;
	for (std::size_t attempt = 2; !connected && std::chrono::steady_clock::now() < retry_deadline;
		 ++attempt) {
		other_server.send(R"({"type":"error","id":)" + std::to_string(attempt) +
						  R"(,"msg":{"code":1,"msg":"after-exit"}})");
		std::unique_lock lock(res_mutex);
		ASSERT_TRUE(res_cv.wait_for(lock, 5s, [&] { return results.size() == attempt; }));
		if (results.back().has_value()) {
			connected = true;
		} else {
			EXPECT_TRUE(has(results.back().error().message, "worker is still active"))
				<< results.back().error().message;
			lock.unlock();
			std::this_thread::sleep_for(10ms);
		}
	}
	ASSERT_TRUE(connected);
	EXPECT_TRUE(b.is_connected());
	a.disconnect();
	b.disconnect();
}

TEST_F(WsClient, DisconnectInsideUnsolicitedDisconnectedCallbackClearsSubscriptions) {
	kalshi::WsConfig config = local(server);
	config.auto_reconnect = false;
	std::promise<void> disconnected;
	std::future<void> disconnected_future = disconnected.get_future();
	std::atomic<bool> once{false};
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	ws.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected && !once.exchange(true)) {
			ws.disconnect();
			disconnected.set_value();
		}
	});
	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	ASSERT_TRUE(ws.subscribe(kalshi::ws::Channel::Ticker, {.market_ticker = "KXA"}).has_value());
	ASSERT_TRUE(server.next_command().has_value());

	server.drop();
	ASSERT_EQ(disconnected_future.wait_for(5s), std::future_status::ready);
	EXPECT_TRUE(ws.subscriptions().empty());

	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(2));
	expect_no_command(ws, server);
	ws.disconnect();
}

#ifndef _WIN32
// Windows runs dynamic thread_local destructors under LdrpLoaderLock, which
// blocks a replacement worker thread from starting while ~TlsGuard() waits.
TEST_F(WsClient, OldWorkerThreadLocalDestructorDisconnectPreservesCallbackReplacement) {
	struct TlsState {
		kalshi::WebSocketClient* client{nullptr};
		std::atomic<bool> canceled{false};
		std::atomic<bool> signaled{false};
		std::atomic<bool> disconnected{false};
		std::promise<void> replacement_ready;
		std::shared_future<void> replacement_future{replacement_ready.get_future().share()};
		std::promise<void> dtor_done;
	};
	struct TlsGuard {
		std::shared_ptr<TlsState> state;
		~TlsGuard() {
			if (state) {
				if (state->replacement_future.wait_for(5s) == std::future_status::ready &&
					!state->canceled.load(std::memory_order_acquire)) {
					state->client->disconnect();
					state->disconnected.store(true, std::memory_order_release);
				}
				state->dtor_done.set_value();
			}
		}
		static void install(std::shared_ptr<TlsState> s) {
			thread_local TlsGuard guard;
			guard.state = std::move(s);
		}
	};

	WsTestServer other_server;
	ASSERT_TRUE(other_server.running());
	kalshi::WsConfig b_config = local(server);
	b_config.auto_reconnect = false;
	const std::shared_ptr<TlsState> state = std::make_shared<TlsState>();
	std::future<void> dtor_future = state->dtor_done.get_future();

	std::promise<void> b_disconnected;
	std::future<void> b_disconnected_future = b_disconnected.get_future();
	std::atomic<bool> b_once{false};
	kalshi::WebSocketClient b(kalshi::test::make_signer(), b_config);
	struct Cleanup {
		std::shared_ptr<TlsState> state;
		std::future<void>* dtor_future;
		bool installed{false};
		~Cleanup() {
			state->canceled.store(true, std::memory_order_release);
			if (!state->signaled.exchange(true)) {
				state->replacement_ready.set_value();
			}
			if (installed) {
				(void)dtor_future->wait_for(5s);
			}
		}
	} cleanup{state, &dtor_future};
	state->client = &b;
	b.on_state_change([&](kalshi::WsState st) {
		if (st == kalshi::WsState::Disconnected && !b_once.exchange(true)) {
			TlsGuard::install(state);
			b_disconnected.set_value();
		}
	});
	ASSERT_TRUE(b.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	server.drop();
	ASSERT_EQ(b_disconnected_future.wait_for(5s), std::future_status::ready);
	cleanup.installed = true;

	std::mutex res_mutex;
	std::condition_variable res_cv;
	std::vector<kalshi::Result<void>> results;
	kalshi::WebSocketClient a(kalshi::test::make_signer(), local(other_server));
	a.on_error([&](const kalshi::WsError&) {
		kalshi::Result<void> res = b.connect();
		const std::lock_guard lock(res_mutex);
		results.push_back(std::move(res));
		res_cv.notify_all();
	});
	ASSERT_TRUE(a.connect().has_value());
	ASSERT_TRUE(other_server.wait_for_connections(1));

	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + 5s;
	bool replaced = false;
	for (std::size_t attempt = 1; !replaced && std::chrono::steady_clock::now() < deadline;
		 ++attempt) {
		other_server.send(R"({"type":"error","id":)" + std::to_string(attempt) +
						  R"(,"msg":{"code":1,"msg":"replace"}})");
		std::unique_lock lock(res_mutex);
		ASSERT_TRUE(res_cv.wait_for(lock, 5s, [&] { return results.size() == attempt; }));
		if (results.back().has_value()) {
			replaced = true;
		} else {
			lock.unlock();
			std::this_thread::sleep_for(10ms);
		}
	}
	ASSERT_TRUE(replaced);
	ASSERT_TRUE(b.subscribe(kalshi::ws::Channel::Trade).has_value());
	if (!state->signaled.exchange(true)) {
		state->replacement_ready.set_value();
	}
	ASSERT_EQ(dtor_future.wait_for(5s), std::future_status::ready);
	EXPECT_TRUE(state->disconnected.load(std::memory_order_acquire));
	EXPECT_TRUE(b.is_connected());
	EXPECT_EQ(b.subscriptions().size(), 1U);
	a.disconnect();
	b.disconnect();
}
#endif

namespace {
struct HookGuard {
	explicit HookGuard(void (*hook)()) { kalshi::detail::set_before_worker_start_hook(hook); }
	~HookGuard() { kalshi::detail::set_before_worker_start_hook(nullptr); }
};

struct PreWorkerGate {
	inline static std::atomic<bool> armed{false};
	inline static std::promise<void>* entered{nullptr};
	inline static std::shared_future<void> release{};

	static void pause() {
		if (!armed.exchange(false)) {
			return;
		}
		if (entered != nullptr) {
			entered->set_value();
		}
		if (release.valid()) {
			(void)release.wait_for(std::chrono::seconds{5});
		}
	}
};

struct ConnectStopGate {
	inline static std::atomic<bool> armed{false};
	inline static WsTestServer* server{nullptr};
	inline static std::future<void>* connected{nullptr};
	inline static std::atomic<bool> hook_saw_connected{false};

	static void pause() {
		if (!armed.exchange(false, std::memory_order_acq_rel)) {
			return;
		}
		if (server != nullptr) {
			server->hold_handshakes(false);
		}
		if (connected != nullptr && connected->wait_for(3s) == std::future_status::ready) {
			hook_saw_connected.store(true, std::memory_order_release);
		}
	}
};

struct StopHookGuard {
	explicit StopHookGuard(void (*hook)()) { kalshi::detail::set_before_connect_stop_hook(hook); }
	~StopHookGuard() {
		ConnectStopGate::armed.store(false, std::memory_order_release);
		ConnectStopGate::server = nullptr;
		ConnectStopGate::connected = nullptr;
		kalshi::detail::set_before_connect_stop_hook(nullptr);
	}
};
} // namespace

TEST_F(WsClient, NetworkCallbackConnectCancelledBeforeWorkerStartReportsDisconnectedAndIsolates) {
	// Subcase 1: workerless cancellation delivers Disconnected once and B repeating disconnect
	// preserves a concurrent replacement B.connect() and its subscriptions.
	{
		WsTestServer sa;
		WsTestServer sb;
		WsTestServer sc;
		ASSERT_TRUE(sa.running());
		ASSERT_TRUE(sb.running());
		ASSERT_TRUE(sc.running());

		std::promise<void> hook_hit;
		std::future<void> hook_hit_future = hook_hit.get_future();
		std::promise<void> hook_release;
		PreWorkerGate::entered = &hook_hit;
		PreWorkerGate::release = hook_release.get_future().share();
		const HookGuard guard(&PreWorkerGate::pause);

		std::promise<bool> connect_finished;
		std::future<bool> connect_future = connect_finished.get_future();
		std::promise<void> b_in_disconnected;
		std::future<void> b_in_disconnected_future = b_in_disconnected.get_future();
		std::promise<void> b_release_disconnected;
		std::shared_future<void> b_release_disconnected_future =
			b_release_disconnected.get_future().share();
		std::atomic<bool> hook_released{false};
		std::atomic<bool> b_released{false};
		std::atomic<int> disconnects{0};
		std::atomic<bool> a_once{false};
		std::atomic<bool> c_once{false};
		kalshi::WebSocketClient b(kalshi::test::make_signer(), local(sb));
		kalshi::WebSocketClient a(kalshi::test::make_signer(), local(sa));
		kalshi::WebSocketClient c(kalshi::test::make_signer(), local(sc));
		struct CleanupGuard {
			std::promise<void>* hook_release;
			std::atomic<bool>* hook_released;
			std::promise<void>* b_release;
			std::atomic<bool>* b_released;
			kalshi::WebSocketClient* c;
			kalshi::WebSocketClient* a;
			kalshi::WebSocketClient* b;
			~CleanupGuard() {
				if (!hook_released->exchange(true)) {
					hook_release->set_value();
				}
				if (!b_released->exchange(true)) {
					b_release->set_value();
				}
				c->disconnect();
				a->disconnect();
				b->disconnect();
			}
		} cleanup{&hook_release, &hook_released, &b_release_disconnected, &b_released, &c, &a, &b};
		b.on_state_change([&](kalshi::WsState state) {
			if (state == kalshi::WsState::Disconnected && disconnects.fetch_add(1) == 0) {
				b_in_disconnected.set_value();
				(void)b_release_disconnected_future.wait_for(5s);
				b.disconnect(); // Must not cancel replacement B.connect() or erase subscriptions.
			}
		});
		a.on_error([&](const kalshi::WsError&) {
			if (!a_once.exchange(true)) {
				connect_finished.set_value(b.connect().has_value());
			}
		});
		c.on_error([&](const kalshi::WsError&) {
			if (!c_once.exchange(true)) {
				b.disconnect();
				if (!hook_released.exchange(true)) {
					hook_release.set_value();
				}
			}
		});
		ASSERT_TRUE(a.connect().has_value());
		ASSERT_TRUE(c.connect().has_value());
		ASSERT_TRUE(sa.wait_for_connections(1));
		ASSERT_TRUE(sc.wait_for_connections(1));

		PreWorkerGate::armed.store(true);
		sa.send(R"({"type":"error","id":1,"msg":{"code":1,"msg":"start"}})");
		ASSERT_EQ(hook_hit_future.wait_for(5s), std::future_status::ready);
		sc.send(R"({"type":"error","id":2,"msg":{"code":1,"msg":"cancel"}})");
		ASSERT_EQ(b_in_disconnected_future.wait_for(5s), std::future_status::ready);
		ASSERT_TRUE(b.subscribe(kalshi::ws::Channel::Trade).has_value());

		std::future<kalshi::Result<void>> replacement =
			std::async(std::launch::async, [&] { return b.connect(); });
		std::this_thread::sleep_for(50ms);
		if (!b_released.exchange(true)) {
			b_release_disconnected.set_value();
		}

		ASSERT_EQ(connect_future.wait_for(5s), std::future_status::ready);
		EXPECT_FALSE(connect_future.get());
		const kalshi::Result<void> replacement_res = replacement.get();
		ASSERT_TRUE(replacement_res.has_value()) << replacement_res.error().message;
		EXPECT_EQ(disconnects.load(), 1);
		EXPECT_EQ(b.subscriptions().size(), 1U);
		a.disconnect();
		b.disconnect();
		c.disconnect();
	}

	// Subcase 2: nested Disconnected stack (A reports Disconnected -> calls B.connect(), cancelled
	// before B's worker starts -> B's Disconnected calls A.disconnect()) preserves A's replacement.
	{
		WsTestServer sa;
		WsTestServer sb;
		WsTestServer sc;
		ASSERT_TRUE(sa.running());
		ASSERT_TRUE(sb.running());
		ASSERT_TRUE(sc.running());
		kalshi::WsConfig a_cfg = local(sa);
		a_cfg.auto_reconnect = false;

		std::promise<void> hook_hit;
		std::future<void> hook_hit_future = hook_hit.get_future();
		std::promise<void> hook_release;
		PreWorkerGate::entered = &hook_hit;
		PreWorkerGate::release = hook_release.get_future().share();
		const HookGuard guard(&PreWorkerGate::pause);

		std::promise<void> a_entered;
		std::future<void> a_entered_future = a_entered.get_future();
		std::promise<void> a_go;
		std::shared_future<void> a_go_future = a_go.get_future().share();
		std::atomic<bool> hook_released{false};
		std::atomic<bool> a_go_sent{false};
		std::atomic<bool> a_once{false};
		std::atomic<bool> b_once{false};
		std::atomic<bool> c_once{false};
		kalshi::WebSocketClient b(kalshi::test::make_signer(), local(sb));
		kalshi::WebSocketClient a(kalshi::test::make_signer(), a_cfg);
		kalshi::WebSocketClient c(kalshi::test::make_signer(), local(sc));
		struct CleanupGuard {
			std::promise<void>* hook_release;
			std::atomic<bool>* hook_released;
			std::promise<void>* a_go;
			std::atomic<bool>* a_go_sent;
			kalshi::WebSocketClient* c;
			kalshi::WebSocketClient* a;
			kalshi::WebSocketClient* b;
			~CleanupGuard() {
				if (!hook_released->exchange(true)) {
					hook_release->set_value();
				}
				if (!a_go_sent->exchange(true)) {
					a_go->set_value();
				}
				c->disconnect();
				a->disconnect();
				b->disconnect();
			}
		} cleanup{&hook_release, &hook_released, &a_go, &a_go_sent, &c, &a, &b};
		b.on_state_change([&](kalshi::WsState state) {
			if (state == kalshi::WsState::Disconnected && !b_once.exchange(true)) {
				a.disconnect(); // Nested inside A's Disconnected report: must be ignored for A.
			}
		});
		a.on_state_change([&](kalshi::WsState state) {
			if (state == kalshi::WsState::Disconnected && !a_once.exchange(true)) {
				a_entered.set_value();
				(void)a_go_future.wait_for(5s);
				EXPECT_FALSE(b.connect().has_value());
			}
		});
		c.on_error([&](const kalshi::WsError&) {
			if (!c_once.exchange(true)) {
				b.disconnect();
				if (!hook_released.exchange(true)) {
					hook_release.set_value();
				}
			}
		});
		ASSERT_TRUE(a.connect().has_value());
		ASSERT_TRUE(c.connect().has_value());
		ASSERT_TRUE(sa.wait_for_connections(1));
		ASSERT_TRUE(sc.wait_for_connections(1));

		sa.drop();
		ASSERT_EQ(a_entered_future.wait_for(5s), std::future_status::ready);
		ASSERT_TRUE(a.subscribe(kalshi::ws::Channel::Trade).has_value());
		std::future<kalshi::Result<void>> a_replacement =
			std::async(std::launch::async, [&] { return a.connect(); });
		std::this_thread::sleep_for(50ms);
		PreWorkerGate::armed.store(true);
		if (!a_go_sent.exchange(true)) {
			a_go.set_value();
		}
		ASSERT_EQ(hook_hit_future.wait_for(5s), std::future_status::ready);
		sc.send(R"({"type":"error","id":3,"msg":{"code":1,"msg":"cancel-b"}})");

		const kalshi::Result<void> a_res = a_replacement.get();
		ASSERT_TRUE(a_res.has_value()) << a_res.error().message;
		EXPECT_EQ(a.subscriptions().size(), 1U);
		a.disconnect();
		b.disconnect();
		c.disconnect();
	}
}

TEST_F(WsClient, NetworkCallbackConnectTimeoutAfterWorkerConnectedReportsDisconnected) {
	WsTestServer sa;
	WsTestServer sb;
	ASSERT_TRUE(sa.running());
	ASSERT_TRUE(sb.running());

	sb.hold_handshakes(true);
	struct HoldGuard {
		WsTestServer* srv;
		~HoldGuard() { srv->hold_handshakes(false); }
	} hold_guard{&sb};

	kalshi::WsConfig b_cfg = local(sb);
	b_cfg.connect_timeout = 250ms;
	b_cfg.auto_reconnect = false;

	std::mutex states_mutex;
	std::vector<kalshi::WsState> states;
	std::promise<void> b_connected;
	std::future<void> b_connected_future = b_connected.get_future();
	std::promise<void> b_disconnected;
	std::future<void> b_disconnected_future = b_disconnected.get_future();
	std::atomic<bool> saw_connected{false};
	std::atomic<bool> saw_disconnected{false};
	std::promise<kalshi::Result<void>> connect_result;
	std::future<kalshi::Result<void>> connect_result_future = connect_result.get_future();
	std::atomic<bool> a_once{false};

	ConnectStopGate::server = &sb;
	ConnectStopGate::connected = &b_connected_future;
	ConnectStopGate::hook_saw_connected.store(false, std::memory_order_release);
	const StopHookGuard guard(&ConnectStopGate::pause);

	kalshi::WebSocketClient b(kalshi::test::make_signer(), b_cfg);
	b.on_state_change([&](kalshi::WsState state) {
		{
			const std::lock_guard lock(states_mutex);
			states.push_back(state);
		}
		if (state == kalshi::WsState::Connected && !saw_connected.exchange(true)) {
			b_connected.set_value();
		} else if (state == kalshi::WsState::Disconnected && !saw_disconnected.exchange(true)) {
			b_disconnected.set_value();
		}
	});

	kalshi::WebSocketClient a(kalshi::test::make_signer(), local(sa));
	a.on_error([&](const kalshi::WsError&) {
		if (!a_once.exchange(true)) {
			connect_result.set_value(b.connect());
		}
	});

	ASSERT_TRUE(a.connect().has_value());
	ASSERT_TRUE(sa.wait_for_connections(1));

	ConnectStopGate::armed.store(true, std::memory_order_release);
	sa.send(R"({"type":"error","id":1,"msg":{"code":1,"msg":"timeout-race"}})");

	ASSERT_EQ(connect_result_future.wait_for(10s), std::future_status::ready);
	const kalshi::Result<void> res = connect_result_future.get();
	ASSERT_FALSE(res.has_value());
	EXPECT_TRUE(has(res.error().message, "Timed out")) << res.error().message;
	EXPECT_TRUE(ConnectStopGate::hook_saw_connected.load(std::memory_order_acquire));

	ASSERT_EQ(b_disconnected_future.wait_for(5s), std::future_status::ready);
	{
		const std::lock_guard lock(states_mutex);
		EXPECT_EQ(states, (std::vector<kalshi::WsState>{kalshi::WsState::Connected,
														kalshi::WsState::Disconnected}));
	}
	EXPECT_EQ(b.state(), kalshi::WsState::Disconnected);

	ASSERT_TRUE(b.connect().has_value());
	EXPECT_TRUE(b.is_connected());

	a.disconnect();
	b.disconnect();
}

TEST_F(WsClient, DisconnectInsideGaveUpDisconnectedCallbackStopsTrailingError) {
	struct WorkerExitGuard {
		std::shared_ptr<std::promise<void>> done;
		~WorkerExitGuard() {
			if (done) {
				done->set_value();
			}
		}
		static void install(std::shared_ptr<std::promise<void>> signal) {
			thread_local WorkerExitGuard guard;
			guard.done = std::move(signal);
		}
	};

	kalshi::WsConfig config = local(server);
	config.max_reconnect_attempts = 1;
	const std::shared_ptr<std::promise<void>> worker_done = std::make_shared<std::promise<void>>();
	std::future<void> worker_done_future = worker_done->get_future();
	std::atomic<bool> once{false};
	std::atomic<bool> saw_gave_up{false};
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	ws.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected && !once.exchange(true)) {
			WorkerExitGuard::install(worker_done);
			ws.disconnect();
		}
	});
	ws.on_error([&](const kalshi::WsError& error) {
		if (has(error.message, "Gave up")) {
			saw_gave_up.store(true);
		}
	});
	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	ASSERT_TRUE(ws.subscribe(kalshi::ws::Channel::Ticker, {.market_ticker = "KXA"}).has_value());
	ASSERT_TRUE(server.next_command().has_value());

	server.drop_on_connect(true);
	server.drop();
	// Wait for the worker thread itself to exit run() so any trailing error or
	// stale subscription state would already be observable before external disconnect.
	ASSERT_EQ(worker_done_future.wait_for(5s), std::future_status::ready);
	EXPECT_TRUE(ws.subscriptions().empty());
	EXPECT_FALSE(saw_gave_up.load());
	ws.disconnect();
}

TEST_F(WsClient, OldWorkerThreadLocalDestructorRepeatDisconnectPreservesQueuedSubscriptions) {
	struct TlsState {
		kalshi::WebSocketClient* client{nullptr};
		std::atomic<bool> canceled{false};
		std::atomic<bool> signaled{false};
		std::atomic<bool> disconnected{false};
		std::promise<void> release;
		std::shared_future<void> release_future{release.get_future().share()};
		std::promise<void> dtor_done;
	};
	struct TlsGuard {
		std::shared_ptr<TlsState> state;
		~TlsGuard() {
			if (state) {
				if (state->release_future.wait_for(5s) == std::future_status::ready &&
					!state->canceled.load(std::memory_order_acquire)) {
					state->client->disconnect();
					state->disconnected.store(true, std::memory_order_release);
				}
				state->dtor_done.set_value();
			}
		}
		static void install(std::shared_ptr<TlsState> s) {
			thread_local TlsGuard guard;
			guard.state = std::move(s);
		}
	};

	kalshi::WsConfig b_config = local(server);
	b_config.auto_reconnect = false;
	const std::shared_ptr<TlsState> state = std::make_shared<TlsState>();
	std::future<void> dtor_future = state->dtor_done.get_future();

	std::promise<void> b_disconnected;
	std::future<void> b_disconnected_future = b_disconnected.get_future();
	std::atomic<bool> b_once{false};
	kalshi::WebSocketClient b(kalshi::test::make_signer(), b_config);
	struct Cleanup {
		std::shared_ptr<TlsState> state;
		std::future<void>* dtor_future;
		bool installed{false};
		~Cleanup() {
			state->canceled.store(true, std::memory_order_release);
			if (!state->signaled.exchange(true)) {
				state->release.set_value();
			}
			if (installed) {
				(void)dtor_future->wait_for(5s);
			}
		}
	} cleanup{state, &dtor_future};
	state->client = &b;
	b.on_state_change([&](kalshi::WsState st) {
		if (st == kalshi::WsState::Disconnected && !b_once.exchange(true)) {
			TlsGuard::install(state);
			b.disconnect();
			b_disconnected.set_value();
		}
	});
	ASSERT_TRUE(b.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));
	ASSERT_TRUE(b.subscribe(kalshi::ws::Channel::Ticker, {.market_ticker = "OLD"}).has_value());
	ASSERT_TRUE(server.next_command().has_value());
	server.drop();
	ASSERT_EQ(b_disconnected_future.wait_for(5s), std::future_status::ready);
	cleanup.installed = true;
	EXPECT_TRUE(b.subscriptions().empty());

	// Queue a new subscription before the retiring worker's TLS destructor repeats disconnect().
	ASSERT_TRUE(b.subscribe(kalshi::ws::Channel::Trade).has_value());
	if (!state->signaled.exchange(true)) {
		state->release.set_value();
	}
	ASSERT_EQ(dtor_future.wait_for(5s), std::future_status::ready);
	EXPECT_TRUE(state->disconnected.load(std::memory_order_acquire));
	EXPECT_EQ(b.subscriptions().size(), 1U);
	b.disconnect();
}

TEST_F(WsClient, DisconnectInsideImmediateCloseDisconnectedCallbackClearsSubscriptions) {
	kalshi::WsConfig config = local(server);
	config.auto_reconnect = false;
	for (int iter = 0; iter < 10; ++iter) {
		std::promise<void> disconnected;
		std::future<void> disconnected_future = disconnected.get_future();
		std::atomic<bool> once{false};
		kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
		ws.on_state_change([&](kalshi::WsState state) {
			if (state == kalshi::WsState::Disconnected && !once.exchange(true)) {
				ws.disconnect();
				disconnected.set_value();
			}
		});
		ASSERT_TRUE(
			ws.subscribe(kalshi::ws::Channel::Ticker, {.market_ticker = "KXA"}).has_value());
		server.drop_on_connect(true);
		const kalshi::Result<void> first = ws.connect();
		(void)first;
		ASSERT_EQ(disconnected_future.wait_for(5s), std::future_status::ready) << "iter=" << iter;
		EXPECT_TRUE(ws.subscriptions().empty()) << "iter=" << iter;

		server.drop_on_connect(false);
		ASSERT_TRUE(ws.connect().has_value()) << "iter=" << iter;
		expect_no_command(ws, server);
		ws.disconnect();
	}
}

TEST_F(WsClient, RepeatedCallbackReplacementsKeepRetiredWorkersBounded) {
	WsTestServer other_server;
	ASSERT_TRUE(other_server.running());
	std::mutex state_mutex;
	std::condition_variable state_cv;
	int b_disconnected = 0;
	std::mutex res_mutex;
	std::condition_variable res_cv;
	std::vector<kalshi::Result<void>> results;

	kalshi::WsConfig b_config = local(server);
	b_config.auto_reconnect = false;
	kalshi::WebSocketClient b(kalshi::test::make_signer(), b_config);
	b.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected) {
			const std::lock_guard lock(state_mutex);
			++b_disconnected;
			state_cv.notify_all();
		}
	});

	kalshi::WebSocketClient a(kalshi::test::make_signer(), local(other_server));
	a.on_error([&](const kalshi::WsError&) {
		kalshi::Result<void> res = b.connect();
		const std::lock_guard lock(res_mutex);
		results.push_back(std::move(res));
		res_cv.notify_all();
	});

	ASSERT_TRUE(a.connect().has_value());
	ASSERT_TRUE(other_server.wait_for_connections(1));
	ASSERT_TRUE(b.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));

	std::size_t attempt = 0;
	std::chrono::steady_clock::time_point settle_deadline{};
	for (int iter = 1;
		 iter <= 12 ||
		 ((kalshi::detail::last_retired_worker_count.load(std::memory_order_acquire) > 2U ||
		   kalshi::detail::last_retired_joiner_pending.load(std::memory_order_acquire) > 2U) &&
		  std::chrono::steady_clock::now() < settle_deadline);
		 ++iter) {
		if (iter > 12) {
			std::this_thread::sleep_for(20ms);
		}
		server.drop();
		{
			std::unique_lock lock(state_mutex);
			ASSERT_TRUE(state_cv.wait_for(lock, 5s, [&] { return b_disconnected >= iter; }))
				<< "iter=" << iter;
		}
		const std::chrono::steady_clock::time_point deadline =
			std::chrono::steady_clock::now() + 5s;
		bool replaced = false;
		while (!replaced && std::chrono::steady_clock::now() < deadline) {
			++attempt;
			other_server.send(R"({"type":"error","id":)" + std::to_string(attempt) +
							  R"(,"msg":{"code":1,"msg":"replace"}})");
			std::unique_lock lock(res_mutex);
			ASSERT_TRUE(res_cv.wait_for(lock, 5s, [&] { return results.size() == attempt; }))
				<< "iter=" << iter;
			if (results.back().has_value()) {
				replaced = true;
			} else {
				EXPECT_NE(results.back().error().message.find("still active"), std::string::npos)
					<< "iter=" << iter << " err=" << results.back().error().message;
				lock.unlock();
				std::this_thread::sleep_for(10ms);
			}
		}
		ASSERT_TRUE(replaced) << "iter=" << iter;
		EXPECT_TRUE(b.is_connected()) << "iter=" << iter;
		ASSERT_TRUE(server.wait_for_connections(iter + 1)) << "iter=" << iter;
		if (iter == 12) {
			settle_deadline = std::chrono::steady_clock::now() + 5s;
		}
	}

	ASSERT_TRUE(b.subscribe(kalshi::ws::Channel::Trade).has_value());
	EXPECT_EQ(b.subscriptions().size(), 1U);
	EXPECT_LE(kalshi::detail::last_retired_worker_count.load(std::memory_order_acquire), 2U);
	EXPECT_LE(kalshi::detail::last_retired_joiner_pending.load(std::memory_order_acquire), 2U);
	a.disconnect();
	b.disconnect();
}

namespace {

struct AfterWorkerDoneGate {
	static inline std::mutex mutex;
	static inline std::condition_variable cv;
	static inline bool armed{false};
	static inline bool released{false};
	static inline std::size_t blocked{0};

	static void arm() {
		const std::lock_guard lock(mutex);
		armed = true;
		released = false;
		blocked = 0;
	}

	static void release() {
		{
			const std::lock_guard lock(mutex);
			armed = false;
			released = true;
		}
		cv.notify_all();
	}

	static void hook() {
		std::unique_lock lock(mutex);
		if (!armed || released) {
			return;
		}
		++blocked;
		cv.notify_all();
		cv.wait(lock, [] { return released; });
	}

	[[nodiscard]] static bool wait_for_blocked(std::size_t target,
											   std::chrono::milliseconds timeout) {
		std::unique_lock lock(mutex);
		return cv.wait_for(lock, timeout, [target] { return blocked >= target; });
	}
};

struct AfterWorkerDoneGateGuard {
	~AfterWorkerDoneGateGuard() {
		kalshi::detail::set_after_worker_done_hook(nullptr);
		AfterWorkerDoneGate::release();
	}
};

} // namespace

TEST_F(WsClient, CallbackReplacementRejectsWhenRetiredWorkerCapacityExhausted) {
	WsTestServer trigger_server;
	ASSERT_TRUE(trigger_server.running());
	WsTestServer target_server;
	ASSERT_TRUE(target_server.running());
	std::mutex state_mutex;
	std::condition_variable state_cv;
	std::vector<kalshi::Result<void>> results;
	bool b_disconnected = false;

	kalshi::WsConfig config_a = local(trigger_server);
	config_a.auto_reconnect = true;
	kalshi::WsConfig config_b = local(target_server);
	config_b.auto_reconnect = false;
	config_b.connect_timeout = 5s;
	kalshi::WebSocketClient a(kalshi::test::make_signer(), config_a);
	kalshi::WebSocketClient b(kalshi::test::make_signer(), config_b);
	const AfterWorkerDoneGateGuard gate_guard;

	b.on_state_change([&](kalshi::WsState state) {
		if (state == kalshi::WsState::Disconnected) {
			const std::lock_guard lock(state_mutex);
			b_disconnected = true;
			state_cv.notify_all();
		}
	});
	a.on_error([&](const kalshi::WsError&) {
		kalshi::Result<void> res = b.connect();
		const std::lock_guard lock(state_mutex);
		results.push_back(std::move(res));
		state_cv.notify_all();
	});

	ASSERT_TRUE(a.connect().has_value());
	ASSERT_TRUE(trigger_server.wait_for_connections(1));
	ASSERT_TRUE(b.connect().has_value());
	ASSERT_TRUE(target_server.wait_for_connections(1));

	AfterWorkerDoneGate::arm();
	kalshi::detail::set_after_worker_done_hook(&AfterWorkerDoneGate::hook);

	for (std::size_t iter = 1; iter <= kalshi::detail::kMaxRetiredWorkers; ++iter) {
		{
			const std::lock_guard lock(state_mutex);
			b_disconnected = false;
		}
		target_server.drop();
		{
			std::unique_lock lock(state_mutex);
			ASSERT_TRUE(state_cv.wait_for(lock, 5s, [&] { return b_disconnected; }))
				<< "iter=" << iter;
		}
		ASSERT_TRUE(AfterWorkerDoneGate::wait_for_blocked(iter, 5000ms)) << "iter=" << iter;
		trigger_server.send(R"({"type":"error","id":1,"msg":{"code":1,"msg":"replace"}})");
		{
			std::unique_lock lock(state_mutex);
			ASSERT_TRUE(state_cv.wait_for(lock, 5s, [&] { return results.size() >= iter; }))
				<< "iter=" << iter;
			ASSERT_TRUE(results.back().has_value())
				<< "iter=" << iter << " err=" << results.back().error().message;
		}
		EXPECT_TRUE(b.is_connected()) << "iter=" << iter;
		ASSERT_TRUE(target_server.wait_for_connections(static_cast<int>(iter + 1)))
			<< "iter=" << iter;
		EXPECT_EQ(kalshi::detail::last_retired_worker_count.load(std::memory_order_acquire) +
					  kalshi::detail::last_retired_joiner_pending.load(std::memory_order_acquire),
				  iter);
	}

	const std::size_t overflow_iter = kalshi::detail::kMaxRetiredWorkers + 1;
	{
		const std::lock_guard lock(state_mutex);
		b_disconnected = false;
	}
	target_server.drop();
	{
		std::unique_lock lock(state_mutex);
		ASSERT_TRUE(state_cv.wait_for(lock, 5s, [&] { return b_disconnected; }));
	}
	ASSERT_TRUE(AfterWorkerDoneGate::wait_for_blocked(overflow_iter, 5000ms));
	trigger_server.send(R"({"type":"error","id":1,"msg":{"code":1,"msg":"overflow"}})");
	{
		std::unique_lock lock(state_mutex);
		ASSERT_TRUE(state_cv.wait_for(lock, 5s, [&] { return results.size() >= overflow_iter; }));
		ASSERT_FALSE(results.back().has_value());
		EXPECT_EQ(results.back().error().code, kalshi::ErrorCode::NetworkError);
		EXPECT_EQ(results.back().error().message, "Too busy");
	}
	EXPECT_EQ(kalshi::detail::last_retired_worker_count.load(std::memory_order_acquire) +
				  kalshi::detail::last_retired_joiner_pending.load(std::memory_order_acquire),
			  kalshi::detail::kMaxRetiredWorkers);
	EXPECT_EQ(b.state(), kalshi::WsState::Disconnected);

	kalshi::detail::set_after_worker_done_hook(nullptr);
	AfterWorkerDoneGate::release();

	bool recovered = false;
	const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + 5s;
	while (!recovered && std::chrono::steady_clock::now() < deadline) {
		std::size_t before = 0;
		{
			const std::lock_guard lock(state_mutex);
			before = results.size();
		}
		trigger_server.send(R"({"type":"error","id":1,"msg":{"code":1,"msg":"recover"}})");
		std::unique_lock lock(state_mutex);
		ASSERT_TRUE(state_cv.wait_for(lock, 5s, [&] { return results.size() > before; }));
		if (results.back().has_value()) {
			recovered = true;
		} else {
			EXPECT_EQ(results.back().error().message, "Too busy");
			lock.unlock();
			std::this_thread::sleep_for(10ms);
		}
	}
	ASSERT_TRUE(recovered);
	EXPECT_TRUE(b.is_connected());
	ASSERT_TRUE(target_server.wait_for_connections(
		static_cast<int>(kalshi::detail::kMaxRetiredWorkers + 2)));
	ASSERT_TRUE(b.subscribe(kalshi::ws::Channel::Trade).has_value());
	EXPECT_EQ(b.subscriptions().size(), 1U);
	a.disconnect();
	b.disconnect();
}
