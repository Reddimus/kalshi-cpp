// WebSocketClient against a local server: the handshake, subscriptions,
// reconnects, and callbacks that tear the client down.

#include "kalshi/websocket.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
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
#include <variant>
#include <vector>

#include "support/ws_test_server.hpp"
#include "test_signer_fixture.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using namespace std::chrono_literals;
using kalshi::test::WsTestServer;

/// Collects what a client delivers so the test thread can wait for it.
/// Declare it before the client, which calls into it until destroyed.
class Recorder {
public:
	void attach(kalshi::WebSocketClient& ws) {
		ws.on_message([this](const kalshi::WsMessage& message) {
			const std::lock_guard lock(mutex_);
			messages_.push_back(message);
			changed_.notify_all();
		});
		ws.on_error([this](const kalshi::WsError& error) {
			const std::lock_guard lock(mutex_);
			errors_.push_back(error);
			changed_.notify_all();
		});
		ws.on_state_change([this](kalshi::WsState state) {
			const std::lock_guard lock(mutex_);
			states_.push_back(state);
			changed_.notify_all();
		});
	}

	/// Waits for the next message of type T and removes it.
	template <typename T>
	std::optional<T> next(std::chrono::milliseconds timeout = 5s) {
		std::unique_lock lock(mutex_);
		std::vector<kalshi::WsMessage>::iterator found;
		const bool seen = changed_.wait_for(lock, timeout, [&] {
			found =
				std::find_if(messages_.begin(), messages_.end(), [](const kalshi::WsMessage& m) {
					return std::holds_alternative<T>(m);
				});
			return found != messages_.end();
		});
		if (!seen) {
			return std::nullopt;
		}
		T value = std::get<T>(*found);
		messages_.erase(found);
		return value;
	}

	std::optional<kalshi::WsError> next_error(std::chrono::milliseconds timeout = 5s) {
		std::unique_lock lock(mutex_);
		if (!changed_.wait_for(lock, timeout, [&] { return !errors_.empty(); })) {
			return std::nullopt;
		}
		kalshi::WsError error = errors_.front();
		errors_.erase(errors_.begin());
		return error;
	}

	bool reached(kalshi::WsState state, std::chrono::milliseconds timeout = 10s) {
		std::unique_lock lock(mutex_);
		return changed_.wait_for(lock, timeout, [&] {
			return std::find(states_.begin(), states_.end(), state) != states_.end();
		});
	}

	void forget_states() {
		const std::lock_guard lock(mutex_);
		states_.clear();
	}

	std::vector<kalshi::WsState> states_snapshot() const {
		const std::lock_guard lock(mutex_);
		return states_;
	}

private:
	mutable std::mutex mutex_;
	std::condition_variable changed_;
	std::vector<kalshi::WsMessage> messages_;
	std::vector<kalshi::WsError> errors_;
	std::vector<kalshi::WsState> states_;
};

kalshi::WsConfig local(const WsTestServer& server) {
	kalshi::WsConfig config;
	config.url = server.url();
	config.connect_timeout = 5s;
	config.reconnect_delay = 20ms;
	config.max_reconnect_delay = 100ms;
	return config;
}

// The command ID in a frame the client sent.
std::int64_t id_of(const std::string& command) {
	const std::size_t start = command.find("\"id\":");
	return start == std::string::npos ? -1 : std::stoll(command.substr(start + 5));
}

bool has(const std::string& text, std::string_view part) {
	return text.find(part) != std::string::npos;
}

std::string subscribed(std::int64_t id, std::string_view channel, std::int64_t sid) {
	return R"({"id":)" + std::to_string(id) + R"(,"type":"subscribed","msg":{"channel":")" +
		   std::string(channel) + R"(","sid":)" + std::to_string(sid) + "}}";
}

