// Frame parsing beyond the spec's examples: control frames, message types that
// share a `type`, and values the spec does not promise.

#include "kalshi/websocket.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "frames.hpp"
#include "wire.hpp"

namespace {

template <typename T>
const T* as(const kalshi::detail::Frame& frame) {
	const kalshi::WsMessage* message = std::get_if<kalshi::WsMessage>(&frame);
	return message == nullptr ? nullptr : std::get_if<T>(message);
}

} // namespace

TEST(WsFrames, ControlFramesParse) {
	const kalshi::detail::Frame subscribed = kalshi::detail::parse_frame(
		R"({"id":1,"type":"subscribed","msg":{"channel":"orderbook_delta","sid":7}})");
	const kalshi::detail::SubscribedFrame* ack =
		std::get_if<kalshi::detail::SubscribedFrame>(&subscribed);
	ASSERT_NE(ack, nullptr);
	EXPECT_EQ(ack->id, 1);
	EXPECT_EQ(ack->channel, "orderbook_delta");
	EXPECT_EQ(ack->sid, 7);

	const kalshi::detail::Frame unsubscribed =
		kalshi::detail::parse_frame(R"({"id":102,"sid":2,"seq":7,"type":"unsubscribed"})");
	ASSERT_TRUE(std::holds_alternative<kalshi::detail::UnsubscribedFrame>(unsubscribed));
	EXPECT_EQ(std::get<kalshi::detail::UnsubscribedFrame>(unsubscribed).sid, 2);

	const kalshi::detail::Frame error = kalshi::detail::parse_frame(
		R"({"id":123,"type":"error","msg":{"code":7,"msg":"Unknown subscription ID"}})");
	const kalshi::detail::ErrorFrame* failure = std::get_if<kalshi::detail::ErrorFrame>(&error);
	ASSERT_NE(failure, nullptr);
	EXPECT_EQ(failure->code, 7);
	EXPECT_EQ(failure->message, "Unknown subscription ID");
}

TEST(WsFrames, OkRepliesKeepTheirPayloadForTheCommandThatAskedForIt) {
	const kalshi::detail::Frame update = kalshi::detail::parse_frame(
		R"({"id":123,"sid":456,"seq":222,"type":"ok","msg":{"market_tickers":["A","B"]}})");
	const kalshi::detail::OkFrame* ok = std::get_if<kalshi::detail::OkFrame>(&update);
	ASSERT_NE(ok, nullptr);
	EXPECT_EQ(kalshi::detail::parse_updated_fields(ok->msg).updated.market_tickers,
			  (std::vector<std::string>{"A", "B"}));

	const kalshi::detail::Frame list = kalshi::detail::parse_frame(
		R"({"id":3,"type":"ok","msg":[{"channel":"orderbook_delta","sid":1},{"channel":"ticker","sid":2}]})");
	const std::optional<std::vector<kalshi::ws::ListedSubscription>> subscriptions =
		kalshi::detail::parse_subscription_list(std::get<kalshi::detail::OkFrame>(list).msg);
	ASSERT_TRUE(subscriptions.has_value());
	ASSERT_EQ(subscriptions->size(), 2U);
	EXPECT_EQ((*subscriptions)[1].channel, "ticker");
	EXPECT_EQ((*subscriptions)[1].sid, 2);
}

TEST(WsFrames, UnknownTypesAreIgnoredAndMalformedOnesFlagged) {
	EXPECT_TRUE(std::holds_alternative<std::monostate>(
		kalshi::detail::parse_frame(R"({"type":"brand_new","sid":1,"msg":{}})")));
	EXPECT_TRUE(std::holds_alternative<std::monostate>(kalshi::detail::parse_frame("not json")));
	EXPECT_TRUE(std::holds_alternative<std::monostate>(kalshi::detail::parse_frame("")));
	const kalshi::detail::Frame malformed =
		kalshi::detail::parse_frame(R"({"type":"trade","sid":"not a number"})");
	ASSERT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(malformed));
	EXPECT_EQ(std::get<kalshi::detail::MalformedFrame>(malformed).type, "trade");
}

TEST(WsFrames, LifecycleFramesAreToldApartByEventType) {
	const kalshi::detail::Frame metadata = kalshi::detail::parse_frame(
		R"({"type":"market_lifecycle_v2","sid":1,"seq":4,"msg":{"event_type":"metadata_updated","market_ticker":"KXA","floor_strike":70.5,"yes_sub_title":"70.5 or above"}})");
	const kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated>* updated =
		as<kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated>>(metadata);
	ASSERT_NE(updated, nullptr);
	EXPECT_EQ(updated->msg.floor_strike, 70.5);
	EXPECT_EQ(updated->msg.yes_sub_title, "70.5 or above");

	const kalshi::detail::Frame settled = kalshi::detail::parse_frame(
		R"({"type":"market_lifecycle_v2","sid":1,"seq":5,"msg":{"event_type":"settled","market_ticker":"KXA","settled_ts":1700000000,"result":"yes"}})");
	const kalshi::ws::Update<kalshi::ws::MarketLifecycleV2>* lifecycle =
		as<kalshi::ws::Update<kalshi::ws::MarketLifecycleV2>>(settled);
	ASSERT_NE(lifecycle, nullptr);
	EXPECT_EQ(lifecycle->msg.event_type, kalshi::ws::MarketLifecycleV2EventType::Settled);
	EXPECT_EQ(lifecycle->seq, 5);
}

TEST(WsFrames, EnumValuesTheSpecAddsLaterReadAsUnknown) {
	const kalshi::detail::Frame fill = kalshi::detail::parse_frame(
		R"({"type":"fill","sid":13,"msg":{"trade_id":"t","side":"maybe","action":"sell_to_close","book_side":"ask"}})");
	const kalshi::ws::Update<kalshi::ws::Fill>* update =
		as<kalshi::ws::Update<kalshi::ws::Fill>>(fill);
	ASSERT_NE(update, nullptr);
	EXPECT_EQ(update->msg.side, kalshi::Side::Unknown);
	EXPECT_EQ(update->msg.action, kalshi::ws::OrderAction::SellToClose);
	EXPECT_EQ(update->msg.book_side, kalshi::BookSide::Ask);

	const kalshi::detail::Frame order = kalshi::detail::parse_frame(
		R"({"type":"user_order","sid":22,"msg":{"order_id":"o","status":"unknown"}})");
	const kalshi::ws::Update<kalshi::ws::UserOrder>* user_order =
		as<kalshi::ws::Update<kalshi::ws::UserOrder>>(order);
	ASSERT_NE(user_order, nullptr);
	EXPECT_EQ(user_order->msg.status, kalshi::OrderStatus::Unknown);
}

