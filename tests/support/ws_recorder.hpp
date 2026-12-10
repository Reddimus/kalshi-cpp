#pragma once

#include "kalshi/websocket.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ws_test_server.hpp"

namespace kalshi::test {

/// Collects what a client delivers so the test thread can wait for it.
/// Declare it before the client, which calls into it until destroyed.
class Recorder {
public:
	void attach(WebSocketClient& ws) {
		ws.on_message([this](const WsMessage& message) { record(messages_, message); });
		ws.on_error([this](const WsError& error) { record(errors_, error); });
		ws.on_state_change([this](WsState state) { record(states_, state); });
	}

	/// Waits for the next message of type T and removes it.
	template <typename T>
	std::optional<T> next(std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
		const std::optional<WsMessage> message = take(
			messages_, [](const WsMessage& item) { return std::holds_alternative<T>(item); },
			timeout);
		return message ? std::optional<T>{std::get<T>(*message)} : std::nullopt;
	}

	/// Waits for the next error whose message contains `text` and removes it.
	std::optional<WsError> next_error(std::chrono::milliseconds timeout = std::chrono::seconds{5},
									  std::string_view text = {}) {
		return take(
			errors_,
			[text](const WsError& error) { return error.message.find(text) != std::string::npos; },
			timeout);
	}

	bool reached(WsState state, std::chrono::milliseconds timeout = std::chrono::seconds{10}) {
		std::unique_lock lock(mutex_);
		return changed_.wait_for(lock, timeout, [&] {
			return std::find(states_.begin(), states_.end(), state) != states_.end();
		});
	}

	/// Sends a frame the client reports as an error and waits for that report.
	/// The client handles a connection's frames in order, so every callback for
	/// a frame sent earlier has run by then.
	bool fence(WsTestServer& server) {
		server.send(R"({"type":"error","msg":{"code":1,"msg":"fence"}})");
		return next_error(std::chrono::seconds{5}, "fence").has_value();
	}

	void forget_states() {
		const std::lock_guard lock(mutex_);
		states_.clear();
	}

	std::vector<WsState> states_snapshot() const {
		const std::lock_guard lock(mutex_);
		return states_;
	}

private:
	template <typename Item>
	void record(std::vector<Item>& items, const Item& item) {
		const std::lock_guard lock(mutex_);
		items.push_back(item);
		changed_.notify_all();
	}

	template <typename Item, typename Match>
	std::optional<Item> take(std::vector<Item>& items, Match match,
							 std::chrono::milliseconds timeout) {
		std::unique_lock lock(mutex_);
		typename std::vector<Item>::iterator found;
		const bool seen = changed_.wait_for(lock, timeout, [&] {
			found = std::find_if(items.begin(), items.end(), match);
			return found != items.end();
		});
		if (!seen) {
			return std::nullopt;
		}
		Item item = std::move(*found);
		items.erase(found);
		return item;
	}

	mutable std::mutex mutex_;
	std::condition_variable changed_;
	std::vector<WsMessage> messages_;
	std::vector<WsError> errors_;
	std::vector<WsState> states_;
};

} // namespace kalshi::test