std::string delta(std::int64_t sid, std::int64_t seq) {
	return R"({"type":"orderbook_delta","sid":)" + std::to_string(sid) + R"(,"seq":)" +
		   std::to_string(seq) +
		   R"(,"msg":{"market_ticker":"KXA","market_id":"m","price_dollars":"0.5000","delta_fp":"1.00","side":"yes","ts_ms":1}})";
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
	kalshi::WebSocketClient ws(kalshi::test::make_signer("key-123"), local(server));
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
	// received. A non-empty signature over anything else would be refused.
	const std::string& key = kalshi::test::private_key_pem();
	const std::string& timestamp = headers["kalshi-access-timestamp:"];
	const std::string& signature = headers["kalshi-access-signature:"];
	EXPECT_TRUE(
		kalshi::test::signature_verifies(key, timestamp + "GET" + headers["path"], signature));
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

TEST_F(WsClient, HandshakeSignatureLeavesOutTheQueryString) {
	kalshi::WsConfig config = local(server);
	config.url += "?shard=3";
	kalshi::WebSocketClient ws(kalshi::test::make_signer("key-123"), config);
	ASSERT_TRUE(ws.connect().has_value());
	ASSERT_TRUE(server.wait_for_connections(1));

	std::map<std::string, std::string> headers = server.headers();
	if (!WsTestServer::kCapturesCustomHeaders) {
		GTEST_SKIP() << "libwebsockets was built without custom header support";
	}
	EXPECT_EQ(headers["kalshi-access-key:"], "key-123");
	EXPECT_EQ(headers["path"], "/trade-api/ws/v2");
	const std::string& key = kalshi::test::private_key_pem();
	const std::string& timestamp = headers["kalshi-access-timestamp:"];
	const std::string& signature = headers["kalshi-access-signature:"];
	EXPECT_TRUE(
		kalshi::test::signature_verifies(key, timestamp + "GET/trade-api/ws/v2", signature));
	EXPECT_FALSE(kalshi::test::signature_verifies(key, timestamp + "GET/trade-api/ws/v2?shard=3",
												  signature));
}

TEST_F(WsClient, RefusedHandshakeFailsFastWithTheReason) {
	server.reject(true);
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	const kalshi::Result<void> result = ws.connect();
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, kalshi::ErrorCode::NetworkError);
	EXPECT_TRUE(has(result.error().message, "connection failed")) << result.error().message;
	EXPECT_LT(std::chrono::steady_clock::now() - start, 4s);
	EXPECT_EQ(ws.state(), kalshi::WsState::Disconnected);

	server.reject(false);
	EXPECT_TRUE(ws.connect().has_value()); // a failed connect leaves the client reusable
}

#ifndef _WIN32
TEST_F(WsClient, ConnectTimesOutWhenTheHandshakeNeverFinishes) {
	// A listening socket that never accepts completes TCP but never upgrades.
	struct SocketGuard {
		int fd{-1};
		~SocketGuard() {
			if (fd >= 0) {
				::close(fd);
			}
		}
	};
	const SocketGuard listener{::socket(AF_INET, SOCK_STREAM, 0)};
	ASSERT_GE(listener.fd, 0);
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	ASSERT_EQ(::bind(listener.fd, reinterpret_cast<sockaddr*>(&address), length), 0);
	ASSERT_EQ(::listen(listener.fd, 1), 0);
	ASSERT_EQ(::getsockname(listener.fd, reinterpret_cast<sockaddr*>(&address), &length), 0);

	kalshi::WsConfig config;
	config.url = "ws://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/ws";
	config.connect_timeout = 300ms;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	const kalshi::Result<void> result = ws.connect();
	ASSERT_FALSE(result.has_value());
	EXPECT_TRUE(has(result.error().message, "Timed out")) << result.error().message;
}
#endif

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
	EXPECT_FALSE(server.next_command(200ms).has_value()); // nothing to name yet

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

	server.send(delta(2, 1));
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

	server.send(delta(3, 1));
	server.send(delta(3, 2));
	server.send(delta(3, 5));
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
	EXPECT_FALSE(recorder.next<kalshi::ws::Subscribed>(200ms).has_value());
	const std::optional<std::string> reply = server.next_command(200ms);
	EXPECT_FALSE(reply.has_value()) << *reply;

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
	const auto seen = [&](kalshi::WsState state) { // auto-ok: lambda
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
	std::promise<void> disconnected;
	std::future<void> disconnected_future = disconnected.get_future();
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	ASSERT_TRUE(ws.connect().has_value());
	ws.on_message([&](const kalshi::WsMessage&) {
		ws.disconnect();
		EXPECT_FALSE(ws.connect().has_value()); // not from the network thread
		disconnected.set_value();
	});
	const kalshi::Result<kalshi::ws::Subscription> trades =
		ws.subscribe(kalshi::ws::Channel::Trade);
	ASSERT_TRUE(trades.has_value());
	const std::optional<std::string> command = server.next_command();
	ASSERT_TRUE(command.has_value());
	server.send(subscribed(id_of(*command), "trade", 5));
	ASSERT_EQ(disconnected_future.wait_for(5s), std::future_status::ready);

	ws.on_message(nullptr);
	EXPECT_TRUE(ws.connect().has_value());
	EXPECT_TRUE(server.wait_for_connections(2));
}