TEST(WsFrames, CombosKeepHowManyLegsMayMiss) {
	const kalshi::detail::Frame combo_frame = kalshi::detail::parse_frame(
		R"({"type":"rfq_created","sid":3,"seq":1,"msg":{"id":"r1","mve_collection_ticker":"KXMVE","allowed_leg_misses":2}})");
	const kalshi::ws::Update<kalshi::ws::RfqCreated>* combo =
		as<kalshi::ws::Update<kalshi::ws::RfqCreated>>(combo_frame);
	ASSERT_NE(combo, nullptr);
	EXPECT_EQ(combo->msg.allowed_leg_misses, 2);

	// Without the field, a combo's rule is unknown, not standard.
	const kalshi::detail::Frame unknown_frame = kalshi::detail::parse_frame(
		R"({"type":"rfq_created","sid":3,"seq":2,"msg":{"id":"r2","mve_collection_ticker":"KXMVE"}})");
	const kalshi::ws::Update<kalshi::ws::RfqCreated>* unknown =
		as<kalshi::ws::Update<kalshi::ws::RfqCreated>>(unknown_frame);
	ASSERT_NE(unknown, nullptr);
	EXPECT_EQ(unknown->msg.allowed_leg_misses, std::nullopt);

	const kalshi::detail::Frame batch_frame = kalshi::detail::parse_frame(
		R"({"type":"rfq_batch_created","sid":3,"seq":3,"msg":{"id":"b1","allowed_leg_misses":0}})");
	const kalshi::ws::Update<kalshi::ws::RfqBatchCreated>* batch =
		as<kalshi::ws::Update<kalshi::ws::RfqBatchCreated>>(batch_frame);
	ASSERT_NE(batch, nullptr);
	EXPECT_EQ(batch->msg.allowed_leg_misses, 0);
}

TEST(WsFrames, NullsForNonNullableFieldsReadAsEmpty) {
	const kalshi::detail::Frame trade = kalshi::detail::parse_frame(
		R"({"type":"trade","sid":11,"seq":2,"msg":{"trade_id":null,"market_ticker":"KXA","count_fp":"1.00"}})");
	const kalshi::ws::Update<kalshi::ws::Trade>* update =
		as<kalshi::ws::Update<kalshi::ws::Trade>>(trade);
	ASSERT_NE(update, nullptr);
	EXPECT_TRUE(update->msg.trade_id.empty());
	EXPECT_EQ(update->msg.market_ticker, "KXA");
}

TEST(WsFrames, MalformedJsonIsNotRepairedByNullFallback) {
	for (
		const std::string& body :
		{std::string{R"({"type":"trade","sid":1,"seq":1,"msg":{"market_ticker":"A"}} trailing)"},
		 std::string{
			 R"({"type":"trade","sid":1,"seq":1,"msg":{"trade_id":null,,"market_ticker":"A"}})"}}) {
		EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(
			kalshi::detail::parse_frame(body)))
			<< body;
	}
}

TEST(WsFrames, OrderbookLevelsArePriceAndCountPairs) {
	const kalshi::detail::Frame snapshot = kalshi::detail::parse_frame(
		R"({"type":"orderbook_snapshot","sid":2,"seq":1,"msg":{"market_ticker":"KXA","market_id":"m","yes_dollars_fp":[["0.4500","10.00"],["0.4400","3.00"]]}})");
	const kalshi::ws::Update<kalshi::ws::OrderbookSnapshot>* update =
		as<kalshi::ws::Update<kalshi::ws::OrderbookSnapshot>>(snapshot);
	ASSERT_NE(update, nullptr);
	ASSERT_TRUE(update->msg.yes_dollars_fp.has_value());
	ASSERT_EQ(update->msg.yes_dollars_fp->size(), 2U);
	EXPECT_EQ((*update->msg.yes_dollars_fp)[0][0], "0.4500");
	EXPECT_EQ((*update->msg.yes_dollars_fp)[1][1], "3.00");
	EXPECT_FALSE(update->msg.no_dollars_fp.has_value());
}

TEST(WsFrames, ControlFramesKeepServerTimestamps) {
	const kalshi::detail::Frame subscribed = kalshi::detail::parse_frame(
		R"({"type":"subscribed","sending_ts_ms":1234,"msg":{"channel":"trade","sid":1}})");
	ASSERT_TRUE(std::holds_alternative<kalshi::detail::SubscribedFrame>(subscribed));
	EXPECT_EQ(std::get<kalshi::detail::SubscribedFrame>(subscribed).sending_ts_ms, 1234);
	const kalshi::detail::Frame ok =
		kalshi::detail::parse_frame(R"({"type":"ok","sending_ts_ms":1235,"msg":{}})");
	ASSERT_TRUE(std::holds_alternative<kalshi::detail::OkFrame>(ok));
	EXPECT_EQ(std::get<kalshi::detail::OkFrame>(ok).sending_ts_ms, 1235);
	const kalshi::detail::Frame error = kalshi::detail::parse_frame(
		R"({"type":"error","sending_ts_ms":1236,"msg":{"code":1,"msg":"failure"}})");
	ASSERT_TRUE(std::holds_alternative<kalshi::detail::ErrorFrame>(error));
	EXPECT_EQ(std::get<kalshi::detail::ErrorFrame>(error).sending_ts_ms, 1236);
	const kalshi::detail::Frame unsubscribed = kalshi::detail::parse_frame(
		R"({"type":"unsubscribed","sending_ts_ms":1237,"sid":1,"seq":1})");
	ASSERT_TRUE(std::holds_alternative<kalshi::detail::UnsubscribedFrame>(unsubscribed));
	EXPECT_EQ(std::get<kalshi::detail::UnsubscribedFrame>(unsubscribed).sending_ts_ms, 1237);
}

TEST(WsFrames, ControlFramesMissingRequiredMembersAreMalformed) {
	struct Case {
		std::string_view type;
		std::string_view json;
	};
	for (const Case& test : {
			 Case{"subscribed", R"({"type":"subscribed","id":1})"},
			 Case{"subscribed", R"({"type":"subscribed","id":1,"msg":{}})"},
			 Case{"subscribed", R"({"type":"subscribed","id":1,"msg":{"channel":"ticker"}})"},
			 Case{"subscribed", R"({"type":"subscribed","id":1,"msg":{"sid":4}})"},
			 Case{"subscribed", R"({"type":"subscribed","id":1,"msg":null})"},
			 Case{"subscribed",
				  R"({"type":"subscribed","id":1,"msg":{"channel":"ticker","sid":null}})"},
			 Case{"subscribed", R"({"type":"subscribed","id":1,"sid":4,"channel":"ticker"})"},
			 Case{"unsubscribed", R"({"type":"unsubscribed","id":1})"},
			 Case{"unsubscribed", R"({"type":"unsubscribed","id":1,"seq":3})"},
			 Case{"unsubscribed", R"({"type":"unsubscribed","id":1,"sid":null,"seq":3})"},
			 Case{"error", R"({"type":"error","id":1})"},
			 Case{"error", R"({"type":"error","id":1,"msg":{}})"},
			 Case{"error", R"({"type":"error","id":1,"msg":{"msg":"x"}})"},
			 Case{"error", R"({"type":"error","id":1,"msg":{"code":5}})"},
			 Case{"error", R"({"type":"error","id":1,"code":5,"msg":"x"})"},
		 }) {
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{test.json});
		const kalshi::detail::MalformedFrame* malformed =
			std::get_if<kalshi::detail::MalformedFrame>(&frame);
		ASSERT_NE(malformed, nullptr) << test.json;
		EXPECT_EQ(malformed->type, test.type) << test.json;
	}
}

