// Coarse throughput guard for request serialization and WebSocket parsing.
// It fails only on order-of-magnitude regressions, so normal CI timing noise
// passes; use benchmarks/ for real measurements.

#include "kalshi/websocket.hpp"

#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "frames.hpp"
#include "support.hpp"

namespace {

kalshi::BatchCreateOrdersV2Request make_payload() {
	kalshi::BatchCreateOrdersV2Request payload;
	payload.orders.reserve(50);
	for (int i = 0; i < 50; ++i) {
		kalshi::CreateOrderV2Request o;
		o.ticker = "KXHIGHDEN-26MAY11-T" + std::to_string(50 + i);
		o.side = i % 2 == 0 ? kalshi::BookSide::Bid : kalshi::BookSide::Ask;
		o.count = std::to_string(1 + (i % 10)) + ".00";
		o.price = "0." + std::to_string(30 + (i % 40)) + "00";
		o.time_in_force = kalshi::TimeInForce::GoodTillCanceled;
		o.self_trade_prevention_type = kalshi::SelfTradePreventionType::TakerAtCross;
		if (i % 3 == 0) {
			o.client_order_id = "client-" + std::to_string(i);
		}
		if (i % 5 == 0) {
			o.expiration_time = 1788000000 + i;
		}
		payload.orders.push_back(std::move(o));
	}
	return payload;
}

} // namespace

int main(int argc, char** argv) {
	// Instrumented builds still check results, but their timings mean nothing.
	const bool check_timing = !(argc > 1 && std::string_view{argv[1]} == "--no-timing");
	const kalshi::BatchCreateOrdersV2Request payload = make_payload();
	const int kIterations = check_timing ? 1000 : 10;

	// Warmup — let the allocator and CPU settle.
	volatile std::size_t warm_sink = 0;
	for (int i = 0; i < 50; ++i) {
		const std::string warm = kalshi::detail::encode(payload);
		warm_sink = warm_sink + warm.size();
	}

	volatile std::size_t glaze_checksum = 0;
	const std::chrono::steady_clock::time_point glaze_start = std::chrono::steady_clock::now();
	for (int i = 0; i < kIterations; ++i) {
		const std::string out = kalshi::detail::encode(payload);
		glaze_checksum = glaze_checksum + out.size();
	}
	const std::chrono::nanoseconds glaze_total = std::chrono::steady_clock::now() - glaze_start;

	if (glaze_checksum == 0) {
		std::fprintf(stderr, "checksum is zero: encode() produced nothing\n");
		return 1;
	}

	const double glaze_ms = glaze_total.count() / 1e6;
	const double us_per_op = (glaze_total.count() / 1e3) / kIterations;
	const std::string sample = kalshi::detail::encode(payload);

	std::printf("parse_benchmark: payload=%zuB iters=%d\n", sample.size(), kIterations);
	std::printf("  glaze (serialize): %8.3f ms total  (%8.3f us/op)\n", glaze_ms, us_per_op);

	// About 100x the 4 to 6 us that encoding a 50-order batch takes, so slow
	// runners pass and only gross regressions fail.
	constexpr double kMaxUsPerOp = 500.0;
	if (check_timing && us_per_op > kMaxUsPerOp) {
		std::fprintf(stderr, "REGRESSION: %.3f us/op exceeds cap of %.0f us/op\n", us_per_op,
					 kMaxUsPerOp);
		return 1;
	}

	const std::string kTradeFrame =
		R"({"type":"trade","sid":7,"seq":1,"msg":{"trade_id":"5f0c2a91-7d3e-4b8a-a6f2-1c9e0b7d4a63","market_ticker":"KXNCAAFGAME-26SEP26NORHIL-NOR","yes_price_dollars":"0.4200","no_price_dollars":"0.5800","count_fp":"12.00","is_block_trade":false,"taker_side":"yes","taker_outcome_side":"yes","taker_book_side":"bid","ts":1788000000,"ts_ms":1788000000123}})";
	const int kParseIterations = check_timing ? 10000 : 100;
	// Warmup the WebSocket parser before measuring.
	for (int i = 0; i < 100; ++i) {
		const std::optional<kalshi::WsMessage> warm = kalshi::detail::parse_message(kTradeFrame);
		if (!warm) {
			std::fprintf(stderr, "WebSocket parser rejected the benchmark frame during warmup\n");
			return 1;
		}
		warm_sink = warm_sink + static_cast<std::size_t>(warm->index());
	}
	volatile std::int64_t parse_checksum = 0;
	const std::chrono::steady_clock::time_point parse_start = std::chrono::steady_clock::now();
	for (int i = 0; i < kParseIterations; ++i) {
		const std::optional<kalshi::WsMessage> message = kalshi::detail::parse_message(kTradeFrame);
		if (!message) {
			std::fprintf(stderr, "WebSocket parser rejected the benchmark frame\n");
			return 1;
		}
		const kalshi::ws::Update<kalshi::ws::Trade>* trade =
			std::get_if<kalshi::ws::Update<kalshi::ws::Trade>>(&*message);
		if (!trade) {
			std::fprintf(stderr, "WebSocket parser returned the wrong message type\n");
			return 1;
		}
		parse_checksum =
			parse_checksum + trade->sid + static_cast<std::int64_t>(trade->msg.count_fp.size());
	}
	const std::chrono::nanoseconds parse_total = std::chrono::steady_clock::now() - parse_start;
	if (parse_checksum == 0) {
		std::fprintf(stderr, "WebSocket parser checksum is zero\n");
		return 1;
	}
	const double parse_us_per_op = (parse_total.count() / 1e3) / kParseIterations;
	std::printf("  WebSocket (parse): %8.3f ms total  (%8.3f us/op)\n", parse_total.count() / 1e6,
				parse_us_per_op);
	constexpr double kMaxParseUsPerOp = 500.0;
	if (check_timing && parse_us_per_op > kMaxParseUsPerOp) {
		std::fprintf(stderr, "REGRESSION: %.3f us/op exceeds WebSocket cap of %.0f us/op\n",
					 parse_us_per_op, kMaxParseUsPerOp);
		return 1;
	}
	return 0;
}