TEST_F(WsClient, OversizedMessagesCloseTheConnection) {
	Recorder events;
	kalshi::WsConfig config = local(server);
	config.auto_reconnect = false;
	config.max_message_bytes = 32;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	events.attach(ws);
	ASSERT_TRUE(ws.connect());
	ASSERT_TRUE(server.wait_for_connections(1));
	server.send(std::string(128, 'x'));
	const std::optional<kalshi::WsError> error = events.next_error();
	ASSERT_TRUE(error);
	EXPECT_NE(error->message.find("max_message_bytes"), std::string::npos);
	EXPECT_TRUE(events.reached(kalshi::WsState::Disconnected));
}

TEST_F(WsClient, ExactMessageLimitAndUnlimitedMessagesParse) {
	const std::string message = R"({"type":"error","msg":{"code":1,"msg":"test"}})";
	int connections = 0;
	for (const std::size_t limit : {message.size(), std::size_t{0}}) {
		Recorder events;
		kalshi::WsConfig config = local(server);
		config.max_message_bytes = limit;
		kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
		events.attach(ws);
		ASSERT_TRUE(ws.connect());
		ASSERT_TRUE(server.wait_for_connections(++connections));
		server.send(message);
		const std::optional<kalshi::WsError> error = events.next_error();
		ASSERT_TRUE(error);
		EXPECT_EQ(error->message, "test");
	}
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
	EXPECT_FALSE(recorder.next<kalshi::ws::Update<kalshi::ws::Ticker>>(200ms).has_value());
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

	server.send(delta(3, 1));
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
	EXPECT_FALSE(server.next_command(200ms).has_value());
}

TEST_F(WsClient, MalformedListReplyReportsGapBeforeParseError) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());
	const kalshi::ws::Subscription book = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXA"}}, 3);

	server.send(delta(3, 1));
	ASSERT_TRUE(recorder.next<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>().has_value());

	const kalshi::Result<std::int64_t> list_id = ws.list_subscriptions();
	ASSERT_TRUE(list_id.has_value());
	ASSERT_TRUE(server.next_command().has_value());
	server.send(R"({"id":)" + std::to_string(*list_id) +
				R"(,"sid":3,"seq":3,"type":"ok","msg":{}})");

	const std::optional<kalshi::WsError> gap = recorder.next_error();
	ASSERT_TRUE(gap.has_value());
	EXPECT_TRUE(has(gap->message, "expected seq 2, got 3")) << gap->message;
	EXPECT_EQ(gap->subscription, book);
	const std::optional<kalshi::WsError> parse_error = recorder.next_error();
	ASSERT_TRUE(parse_error.has_value());
	EXPECT_EQ(parse_error->message, "Could not parse a list_subscriptions reply");
	EXPECT_EQ(parse_error->id, *list_id);

	const std::optional<std::string> resync = server.next_command();
	ASSERT_TRUE(resync.has_value());
	EXPECT_TRUE(has(*resync, R"("action":"get_snapshot")")) << *resync;
	EXPECT_FALSE(server.next_command(200ms).has_value());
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
	server.send(R"({"type":"error","id":99,"msg":{"code":1,"msg":"sentinel"}})");
	const std::optional<kalshi::WsError> sentinel = recorder.next_error();
	ASSERT_TRUE(sentinel.has_value());
	EXPECT_EQ(sentinel->message, "sentinel");
	EXPECT_FALSE(recorder.next<kalshi::ws::Update<kalshi::ws::Trade>>(200ms).has_value());
}