TEST(WsFrames, ControlFramesRejectSidsBelowOne) {
	// Kalshi's subscription IDs start at 1; the registry uses 0 for "not confirmed".
	for (const std::string_view json : {
			 std::string_view{R"({"type":"subscribed","id":1,"msg":{"channel":"ticker","sid":0}})"},
			 std::string_view{
				 R"({"type":"subscribed","id":1,"msg":{"channel":"ticker","sid":-1}})"},
			 std::string_view{R"({"type":"unsubscribed","id":1,"sid":0,"seq":1})"},
			 std::string_view{R"({"type":"unsubscribed","id":1,"sid":-7,"seq":1})"},
			 std::string_view{R"({"type":"ok","id":1,"sid":0,"seq":1,"msg":{}})"},
			 std::string_view{R"({"type":"error","id":1,"sid":0,"msg":{"code":7,"msg":"x"}})"},
		 }) {
		EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(
			kalshi::detail::parse_frame(std::string{json})))
			<< json;
	}
}

TEST(WsFrames, ControlFramesKeepTheirOptionalMembersOptional) {
	// A server-initiated unsubscribe has no command id.
	const kalshi::detail::Frame unsubscribed =
		kalshi::detail::parse_frame(R"({"type":"unsubscribed","sid":2,"seq":7})");
	const kalshi::detail::UnsubscribedFrame* ended =
		std::get_if<kalshi::detail::UnsubscribedFrame>(&unsubscribed);
	ASSERT_NE(ended, nullptr);
	EXPECT_FALSE(ended->id.has_value());
	EXPECT_EQ(ended->sid, 2);
	EXPECT_EQ(ended->seq, 7);

	// The spec lists `seq` as required, but nothing reads it, so a confirmation
	// without one still ends its subscription.
	const kalshi::detail::Frame unsequenced =
		kalshi::detail::parse_frame(R"({"type":"unsubscribed","id":1,"sid":2})");
	const kalshi::detail::UnsubscribedFrame* confirmed =
		std::get_if<kalshi::detail::UnsubscribedFrame>(&unsequenced);
	ASSERT_NE(confirmed, nullptr);
	EXPECT_EQ(confirmed->id, 1);
	EXPECT_EQ(confirmed->sid, 2);
	EXPECT_FALSE(confirmed->seq.has_value());

	// An error needs no id, sid, or seq, and members this SDK does not model are skipped.
	const kalshi::detail::Frame error = kalshi::detail::parse_frame(
		R"({"type":"error","msg":{"code":10,"msg":"Channel error","market_ticker":"KXA"},"new":1})");
	const kalshi::detail::ErrorFrame* failure = std::get_if<kalshi::detail::ErrorFrame>(&error);
	ASSERT_NE(failure, nullptr);
	EXPECT_FALSE(failure->id.has_value());
	EXPECT_FALSE(failure->sid.has_value());
	EXPECT_EQ(failure->code, 10);

	// The spec requires nothing but `type` in an `ok`; no payload is invented for it.
	const kalshi::detail::Frame bare = kalshi::detail::parse_frame(R"({"type":"ok","id":4})");
	const kalshi::detail::OkFrame* ok = std::get_if<kalshi::detail::OkFrame>(&bare);
	ASSERT_NE(ok, nullptr);
	EXPECT_EQ(ok->id, 4);
	EXPECT_TRUE(ok->msg.empty());
	EXPECT_TRUE(kalshi::detail::parse_updated_fields(ok->msg).updated.market_tickers.empty());
}

TEST(WsFrames, SubscriptionListsRejectEntriesMissingRequiredMembers) {
	EXPECT_TRUE(kalshi::detail::parse_subscription_list("[]").has_value());
	for (const std::string_view msg :
		 {std::string_view{}, std::string_view{"{}"}, std::string_view{"null"},
		  std::string_view{R"([{"channel":"ticker"}])"}, std::string_view{R"([{"sid":2}])"},
		  std::string_view{R"([{"channel":"ticker","sid":0}])"},
		  std::string_view{R"([{"channel":"ticker","sid":2},{"channel":"fill","sid":-3}])"},
		  std::string_view{R"([{"channel":"","sid":2}])"}}) {
		EXPECT_FALSE(kalshi::detail::parse_subscription_list(std::string{msg}).has_value()) << msg;
	}
}

// A confirmation's sid sits in `msg`, and its `id` names the subscribe it answers.
TEST(WsFrames, MalformedConfirmationsKeepTheirSidAndCommandId) {
	struct Case {
		std::string_view json;
		std::optional<std::int64_t> sid;
		std::optional<std::int64_t> id;
	};
	for (const Case& test : {
			 Case{R"({"type":"subscribed","id":2,"msg":{"sid":5}})", 5, 2},
			 Case{R"({"type":"subscribed","msg":{"channel":7,"sid":5},"id":2})", 5, 2},
			 Case{R"({"type":"subscribed","id":2,"msg":{"channel":"ticker","sid":0}})", {}, 2},
			 Case{R"({"type":"subscribed","id":2,"msg":{"channel":"ticker","sid":-3}})", {}, 2},
			 // Only `msg.sid` is the confirmation's sid.
			 Case{R"({"type":"subscribed","id":2,"sid":9,"msg":{"channel":"ticker"}})", {}, 2},
			 Case{R"({"type":"subscribed","id":0,"msg":{"sid":5}})", 5, {}},
		 }) {
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{test.json});
		const kalshi::detail::MalformedFrame* malformed =
			std::get_if<kalshi::detail::MalformedFrame>(&frame);
		ASSERT_NE(malformed, nullptr) << test.json;
		EXPECT_EQ(malformed->type, "subscribed") << test.json;
		EXPECT_EQ(malformed->sid, test.sid) << test.json;
		EXPECT_EQ(malformed->seq, std::nullopt) << test.json;
		EXPECT_EQ(malformed->id, test.id) << test.json;
	}
}

TEST(WsFrames, NumericSubscriptionIntervalsStayJsonNumbers) {
	kalshi::ws::SubscribeParams params;
	params.update_interval_ms = kalshi::ws::UpdateIntervalMs::V100;
	std::string json;
	ASSERT_FALSE(glz::write_json(
		kalshi::detail::to_wire({kalshi::ws::Channel::OrderbookDelta}, params), json));
	EXPECT_NE(json.find("\"update_interval_ms\":100"), std::string::npos) << json;
	kalshi::ws::UpdateIntervalMs interval{};
	EXPECT_FALSE(glz::read_json(interval, "1000"));
	EXPECT_EQ(interval, kalshi::ws::UpdateIntervalMs::V1000);
	EXPECT_FALSE(glz::read_json(interval, "123"));
	EXPECT_EQ(interval, kalshi::ws::UpdateIntervalMs::Unknown);
	EXPECT_TRUE(glz::read_json(interval, "\"100\""));
}

