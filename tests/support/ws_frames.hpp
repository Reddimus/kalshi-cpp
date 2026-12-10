#pragma once

// Frames shared by the WebSocket tests.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace kalshi::test {

/// The command ID in a frame the client sent, or -1 if it has none.
inline std::int64_t id_of(std::string_view command) {
	const std::size_t start = command.find(R"("id":)");
	return start == std::string_view::npos ? -1
										   : std::stoll(std::string(command.substr(start + 5)));
}

/// The server's confirmation of subscribe command `id`.
inline std::string subscribed(std::int64_t id, std::string_view channel, std::int64_t sid) {
	return R"({"id":)" + std::to_string(id) + R"(,"type":"subscribed","msg":{"channel":")" +
		   std::string(channel) + R"(","sid":)" + std::to_string(sid) + "}}";
}

/// An orderbook_delta data frame for market KXA.
inline std::string delta_frame(std::int64_t sid, std::int64_t seq) {
	return R"({"type":"orderbook_delta","sid":)" + std::to_string(sid) + R"(,"seq":)" +
		   std::to_string(seq) +
		   R"(,"msg":{"market_ticker":"KXA","market_id":"m","price_dollars":"0.5000","delta_fp":"1.00","side":"yes","ts_ms":1}})";
}

} // namespace kalshi::test