TEST_F(WsClient, EmptyMsgDataFrameIsNotDeliveredAndResyncsOrderbook) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());

	const kalshi::ws::Subscription ticker = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::Ticker, {.market_ticker = "KXA"}, 5);
	server.send(R"({"type":"ticker","sid":5,"msg":{}})");
	const std::optional<kalshi::WsError> ticker_error = recorder.next_error();
	ASSERT_TRUE(ticker_error.has_value());
	EXPECT_EQ(ticker_error->subscription, ticker);
	EXPECT_EQ(ticker_error->sid, 5);
	EXPECT_TRUE(has(ticker_error->message, "Could not parse a ticker frame"))
		<< ticker_error->message;
	EXPECT_FALSE(recorder.next<kalshi::ws::Update<kalshi::ws::Ticker>>(100ms).has_value());

	const kalshi::ws::Subscription book = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXA"}}, 3);
	server.send(delta(3, 1));
	ASSERT_TRUE(recorder.next<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>().has_value());

	server.send(R"({"type":"orderbook_delta","sid":3,"seq":2,"msg":{}})");
	const std::optional<kalshi::WsError> delta_error = recorder.next_error();
	ASSERT_TRUE(delta_error.has_value());
	EXPECT_EQ(delta_error->subscription, book);
	EXPECT_EQ(delta_error->sid, 3);
	EXPECT_EQ(delta_error->seq, 2);
	EXPECT_TRUE(has(delta_error->message, "Could not parse a orderbook_delta frame"))
		<< delta_error->message;
	EXPECT_FALSE(recorder.next<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>(100ms).has_value());

	const std::optional<std::string> resync = server.next_command();
	ASSERT_TRUE(resync.has_value());
	EXPECT_TRUE(has(*resync, R"("action":"get_snapshot")")) << *resync;
	EXPECT_FALSE(server.next_command(200ms).has_value());

	server.send(R"({"type":"orderbook_snapshot","sid":3,"seq":3,"msg":{"yes_dollars_fp":null}})");
	const std::optional<kalshi::WsError> snapshot_error = recorder.next_error();
	ASSERT_TRUE(snapshot_error.has_value());
	EXPECT_EQ(snapshot_error->subscription, book);
	EXPECT_EQ(snapshot_error->sid, 3);
	EXPECT_EQ(snapshot_error->seq, 3);
	EXPECT_TRUE(has(snapshot_error->message, "Could not parse a orderbook_snapshot frame"))
		<< snapshot_error->message;
	EXPECT_FALSE(
		recorder.next<kalshi::ws::Update<kalshi::ws::OrderbookSnapshot>>(100ms).has_value());

	const std::optional<std::string> snapshot_resync = server.next_command();
	ASSERT_TRUE(snapshot_resync.has_value());
	EXPECT_TRUE(has(*snapshot_resync, R"("action":"get_snapshot")")) << *snapshot_resync;
	EXPECT_FALSE(server.next_command(200ms).has_value());
}