TEST(WsFrames, DataFramesRequirePositiveSidAndObjectMsg) {
	for (const std::string_view json : {
			 std::string_view{R"({"type":"ticker"})"},
			 std::string_view{R"({"type":"ticker","sid":5})"},
			 std::string_view{R"({"type":"ticker","msg":{"market_ticker":"KXA"}})"},
			 std::string_view{R"({"type":"ticker","sid":0,"msg":{"market_ticker":"KXA"}})"},
			 std::string_view{R"({"type":"ticker","sid":-3,"msg":{"market_ticker":"KXA"}})"},
			 std::string_view{R"({"type":"ticker","sid":5,"msg":null})"},
			 std::string_view{R"({"type":"ticker","sid":5,"msg":[]})"},
			 std::string_view{R"({"type":"trade","sid":11,"seq":2,"msg":null})"},
			 std::string_view{R"({"type":"orderbook_snapshot","sid":2,"seq":1})"},
		 }) {
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{json});
		EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(frame)) << json;
	}
}

TEST(WsFrames, MalformedDataFramesPreserveEnvelopeSidAndSeq) {
	const kalshi::detail::Frame snapshot = kalshi::detail::parse_frame(
		R"({"type":"orderbook_snapshot","sid":3,"seq":1,"msg":{"market_ticker":"KXA","market_id":"m","yes_dollars_fp":[["0.4500",null]]}})");
	const kalshi::detail::MalformedFrame* malformed =
		std::get_if<kalshi::detail::MalformedFrame>(&snapshot);
	ASSERT_NE(malformed, nullptr);
	EXPECT_EQ(malformed->type, "orderbook_snapshot");
	EXPECT_EQ(malformed->sid, 3);
	EXPECT_EQ(malformed->seq, 1);

	const kalshi::detail::Frame bad_sid =
		kalshi::detail::parse_frame(R"({"type":"ticker","sid":0,"msg":{}})");
	const kalshi::detail::MalformedFrame* zero_sid =
		std::get_if<kalshi::detail::MalformedFrame>(&bad_sid);
	ASSERT_NE(zero_sid, nullptr);
	EXPECT_FALSE(zero_sid->sid.has_value());
}

TEST(WsFrames, DataFramesRequireNonEmptyMsgObject) {
	for (
		const std::string_view json : {
			std::string_view{R"({"type":"ticker","sid":5,"msg":{}})"},
			std::string_view{R"({"type":"ticker","sid":5,"msg":{   }})"},
			std::string_view{R"({"type":"ticker","sid":5,"msg":{"market_ticker":null}})"},
			std::string_view{R"({"type":"ticker","sid":5,"msg":{"unknown":null}})"},
			std::string_view{R"({"type":"trade","sid":11,"seq":2,"msg":{}})"},
			std::string_view{R"({"type":"trade","sid":11,"seq":2,"msg":{"trade_id":null}})"},
			std::string_view{R"({"type":"orderbook_snapshot","sid":2,"seq":1,"msg":{}})"},
			std::string_view{
				R"({"type":"orderbook_snapshot","sid":3,"seq":2,"msg":{"yes_dollars_fp":null}})"},
			std::string_view{
				R"({"type":"orderbook_snapshot","sid":3,"seq":2,"msg":{"yes_dollars_fp":null,"no_dollars_fp":null}})"},
			std::string_view{R"({"type":"fill","sid":13,"msg":{}})"},
			std::string_view{R"({"type":"market_lifecycle_v2","sid":1,"seq":1,"msg":{}})"},
			std::string_view{
				R"({"type":"market_lifecycle_v2","sid":1,"seq":1,"msg":{"market_ticker":null}})"},
		}) {
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{json});
		EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(frame)) << json;
	}

	const kalshi::detail::Frame delta =
		kalshi::detail::parse_frame(R"({"type":"orderbook_delta","sid":3,"seq":4,"msg":{}})");
	const kalshi::detail::MalformedFrame* malformed =
		std::get_if<kalshi::detail::MalformedFrame>(&delta);
	ASSERT_NE(malformed, nullptr);
	EXPECT_EQ(malformed->type, "orderbook_delta");
	EXPECT_EQ(malformed->sid, 3);
	EXPECT_EQ(malformed->seq, 4);
}

TEST(WsFrames, SequencedDataFramesRequirePositiveSeq) {
	for (const std::string_view json : {
			 std::string_view{R"({"type":"trade","sid":11,"msg":{"market_ticker":"KXA"}})"},
			 std::string_view{
				 R"({"type":"trade","sid":11,"seq":null,"msg":{"market_ticker":"KXA"}})"},
			 std::string_view{R"({"type":"trade","sid":11,"seq":0,"msg":{"market_ticker":"KXA"}})"},
			 std::string_view{
				 R"({"type":"trade","sid":11,"seq":-1,"msg":{"market_ticker":"KXA"}})"},
			 std::string_view{
				 R"({"type":"orderbook_snapshot","sid":2,"msg":{"market_ticker":"KXA"}})"},
			 std::string_view{
				 R"({"type":"orderbook_delta","sid":3,"seq":0,"msg":{"market_ticker":"KXA"}})"},
			 std::string_view{
				 R"({"type":"market_lifecycle_v2","sid":1,"msg":{"market_ticker":"KXA"}})"},
		 }) {
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{json});
		EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(frame)) << json;
	}

	// Non-positive seq on a malformed frame must not be forwarded to check_seq.
	const kalshi::detail::Frame zero_seq = kalshi::detail::parse_frame(
		R"({"type":"trade","sid":11,"seq":0,"msg":{"market_ticker":"KXA"}})");
	const kalshi::detail::MalformedFrame* malformed =
		std::get_if<kalshi::detail::MalformedFrame>(&zero_seq);
	ASSERT_NE(malformed, nullptr);
	EXPECT_EQ(malformed->sid, 11);
	EXPECT_FALSE(malformed->seq.has_value());

	// Channels without `seq` in their envelope contract remain accepted without it.
	EXPECT_TRUE(as<kalshi::ws::Update<kalshi::ws::Ticker>>(
		kalshi::detail::parse_frame(R"({"type":"ticker","sid":5,"msg":{"market_ticker":"KXA"}})")));
	EXPECT_TRUE(as<kalshi::ws::Update<kalshi::ws::Fill>>(
		kalshi::detail::parse_frame(R"({"type":"fill","sid":13,"msg":{"trade_id":"t"}})")));
}

