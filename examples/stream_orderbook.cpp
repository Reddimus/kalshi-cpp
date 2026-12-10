// Keeps a local order book for each market from snapshots and deltas, and
// prints the best yes and no bids as they change. Ctrl+C stops it.
//
//   make run-stream_orderbook ARGS="MARKET_TICKER [MARKET_TICKER...]"
//
// When a delta goes missing, the client reports the gap to on_error and asks
// for fresh snapshots, which replace the books below. After a reconnect it
// resubscribes, and the server sends snapshots again.

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>

#include "common.hpp"
#include "orderbook.hpp"

namespace {

static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> running{true};

extern "C" void stop(int /*signal*/) noexcept {
	running.store(false, std::memory_order_relaxed);
}

constexpr int kMaxResyncRetries = 3;

using example::Book;
using example::Levels;

std::string best(const Levels& levels) {
	if (levels.empty()) {
		return "none";
	}
	const std::pair<const std::int64_t, std::int64_t>& top = *levels.rbegin();
	std::array<char, 48> text{};
	std::snprintf(text.data(), text.size(), "%.4f x %.2f", static_cast<double>(top.first) / 1e4,
				  static_cast<double>(top.second) / 1e2);
	return text.data();
}

/// Prints a market's best bids when they differ from the last ones printed for it.
void show(std::unordered_map<std::string, std::string>& shown, std::string_view ticker,
		  const Book& book) {
	std::string line = "yes bid " + best(book.yes) + "  |  no bid " + best(book.no);
	std::string& last = shown[std::string(ticker)];
	if (line != last) {
		std::cout << ticker << "  " << line << '\n';
		last = std::move(line);
	}
}

} // namespace

int main(int argc, char** argv) {
	if (argc < 2) {
		std::cerr << "Usage: example_stream_orderbook MARKET_TICKER [MARKET_TICKER...]\n";
		return 1;
	}
	std::optional<kalshi::Signer> signer = example::signer();
	if (!signer) {
		return 1;
	}

	example::Orderbooks books; // touched only on the client's network thread
	std::unordered_map<std::string, int> resync_retries; // also service thread only
	std::unordered_map<std::string, std::string> shown;	 // also service thread only
	kalshi::ws::Subscription subscription;
	kalshi::WebSocketClient ws(std::move(*signer),
							   kalshi::WsConfig::for_environment(example::environment()));
	ws.on_message([&books, &resync_retries, &shown, &ws,
				   &subscription](const kalshi::WsMessage& message) {
		if (const kalshi::ws::Subscribed* subscribed =
				std::get_if<kalshi::ws::Subscribed>(&message);
			subscribed != nullptr && subscribed->subscription == subscription) {
			books.clear();
			resync_retries.clear();
			shown.clear();
			return;
		}
		const example::Orderbooks::Change change = books.consume(message);
		if (change.needs_snapshot) {
			const int attempt = ++resync_retries[change.ticker];
			if (attempt > kMaxResyncRetries) {
				std::cerr << "Giving up resyncing " << change.ticker << " after "
						  << kMaxResyncRetries << " consecutive invalid snapshots\n";
				return;
			}
			std::cerr << "Invalid orderbook; requesting a snapshot for " << change.ticker << '\n';
			if (const kalshi::Result<void> requested =
					ws.request_snapshot(subscription, {std::string(change.ticker)});
				!requested) {
				std::cerr << "Snapshot request failed: " << requested.error().message << '\n';
			}
		} else if (change.book) {
			resync_retries.erase(change.ticker);
			show(shown, change.ticker, *change.book);
		}
	});
	ws.on_error([&books, &resync_retries, &subscription](const kalshi::WsError& error) {
		std::cerr << "error: " << error.message << '\n';
		if (example::invalidates_books(error, subscription)) {
			books.clear();
			resync_retries.clear();
		}
	});
	ws.on_state_change([](kalshi::WsState state) {
		std::cerr << "connection: " << kalshi::to_string(state) << '\n';
	});

	// Subscriptions made before connect() are sent once the connection is up.
	kalshi::ws::SubscribeParams params;
	params.market_tickers.assign(argv + 1, argv + argc);
	const kalshi::Result<kalshi::ws::Subscription> book =
		ws.subscribe(kalshi::ws::Channel::OrderbookDelta, std::move(params));
	if (!book)
		return example::fail(book.error());
	subscription = *book;
	if (const kalshi::Result<void> connected = ws.connect(); !connected) {
		return example::fail(connected.error());
	}

	std::signal(SIGINT, stop);
	while (running.load(std::memory_order_relaxed)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	ws.disconnect();
	return 0;
}