TEST_F(WsClient, UnknownOnlyMsgDataFrameIsNotDeliveredAndResyncsOrderbook) {
	Recorder recorder;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), local(server));
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());

	const kalshi::ws::Subscription ticker = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::Ticker, {.market_ticker = "KXA"}, 5);
	server.send(R"({"type":"ticker","sid":5,"msg":{"zzz":1}})");
	const std::optional<kalshi::WsError> ticker_error = recorder.next_error();
	ASSERT_TRUE(ticker_error.has_value());
	EXPECT_EQ(ticker_error->subscription, ticker);
	EXPECT_EQ(ticker_error->sid, 5);
	EXPECT_TRUE(has(ticker_error->message, "Could not parse a ticker frame"))
		<< ticker_error->message;
	EXPECT_FALSE(recorder.next<kalshi::ws::Update<kalshi::ws::Ticker>>(100ms).has_value());

	const kalshi::ws::Subscription book = subscribe_acked(
		ws, server, recorder, kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXA"}}, 3);
	server.send(delta(3, 1));
	ASSERT_TRUE(recorder.next<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>().has_value());

	server.send(R"({"type":"orderbook_delta","sid":3,"seq":2,"msg":{"zzz":1}})");
	const std::optional<kalshi::WsError> delta_error = recorder.next_error();
	ASSERT_TRUE(delta_error.has_value());
	EXPECT_EQ(delta_error->subscription, book);
	EXPECT_EQ(delta_error->sid, 3);
	EXPECT_EQ(delta_error->seq, 2);
	const std::optional<std::string> resync = server.next_command();
	ASSERT_TRUE(resync.has_value());
	EXPECT_TRUE(has(*resync, R"("action":"get_snapshot")")) << *resync;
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
	struct RedirectServer {
		explicit RedirectServer(int target_port) {
#ifdef _WIN32
			using Socket = SOCKET;
			using AddrLen = int;
			constexpr Socket kInvalid = INVALID_SOCKET;
			auto close_fn = [](Socket s) { (void)::closesocket(s); };
			WSADATA wsa{};
			(void)::WSAStartup(MAKEWORD(2, 2), &wsa);
#else
			using Socket = int;
			using AddrLen = socklen_t;
			constexpr Socket kInvalid = -1;
			auto close_fn = [](Socket s) { (void)::close(s); };
#endif
			Socket listener = ::socket(AF_INET, SOCK_STREAM, 0);
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			addr.sin_port = 0;
			AddrLen addr_len = sizeof(addr);
			if (listener == kInvalid ||
				::bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
				::listen(listener, 4) != 0 ||
				::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
				if (listener != kInvalid) {
					close_fn(listener);
				}
				return;
			}
			port = ntohs(addr.sin_port);
			worker = std::thread([this, listener, target_port, close_fn]() mutable {
				while (!stop.load()) {
					fd_set rfds;
					FD_ZERO(&rfds);
					FD_SET(listener, &rfds);
					timeval tv{0, 50000};
#ifdef _WIN32
					const int ready = ::select(0, &rfds, nullptr, nullptr, &tv);
#else
					const int ready = ::select(listener + 1, &rfds, nullptr, nullptr, &tv);
#endif
					if (ready <= 0) {
						continue;
					}
					const Socket client = ::accept(listener, nullptr, nullptr);
					if (client == kInvalid) {
						continue;
					}
					char buf[4096];
					std::string req;
					while (req.find("\r\n\r\n") == std::string::npos) {
						const int received = static_cast<int>(::recv(client, buf, sizeof(buf), 0));
						if (received <= 0) {
							break;
						}
						req.append(buf, static_cast<std::size_t>(received));
					}
					const std::string reply = "HTTP/1.1 302 Found\r\nLocation: ws://127.0.0.1:" +
											  std::to_string(target_port) +
											  "/steal\r\nContent-Length: 0\r\nConnection: close\r\n"
											  "\r\n";
#ifdef MSG_NOSIGNAL
					(void)::send(client, reply.data(), static_cast<int>(reply.size()),
								 MSG_NOSIGNAL);
#else
#ifdef SO_NOSIGPIPE
					const int one = 1;
					(void)::setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
					(void)::send(client, reply.data(), static_cast<int>(reply.size()), 0);
#endif
					close_fn(client);
				}
				close_fn(listener);
			});
		}
		~RedirectServer() {
			stop.store(true);
			if (worker.joinable()) {
				worker.join();
			}
#ifdef _WIN32
			(void)::WSACleanup();
#endif
		}
		int port{0};
		std::atomic<bool> stop{false};
		std::thread worker;
	};

	const RedirectServer redirector(server.port());
	ASSERT_GT(redirector.port, 0);

	kalshi::WsConfig config = local(server);
	config.url = "ws://127.0.0.1:" + std::to_string(redirector.port) + "/trade-api/ws/v2";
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

TEST_F(WsClient, MultiFragmentFramesReassembleAndRespectMaxMessageBytes) {
	kalshi::WsConfig config = local(server);
	config.auto_reconnect = false;
	config.max_message_bytes = 256;
	kalshi::WebSocketClient ws(kalshi::test::make_signer(), config);
	Recorder recorder;
	recorder.attach(ws);
	ASSERT_TRUE(ws.connect().has_value());
	const kalshi::ws::Subscription trades =
		subscribe_acked(ws, server, recorder, kalshi::ws::Channel::Trade, {}, 1);

	const std::string trade =
		R"({"type":"trade","sid":1,"seq":1,"msg":{"trade_id":"t1","market_ticker":"KXA","yes_price_dollars":"0.4000","no_price_dollars":"0.6000","count_fp":"2.00","taker_side":"yes","ts":1700000000}})";
	ASSERT_LT(trade.size(), config.max_message_bytes);
	server.send_fragments({trade.substr(0, 40), trade.substr(40, 60), trade.substr(100)});
	const std::optional<kalshi::ws::Update<kalshi::ws::Trade>> update =
		recorder.next<kalshi::ws::Update<kalshi::ws::Trade>>();
	ASSERT_TRUE(update.has_value());
	EXPECT_EQ(update->subscription, trades.id);
	EXPECT_EQ(update->msg.market_ticker, "KXA");

	// Two fragments whose combined size exceeds max_message_bytes must fail.
	server.send_fragments({std::string(150, 'a'), std::string(150, 'b')});
	const std::optional<kalshi::WsError> err = recorder.next_error();
	ASSERT_TRUE(err.has_value());
	EXPECT_TRUE(has(err->message, "max_message_bytes")) << err->message;
	ws.disconnect();
}