TEST(WsFrames, UnknownOnlyNestedNullAndDiscriminatorOnlyMsgsAreRejected) {
	for (
		const std::string_view json : {
			std::string_view{R"({"type":"ticker","sid":5,"msg":{"zzz":1}})"},
			std::string_view{R"({"type":"ticker","sid":5,"msg":{"a":{}}})"},
			std::string_view{R"({"type":"ticker","sid":5,"msg":{"a":[]}})"},
			std::string_view{
				R"({"type":"ticker","sid":5,"msg":{"market_ticker":null,"unknown":1}})"},
			std::string_view{R"({"type":"orderbook_delta","sid":3,"seq":4,"msg":{"extra":"x"}})"},
			std::string_view{
				R"({"type":"cfbenchmarks_value","sid":1,"seq":1,"msg":{"avg_60s_data":{"value":null}}})"},
			std::string_view{
				R"({"type":"cfbenchmarks_value","sid":1,"seq":1,"msg":{"avg_60s_data":{}}})"},
			std::string_view{
				R"({"type":"cfbenchmarks_value","sid":1,"seq":1,"msg":{"avg_60s_data":{"value":null,"zzz":1}}})"},
			std::string_view{
				R"({"type":"market_lifecycle_v2","sid":1,"seq":4,"msg":{"additional_metadata":{"name":null}}})"},
			std::string_view{
				R"({"type":"market_lifecycle_v2","sid":1,"seq":4,"msg":{"market_ticker":null,"additional_metadata":{"name":null}}})"},
			std::string_view{
				R"({"type":"market_lifecycle_v2","sid":1,"seq":4,"msg":{"event_type":"metadata_updated"}})"},
			std::string_view{
				R"({"type":"market_lifecycle_v2","sid":1,"seq":4,"msg":{"event_type":"settled"}})"},
			std::string_view{
				R"({"type":"market_lifecycle_v2","sid":1,"seq":4,"msg":{"event_type":"settled","unknown":"x"}})"},
			std::string_view{
				R"({"type":"multivariate_market_lifecycle","sid":1,"seq":4,"msg":{"event_type":"settled"}})"},
			std::string_view{
				R"({"type":"order_group_updates","sid":1,"seq":4,"msg":{"event_type":"created"}})"},
		}) {
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{json});
		EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(frame)) << json;
	}
}

TEST(WsFrames, ExplicitDefaultKnownFieldsAndIgnoredSubscriptionKeyPass) {
	const kalshi::detail::Frame empty_book = kalshi::detail::parse_frame(
		R"({"type":"orderbook_snapshot","sid":2,"seq":1,"msg":{"yes_dollars_fp":[]}})");
	EXPECT_TRUE(as<kalshi::ws::Update<kalshi::ws::OrderbookSnapshot>>(empty_book) != nullptr);

	const kalshi::detail::Frame zero_volume = kalshi::detail::parse_frame(
		R"({"type":"ticker","sid":5,"subscription":"ignored","msg":{"dollar_volume":0}})");
	const kalshi::ws::Update<kalshi::ws::Ticker>* ticker =
		as<kalshi::ws::Update<kalshi::ws::Ticker>>(zero_volume);
	ASSERT_NE(ticker, nullptr);
	EXPECT_EQ(ticker->subscription, 0);
	EXPECT_EQ(ticker->msg.dollar_volume, 0);

	const kalshi::detail::Frame nested_zero = kalshi::detail::parse_frame(
		R"({"type":"cfbenchmarks_value","sid":1,"seq":1,"msg":{"avg_60s_data":{"value":null,"window_size":0}}})");
	EXPECT_TRUE(as<kalshi::ws::Update<kalshi::ws::CfbenchmarksValue>>(nested_zero) != nullptr);
}

// No member of any message is meaningfully empty: tickers, IDs, prices, counts,
// and timestamps all have content. An empty string is as empty as a missing one.
TEST(WsFrames, MsgsHoldingOnlyEmptyStringsAreRejected) {
	for (
		const std::string_view json : {
			std::string_view{R"({"type":"ticker","sid":5,"msg":{"market_ticker":""}})"},
			std::string_view{
				R"({"type":"ticker","sid":5,"msg":{"market_ticker":"","price_dollars":""}})"},
			std::string_view{R"({"type":"ticker","sid":5,"msg":{"market_ticker":"","unknown":1}})"},
			std::string_view{R"({"type":"trade","sid":11,"seq":2,"msg":{"trade_id":""}})"},
			std::string_view{R"({"type":"fill","sid":13,"msg":{"trade_id":""}})"},
			std::string_view{R"({"type":"fill","sid":13,"msg":{"client_order_id":""}})"},
			std::string_view{
				R"({"type":"market_lifecycle_v2","sid":1,"seq":4,"msg":{"additional_metadata":{"name":""}}})"},
			// An empty enum string reads as Unset, no more content than "".
			std::string_view{
				R"({"type":"event_lifecycle","sid":3,"seq":1,"msg":{"collateral_return_type":""}})"},
		}) {
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{json});
		EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(frame)) << json;
	}

	// Empty strings beside real content are kept as they are: Kalshi sends
	// `"subtitle":""` in every event_lifecycle frame.
	const kalshi::detail::Frame lifecycle = kalshi::detail::parse_frame(
		R"({"type":"event_lifecycle","sid":3,"seq":1,"msg":{"event_ticker":"KXE","subtitle":"","collateral_return_type":""}})");
	const kalshi::ws::Update<kalshi::ws::EventLifecycle>* event =
		as<kalshi::ws::Update<kalshi::ws::EventLifecycle>>(lifecycle);
	ASSERT_NE(event, nullptr);
	EXPECT_EQ(event->msg.event_ticker, "KXE");
	EXPECT_EQ(event->msg.subtitle, "");
	EXPECT_EQ(event->msg.collateral_return_type, kalshi::ws::CollateralReturnType::Unset);

	const kalshi::detail::Frame zero_beside_empty = kalshi::detail::parse_frame(
		R"({"type":"ticker","sid":5,"msg":{"market_ticker":"","dollar_volume":0}})");
	EXPECT_TRUE(as<kalshi::ws::Update<kalshi::ws::Ticker>>(zero_beside_empty) != nullptr);
}

// An enum value this SDK does not know reads as Unknown, the member's default,
// so on its own it carries no more content than "" does.
TEST(WsFrames, MsgsHoldingOnlyUnknownEnumValuesAreRejected) {
	for (
		const std::string_view json : {
			std::string_view{R"({"type":"trade","sid":5,"seq":1,"msg":{"taker_side":"bogus"}})"},
			std::string_view{
				R"({"type":"event_lifecycle","sid":5,"seq":1,"msg":{"collateral_return_type":"BOGUS"}})"},
			// Optional enums, with and without an Unset value.
			std::string_view{
				R"({"type":"event_fee_update","sid":5,"seq":1,"msg":{"fee_type_override":"bogus"}})"},
			std::string_view{
				R"({"type":"event_fee_update","sid":5,"seq":1,"msg":{"fee_type_override":""}})"},
			std::string_view{
				R"({"type":"quote_accepted","sid":5,"seq":1,"msg":{"accepted_side":"bogus"}})"},
			std::string_view{
				R"({"type":"quote_accepted","sid":5,"seq":1,"msg":{"accepted_side":""}})"},
			std::string_view{
				R"({"type":"user_order","sid":5,"seq":1,"msg":{"last_update_reason":"BOGUS"}})"},
			std::string_view{
				R"({"type":"user_order","sid":5,"seq":1,"msg":{"self_trade_prevention_type":"bogus"}})"},
			std::string_view{
				R"({"type":"market_lifecycle_v2","sid":5,"seq":1,"msg":{"price_level_structure":"bogus"}})"},
			std::string_view{
				R"({"type":"cover_market_lifecycle","sid":5,"seq":1,"msg":{"price_level_structure":"bogus"}})"},
			std::string_view{
				R"({"type":"multivariate_market_lifecycle","sid":5,"seq":1,"msg":{"price_level_structure":"bogus"}})"},
		}) {
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{json});
		EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(frame)) << json;
	}

	// A known value is content, and an unknown one beside real content is kept.
	const kalshi::detail::Frame known_fee = kalshi::detail::parse_frame(
		R"({"type":"event_fee_update","sid":5,"seq":1,"msg":{"fee_type_override":"flat"}})");
	const kalshi::ws::Update<kalshi::ws::EventFeeUpdate>* fee =
		as<kalshi::ws::Update<kalshi::ws::EventFeeUpdate>>(known_fee);
	ASSERT_NE(fee, nullptr);
	EXPECT_EQ(fee->msg.fee_type_override, kalshi::ws::FeeTypeOverride::Flat);

	const kalshi::detail::Frame known_side = kalshi::detail::parse_frame(
		R"({"type":"trade","sid":5,"seq":1,"msg":{"taker_side":"no"}})");
	EXPECT_TRUE(as<kalshi::ws::Update<kalshi::ws::Trade>>(known_side) != nullptr);

	const kalshi::detail::Frame known_structure = kalshi::detail::parse_frame(
		R"({"type":"market_lifecycle_v2","sid":5,"seq":1,"msg":{"price_level_structure":"linear_cent"}})");
	EXPECT_TRUE(as<kalshi::ws::Update<kalshi::ws::MarketLifecycleV2>>(known_structure) != nullptr);

	const kalshi::detail::Frame unknown_beside_content = kalshi::detail::parse_frame(
		R"({"type":"trade","sid":5,"seq":1,"msg":{"trade_id":"t","taker_side":"bogus"}})");
	const kalshi::ws::Update<kalshi::ws::Trade>* trade =
		as<kalshi::ws::Update<kalshi::ws::Trade>>(unknown_beside_content);
	ASSERT_NE(trade, nullptr);
	EXPECT_EQ(trade->msg.trade_id, "t");
	EXPECT_EQ(trade->msg.taker_side, kalshi::Side::Unknown);
}

TEST(WsFrames, EbattleDataFramesAndMatchIdsOkRepliesParse) {
	const kalshi::detail::Frame score = kalshi::detail::parse_frame(
		R"({"type":"ebattle_scores","sid":4,"seq":2,"msg":{"event_id":"ev1","match_id":"m1","received_at":1700000000000,"data":"{\"p1\":3}"}})");
	const kalshi::ws::Update<kalshi::ws::EbattleScores>* score_msg =
		as<kalshi::ws::Update<kalshi::ws::EbattleScores>>(score);
	ASSERT_NE(score_msg, nullptr);
	EXPECT_EQ(score_msg->msg.match_id, "m1");
	EXPECT_EQ(score_msg->msg.data, R"({"p1":3})");

	const kalshi::detail::Frame matchlist = kalshi::detail::parse_frame(
		R"({"type":"ebattle_scores_matchlist","sid":4,"seq":3,"msg":{"match_ids":["m1","m2"]}})");
	const kalshi::ws::Update<kalshi::ws::EbattleScoresMatchlist>* list_msg =
		as<kalshi::ws::Update<kalshi::ws::EbattleScoresMatchlist>>(matchlist);
	ASSERT_NE(list_msg, nullptr);
	EXPECT_EQ(list_msg->msg.match_ids, (std::vector<std::string>{"m1", "m2"}));

	const kalshi::ws::Updated updated =
		kalshi::detail::parse_updated_fields(
			R"({"market_tickers":["KXA"],"market_ids":null,"match_ids":["m1"]})")
			.updated;
	EXPECT_EQ(updated.market_tickers, (std::vector<std::string>{"KXA"}));
	EXPECT_TRUE(updated.market_ids.empty());
	EXPECT_EQ(updated.match_ids, (std::vector<std::string>{"m1"}));
}

TEST(WsFrames, ControlAndUnsequencedFramesRejectNonPositiveSeqAndKeepEnvelopeOnError) {
	for (const std::string_view json : {
			 std::string_view{R"({"type":"ok","id":1,"sid":3,"seq":0,"msg":{}})"},
			 std::string_view{R"({"type":"ok","id":1,"sid":3,"seq":-2,"msg":{}})"},
			 std::string_view{
				 R"({"type":"error","id":1,"sid":3,"seq":-1,"msg":{"code":11,"msg":"bad"}})"},
			 std::string_view{R"({"type":"unsubscribed","id":1,"sid":3,"seq":0})"},
			 std::string_view{
				 R"({"type":"ticker","sid":5,"seq":-2,"msg":{"market_ticker":"KXA"}})"},
			 std::string_view{R"({"type":"ticker","sid":5,"seq":0,"msg":{"market_ticker":"KXA"}})"},
		 }) {
		EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(
			kalshi::detail::parse_frame(std::string{json})))
			<< json;
	}

	const kalshi::detail::Frame bad_err =
		kalshi::detail::parse_frame(R"({"type":"error","sid":3,"seq":7,"msg":{"code":10}})");
	const kalshi::detail::MalformedFrame* malformed =
		std::get_if<kalshi::detail::MalformedFrame>(&bad_err);
	ASSERT_NE(malformed, nullptr);
	EXPECT_EQ(malformed->type, "error");
	EXPECT_EQ(malformed->sid, 3);
	EXPECT_EQ(malformed->seq, 7);
}

TEST(WsFrames, EscapedEnvelopeTypeDecodesBeforeDispatch) {
	const kalshi::detail::Frame trade_frame = kalshi::detail::parse_frame(
		R"({"type":"\u0074rade","sid":11,"seq":2,"msg":{"trade_id":"t1","market_ticker":"KXA","count_fp":"1.00"}})");
	const kalshi::ws::Update<kalshi::ws::Trade>* trade =
		as<kalshi::ws::Update<kalshi::ws::Trade>>(trade_frame);
	ASSERT_NE(trade, nullptr);
	EXPECT_EQ(trade->sid, 11);
	EXPECT_EQ(trade->seq, 2);
	EXPECT_EQ(trade->msg.trade_id, "t1");
	EXPECT_EQ(trade->msg.market_ticker, "KXA");

	const kalshi::detail::Frame subscribed_frame = kalshi::detail::parse_frame(
		R"({"id":1,"type":"\u0073ubscribed","msg":{"channel":"trade","sid":7}})");
	const kalshi::detail::SubscribedFrame* ack =
		std::get_if<kalshi::detail::SubscribedFrame>(&subscribed_frame);
	ASSERT_NE(ack, nullptr);
	EXPECT_EQ(ack->channel, "trade");
	EXPECT_EQ(ack->sid, 7);

	// Invalid escapes and unescaped control characters are rejected.
	EXPECT_TRUE(std::holds_alternative<std::monostate>(kalshi::detail::parse_frame(
		R"({"type":"trade\q","sid":1,"seq":1,"msg":{"market_ticker":"KXA"}})")));
	EXPECT_TRUE(std::holds_alternative<std::monostate>(kalshi::detail::parse_frame(
		std::string{"{\"type\":\"tr\x01"
					"ade\",\"sid\":1,\"seq\":1,\"msg\":{\"market_ticker\":\"KXA\"}}"})));
}

TEST(WsFrames, EscapedMarketLifecycleEventTypeDecodesBeforeDispatch) {
	const kalshi::detail::Frame metadata_frame = kalshi::detail::parse_frame(
		R"({"type":"market_lifecycle_v2","sid":1,"seq":4,"msg":{"event_type":"metadata\u005fupdated","market_ticker":"KXA","floor_strike":70.5,"yes_sub_title":"70.5 or above"}})");
	const kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated>* metadata =
		as<kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated>>(metadata_frame);
	ASSERT_NE(metadata, nullptr);
	EXPECT_EQ(metadata->sid, 1);
	EXPECT_EQ(metadata->seq, 4);
	EXPECT_EQ(metadata->msg.market_ticker, "KXA");
	EXPECT_EQ(metadata->msg.floor_strike, 70.5);
	EXPECT_EQ(metadata->msg.yes_sub_title, "70.5 or above");

	// msg before type with escapes in both fields.
	const kalshi::detail::Frame reordered_metadata = kalshi::detail::parse_frame(
		R"({"msg":{"market_ticker":"KXB","event_type":"metadata\u005fupdated","cap_strike":90.0},"type":"market\u005flifecycle_v2","sid":3,"seq":9})");
	const kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated>* reordered =
		as<kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated>>(reordered_metadata);
	ASSERT_NE(reordered, nullptr);
	EXPECT_EQ(reordered->sid, 3);
	EXPECT_EQ(reordered->seq, 9);
	EXPECT_EQ(reordered->msg.market_ticker, "KXB");
	EXPECT_EQ(reordered->msg.cap_strike, 90.0);

	EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(kalshi::detail::parse_frame(
		R"({"type":"market_lifecycle_v2","sid":1,"seq":1,"msg":{"event_type":"metadata\q","market_ticker":"KXA"}})")));
}

TEST(WsFrames, DuplicateKeysAndFieldOrderingMatchLastWinsSemantics) {
	// `msg` before `type` and `sid`.
	const kalshi::detail::Frame msg_first = kalshi::detail::parse_frame(
		R"({"msg":{"market_ticker":"KXA","price_dollars":"0.4800"},"sid":5,"type":"ticker"})");
	const kalshi::ws::Update<kalshi::ws::Ticker>* ticker_first =
		as<kalshi::ws::Update<kalshi::ws::Ticker>>(msg_first);
	ASSERT_NE(ticker_first, nullptr);
	EXPECT_EQ(ticker_first->sid, 5);
	EXPECT_EQ(ticker_first->msg.market_ticker, "KXA");
	EXPECT_EQ(ticker_first->msg.price_dollars, "0.4800");

	// A later `msg` replaces the earlier one instead of merging fields.
	const kalshi::detail::Frame dup_msg = kalshi::detail::parse_frame(
		R"({"type":"ticker","sid":5,"msg":{"market_ticker":"KXA","price_dollars":"0.4800"},"msg":{"market_ticker":"KXB"}})");
	const kalshi::ws::Update<kalshi::ws::Ticker>* replaced =
		as<kalshi::ws::Update<kalshi::ws::Ticker>>(dup_msg);
	ASSERT_NE(replaced, nullptr);
	EXPECT_EQ(replaced->msg.market_ticker, "KXB");
	EXPECT_TRUE(replaced->msg.price_dollars.empty());

	// A later empty or null `msg` rejects even if an earlier `msg` had content.
	EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(kalshi::detail::parse_frame(
		R"({"type":"ticker","sid":5,"msg":{"market_ticker":"KXA"},"msg":{}})")));
	EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(kalshi::detail::parse_frame(
		R"({"type":"ticker","sid":5,"msg":{"market_ticker":"KXA"},"msg":null})")));

	// A valid later `msg` recovers even if an earlier `msg` was null or had a null field.
	const kalshi::detail::Frame recovered = kalshi::detail::parse_frame(
		R"({"type":"ticker","sid":5,"msg":null,"msg":{"market_ticker":"KXC"}})");
	const kalshi::ws::Update<kalshi::ws::Ticker>* recovered_ticker =
		as<kalshi::ws::Update<kalshi::ws::Ticker>>(recovered);
	ASSERT_NE(recovered_ticker, nullptr);
	EXPECT_EQ(recovered_ticker->msg.market_ticker, "KXC");

	// Later invalid `sid` or `seq` rejects.
	EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(kalshi::detail::parse_frame(
		R"({"type":"ticker","sid":5,"msg":{"market_ticker":"KXA"},"sid":0})")));
	EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(kalshi::detail::parse_frame(
		R"({"type":"trade","sid":5,"seq":2,"msg":{"market_ticker":"KXA"},"seq":null})")));
}

// The payload reader keeps the last `msg`, so the discriminator must come from it too.
TEST(WsFrames, LifecycleDiscriminatorComesFromTheLastMsg) {
	for (
		const std::string_view json : {
			std::string_view{
				R"({"type":"market_lifecycle_v2","sid":1,"seq":1,"msg":{"event_type":"metadata_updated"},"msg":{"event_type":"activated","market_ticker":"KXA"}})"},
			std::string_view{
				R"({"type":"market_lifecycle_v2","sid":1,"seq":1,"msg":{"event_type":"metadata\u005fupdated"},"msg":{"event_type":"activated","market_ticker":"KXA"}})"},
		}) {
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{json});
		const kalshi::ws::Update<kalshi::ws::MarketLifecycleV2>* lifecycle =
			as<kalshi::ws::Update<kalshi::ws::MarketLifecycleV2>>(frame);
		ASSERT_NE(lifecycle, nullptr) << json;
		EXPECT_EQ(lifecycle->msg.event_type, kalshi::ws::MarketLifecycleV2EventType::Activated);
		EXPECT_EQ(lifecycle->msg.market_ticker, "KXA");
	}

	const kalshi::detail::Frame metadata_frame = kalshi::detail::parse_frame(
		R"({"type":"market_lifecycle_v2","sid":1,"seq":1,"msg":{"event_type":"activated","market_ticker":"KXA"},"msg":{"event_type":"metadata_updated","market_ticker":"KXB","floor_strike":70.5}})");
	const kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated>* metadata =
		as<kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated>>(metadata_frame);
	ASSERT_NE(metadata, nullptr);
	EXPECT_EQ(metadata->msg.market_ticker, "KXB");
	EXPECT_EQ(metadata->msg.floor_strike, 70.5);
}

TEST(WsFrames, DuplicateTypeKeysMustAgree) {
	// Dispatch reads the first `type` and the full read keeps the last, so a frame
	// naming two types is malformed rather than half of each.
	const kalshi::detail::Frame crossed = kalshi::detail::parse_frame(
		R"({"type":"ticker","type":"trade","sid":11,"seq":2,"msg":{"trade_id":"t1","market_ticker":"KXA","count_fp":"1.00"}})");
	const kalshi::detail::MalformedFrame* malformed =
		std::get_if<kalshi::detail::MalformedFrame>(&crossed);
	ASSERT_NE(malformed, nullptr);
	EXPECT_EQ(malformed->type, "ticker");
	EXPECT_EQ(malformed->sid, 11);

	for (
		const std::string_view json : {
			std::string_view{
				R"({"type":"subscribed","type":"error","msg":{"channel":"ticker","sid":7,"code":1,"msg":"x"}})"},
			std::string_view{R"({"type":"unsubscribed","type":"ok","id":3,"sid":2,"seq":4})"},
			std::string_view{R"({"type":"ok","type":"error","id":3,"msg":{"code":2,"msg":"x"}})"},
			std::string_view{R"({"type":"error","type":"ok","id":3,"msg":{"code":2,"msg":"x"}})"},
		}) {
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{json});
		EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(frame)) << json;
	}

	// Repeating the same type is not a conflict, even when one copy is escaped.
	const std::string backslash(1, static_cast<char>(92));
	for (const std::string& second : {std::string{"ticker"}, "tick" + backslash + "u0065r"}) {
		const std::string json =
			R"({"type":"ticker","type":")" + second +
			R"(","sid":5,"msg":{"market_ticker":"KXA","price_dollars":"0.55"}})";
		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(json);
		const kalshi::ws::Update<kalshi::ws::Ticker>* ticker =
			as<kalshi::ws::Update<kalshi::ws::Ticker>>(frame);
		ASSERT_NE(ticker, nullptr) << json;
		EXPECT_EQ(ticker->msg.price_dollars, "0.55");
	}
	const kalshi::detail::Frame ack = kalshi::detail::parse_frame(
		R"({"id":1,"type":"subscribed","type":"subscribed","msg":{"channel":"trade","sid":7}})");
	EXPECT_TRUE(std::holds_alternative<kalshi::detail::SubscribedFrame>(ack));
}

TEST(WsFrames, NullRetryPreservesInnerNullsInRawJsonFields) {
	// MarketMetadataUpdated::custom_strike with a null on non-nullable market_ticker.
	const kalshi::detail::Frame metadata_frame = kalshi::detail::parse_frame(
		R"({"type":"market_lifecycle_v2","sid":1,"seq":4,"msg":{"event_type":"metadata_updated","market_ticker":null,"custom_strike":{"a":null,"b":{"c":null},"arr":[null,1]}}})");
	const kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated>* metadata =
		as<kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated>>(metadata_frame);
	ASSERT_NE(metadata, nullptr);
	EXPECT_TRUE(metadata->msg.market_ticker.empty());
	ASSERT_TRUE(metadata->msg.custom_strike.has_value());
	EXPECT_EQ(metadata->msg.custom_strike->text, R"({"a":null,"b":{"c":null},"arr":[null,1]})");

	// MarketLifecycleV2::additional_metadata.custom_strike nested under a struct with null fields.
	const kalshi::detail::Frame lifecycle_frame = kalshi::detail::parse_frame(
		R"({"type":"market_lifecycle_v2","sid":1,"seq":5,"msg":{"event_type":"created","market_ticker":null,"additional_metadata":{"name":null,"custom_strike":{"k":null,"v":2}}}})");
	const kalshi::ws::Update<kalshi::ws::MarketLifecycleV2>* lifecycle =
		as<kalshi::ws::Update<kalshi::ws::MarketLifecycleV2>>(lifecycle_frame);
	ASSERT_NE(lifecycle, nullptr);
	EXPECT_TRUE(lifecycle->msg.market_ticker.empty());
	ASSERT_TRUE(lifecycle->msg.additional_metadata.has_value());
	EXPECT_TRUE(lifecycle->msg.additional_metadata->name.empty());
	ASSERT_TRUE(lifecycle->msg.additional_metadata->custom_strike.has_value());
	EXPECT_EQ(lifecycle->msg.additional_metadata->custom_strike->text, R"({"k":null,"v":2})");

	// MilestoneUpdated::milestone with a null on non-nullable milestone_id.
	const kalshi::detail::Frame milestone_frame = kalshi::detail::parse_frame(
		R"({"type":"milestone_updated","sid":1,"seq":6,"msg":{"milestone_id":null,"last_updated_ts_us":42,"milestone":{"id":"m1","details":{"x":null},"end_date":null}}})");
	const kalshi::ws::Update<kalshi::ws::MilestoneUpdated>* milestone =
		as<kalshi::ws::Update<kalshi::ws::MilestoneUpdated>>(milestone_frame);
	ASSERT_NE(milestone, nullptr);
	EXPECT_TRUE(milestone->msg.milestone_id.empty());
	EXPECT_EQ(milestone->msg.last_updated_ts_us, 42);
	EXPECT_EQ(milestone->msg.milestone.text, R"({"id":"m1","details":{"x":null},"end_date":null})");

	// A null RawJson field itself reads as empty beside real content, and rejects when alone.
	const kalshi::detail::Frame null_milestone = kalshi::detail::parse_frame(
		R"({"type":"milestone_updated","sid":1,"seq":7,"msg":{"milestone_id":"m1","last_updated_ts_us":null,"milestone":null}})");
	const kalshi::ws::Update<kalshi::ws::MilestoneUpdated>* null_ms_update =
		as<kalshi::ws::Update<kalshi::ws::MilestoneUpdated>>(null_milestone);
	ASSERT_NE(null_ms_update, nullptr);
	EXPECT_EQ(null_ms_update->msg.milestone_id, "m1");
	EXPECT_TRUE(null_ms_update->msg.milestone.text.empty());

	EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(kalshi::detail::parse_frame(
		R"({"type":"milestone_updated","sid":1,"seq":8,"msg":{"milestone_id":null,"milestone":null}})")));

	// Non-RawJson frames (Ticker) still strip null members on retry as before.
	const kalshi::detail::Frame ticker_frame = kalshi::detail::parse_frame(
		R"({"type":"ticker","sid":5,"msg":{"market_ticker":null,"price_dollars":"0.5200"}})");
	const kalshi::ws::Update<kalshi::ws::Ticker>* ticker =
		as<kalshi::ws::Update<kalshi::ws::Ticker>>(ticker_frame);
	ASSERT_NE(ticker, nullptr);
	EXPECT_TRUE(ticker->msg.market_ticker.empty());
	EXPECT_EQ(ticker->msg.price_dollars, "0.5200");

	// Malformed JSON inside a WebSocket RawJson field is still rejected as malformed.
	EXPECT_TRUE(std::holds_alternative<kalshi::detail::MalformedFrame>(kalshi::detail::parse_frame(
		R"({"type":"milestone_updated","sid":1,"seq":9,"msg":{"milestone_id":null,"milestone":{"a":}}})")));
}
