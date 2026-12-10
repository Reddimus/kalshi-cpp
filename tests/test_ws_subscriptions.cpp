// The subscription registry: command frames, commands that wait for the
// server's confirmation, and resubscribing after a reconnect.

#include "kalshi/websocket.hpp"

#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "frames.hpp"
#include "subscriptions.hpp"

namespace {

using kalshi::detail::Reaction;
using kalshi::detail::SubscriptionRegistry;
using kalshi::ws::Channel;

kalshi::WsMessage delta(std::int64_t sid, std::int64_t seq) {
	kalshi::ws::Update<kalshi::ws::OrderbookDelta> update;
	update.sid = sid;
	update.seq = seq;
	return update;
}

std::int64_t id_of(std::string_view command) {
	const std::size_t key = command.find(R"("id":)");
	if (key == std::string_view::npos) {
		return 0;
	}
	return std::stoll(std::string(command.substr(key + 5)));
}

} // namespace

TEST(WsSubscriptions, CommandsKeepKalshisKeyOrderAndOmitUnsetOptions) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry
			.subscribe(Channel::OrderbookDelta,
					   {.market_tickers = {"A", "B"}, .use_yes_price = true}, true, frames)
			.value();
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_EQ(
		frames[0],
		R"({"id":2,"cmd":"subscribe","params":{"channels":["orderbook_delta"],"market_tickers":["A","B"],"use_yes_price":true}})");

	frames.clear();
	registry.on_subscribed({2, "orderbook_delta", 9});
	ASSERT_TRUE(registry
					.update(book,
							{.market_ticker = "C", .action = kalshi::ws::UpdateAction::AddMarkets},
							true, frames)
					.has_value());
	ASSERT_TRUE(registry.unsubscribe(book, frames).has_value());
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":3,"cmd":"update_subscription","params":{"sid":9,"market_ticker":"C","action":"add_markets"}})",
			R"({"id":4,"cmd":"unsubscribe","params":{"sids":[9]}})"}));
}

TEST(WsSubscriptions, NothingIsSentUntilConnected) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {}, false, frames).value();
	ASSERT_TRUE(
		registry
			.update(ticker,
					{.market_tickers = {"A"}, .action = kalshi::ws::UpdateAction::AddMarkets},
					false, frames)
			.has_value());
	EXPECT_TRUE(frames.empty());

	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(R"("channels":["ticker"],"market_tickers":["A"])"), std::string::npos)
		<< frames[0];
}

TEST(WsSubscriptions, CommandsBeforeTheAckWaitForTheServersSid) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	frames.clear();
	ASSERT_TRUE(
		registry
			.update(book, {.market_tickers = {"B"}, .action = kalshi::ws::UpdateAction::AddMarkets},
					true, frames)
			.has_value());
	EXPECT_TRUE(frames.empty());

	const Reaction ack = registry.on_subscribed({2, "orderbook_delta", 55});
	ASSERT_EQ(ack.frames.size(), 1U);
	EXPECT_NE(ack.frames[0].find(R"("sid":55)"), std::string::npos) << ack.frames[0];
	ASSERT_TRUE(ack.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Subscribed>(*ack.message).subscription, book);
}

TEST(WsSubscriptions, AnUnsubscribeBeforeTheAckIsSentAfterIt) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription trades =
		registry.subscribe(Channel::Trade, {}, true, frames).value();
	frames.clear();
	ASSERT_TRUE(registry.unsubscribe(trades, frames).has_value());
	EXPECT_TRUE(frames.empty());
	EXPECT_TRUE(registry.subscriptions().empty());

	const Reaction ack = registry.on_subscribed({2, "trade", 7});
	EXPECT_FALSE(ack.message.has_value());
	ASSERT_EQ(ack.frames.size(), 1U);
	EXPECT_EQ(ack.frames[0], R"({"id":3,"cmd":"unsubscribe","params":{"sids":[7]}})");

	const Reaction done = registry.on_unsubscribed({3, 7});
	ASSERT_TRUE(done.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Unsubscribed>(*done.message).subscription, trades);
}

TEST(WsSubscriptions, ReconnectingResubscribesWithTheCurrentMarkets) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_tickers = {"A"}}, true, frames)
			.value();
	registry.on_subscribed({2, "orderbook_delta", 5});
	ASSERT_TRUE(
		registry
			.update(book, {.market_tickers = {"B"}, .action = kalshi::ws::UpdateAction::AddMarkets},
					true, frames)
			.has_value());
	ASSERT_TRUE(
		registry
			.update(book,
					{.market_tickers = {"A"}, .action = kalshi::ws::UpdateAction::DeleteMarkets},
					true, frames)
			.has_value());
	registry.on_ok({3, 5});
	registry.on_ok({4, 5});
	ASSERT_TRUE(
		registry
			.update(book, {.market_tickers = {"C"}, .action = kalshi::ws::UpdateAction::AddMarkets},
					true, frames)
			.has_value());

	registry.on_disconnected();
	kalshi::WsMessage stale = delta(5, 1);
	registry.on_data(stale, true);
	EXPECT_EQ(std::get<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>(stale).subscription, 0);

	// Confirmed changes are part of the resubscribe; the unconfirmed one follows it.
	frames.clear();
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_EQ(
		frames[0],
		R"({"id":6,"cmd":"subscribe","params":{"channels":["orderbook_delta"],"market_tickers":["B"]}})");

	const Reaction ack = registry.on_subscribed({6, "orderbook_delta", 9});
	EXPECT_EQ(
		ack.frames,
		(std::vector<std::string>{
			R"({"id":7,"cmd":"update_subscription","params":{"sid":9,"market_tickers":["C"],"action":"add_markets"}})"}));
	kalshi::WsMessage fresh = delta(9, 1);
	registry.on_data(fresh, true);
	EXPECT_EQ(std::get<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>(fresh).subscription,
			  book.id);
}

TEST(WsSubscriptions, UpdateRepliesReplaceTheMarketList) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "ticker", 4});
	ASSERT_TRUE(
		registry
			.update(ticker,
					{.market_tickers = {"B"}, .action = kalshi::ws::UpdateAction::AddMarkets}, true,
					frames)
			.has_value());

	const Reaction ok = registry.on_ok({3, 4, std::nullopt, R"({"market_tickers":["A","B","Z"]})"});
	ASSERT_TRUE(ok.message.has_value());
	const kalshi::ws::Updated& updated = std::get<kalshi::ws::Updated>(*ok.message);
	EXPECT_EQ(updated.subscription, ticker);
	EXPECT_EQ(updated.market_tickers, (std::vector<std::string>{"A", "B", "Z"}));

	frames.clear();
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(R"("market_tickers":["A","B","Z"])"), std::string::npos) << frames[0];
	EXPECT_EQ(frames[0].find("market_ticker\":"), std::string::npos) << frames[0];
}

TEST(WsSubscriptions, GapsAreReportedAndOrderbookGapsRequestSnapshots) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_tickers = {"A"}}, true, frames)
			.value();
	registry.on_subscribed({2, "orderbook_delta", 3});

	kalshi::WsMessage first = delta(3, 1);
	kalshi::WsMessage second = delta(3, 2);
	kalshi::WsMessage skipped = delta(3, 4);
	EXPECT_FALSE(registry.on_data(first, true).error.has_value());
	EXPECT_FALSE(registry.on_data(second, true).error.has_value());
	const Reaction gap = registry.on_data(skipped, true);
	ASSERT_TRUE(gap.error.has_value());
	EXPECT_EQ(gap.error->subscription, book);
	ASSERT_EQ(gap.frames.size(), 1U);
	EXPECT_NE(gap.frames[0].find(R"("sid":3,"market_tickers":["A"],"action":"get_snapshot")"),
			  std::string::npos)
		<< gap.frames[0];

	kalshi::ws::Update<kalshi::ws::OrderbookSnapshot> snapshot;
	snapshot.sid = 3;
	snapshot.seq = 5; // snapshots share the subscription's sequence
	kalshi::WsMessage baseline = snapshot;
	kalshi::WsMessage next = delta(3, 6);
	EXPECT_FALSE(registry.on_data(baseline, true).error.has_value());
	EXPECT_FALSE(registry.on_data(next, true).error.has_value());

	kalshi::WsMessage again = delta(3, 20);
	EXPECT_TRUE(registry.on_data(again, false).frames.empty()); // resync disabled
}

TEST(WsSubscriptions, ErrorsNameTheirSubscriptionAndEndFailedSubscribes) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription fills =
		registry.subscribe(Channel::Fill, {}, true, frames).value();

	const Reaction failed = registry.on_error({2, std::nullopt, std::nullopt, 9, ""});
	ASSERT_TRUE(failed.error.has_value());
	EXPECT_EQ(failed.error->code, 9);
	EXPECT_EQ(failed.error->message, "Authentication required"); // named from the spec
	EXPECT_EQ(failed.error->subscription, fills);
	EXPECT_TRUE(registry.subscriptions().empty());
}

TEST(WsSubscriptions, ListRepliesCarryTheCommandId) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const std::int64_t id = registry.list_subscriptions(frames);
	EXPECT_EQ(frames, (std::vector<std::string>{R"({"id":1,"cmd":"list_subscriptions"})"}));

	const Reaction reply =
		registry.on_ok({id, std::nullopt, std::nullopt, R"([{"channel":"ticker","sid":2}])"});
	ASSERT_TRUE(reply.message.has_value());
	const kalshi::ws::SubscriptionList& list =
		std::get<kalshi::ws::SubscriptionList>(*reply.message);
	EXPECT_EQ(list.id, id);
	ASSERT_EQ(list.subscriptions.size(), 1U);
	EXPECT_EQ(list.subscriptions[0].sid, 2);
}

TEST(WsSubscriptions, MalformedListRepliesAreErrorsNotEmptyLists) {
	// The spec requires `msg` to be an array whose entries carry a channel and a
	// sid of at least 1. Anything else is not a list this SDK can vouch for.
	for (const std::string_view msg :
		 {std::string_view{}, std::string_view{"{}"}, std::string_view{"null"},
		  std::string_view{R"([{"channel":"ticker"}])"}, std::string_view{R"([{"sid":2}])"},
		  std::string_view{R"([{"channel":"ticker","sid":0}])"}}) {
		SubscriptionRegistry registry;
		std::vector<std::string> frames;
		const std::int64_t id = registry.list_subscriptions(frames);
		const Reaction reply =
			registry.on_ok({id, std::nullopt, std::nullopt, std::string{msg}, 1234});
		EXPECT_FALSE(reply.message.has_value()) << msg;
		ASSERT_TRUE(reply.error.has_value()) << msg;
		EXPECT_EQ(reply.error->id, id) << msg;
		EXPECT_EQ(reply.error->sending_ts_ms, 1234) << msg;
		EXPECT_TRUE(reply.frames.empty()) << msg;
	}

	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const std::int64_t id = registry.list_subscriptions(frames);
	const Reaction empty = registry.on_ok({id, std::nullopt, std::nullopt, "[]"});
	EXPECT_FALSE(empty.error.has_value());
	ASSERT_TRUE(empty.message.has_value());
	EXPECT_TRUE(std::get<kalshi::ws::SubscriptionList>(*empty.message).subscriptions.empty());
}

TEST(WsSubscriptions, RejectsUnknownHandlesAndMissingActions) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription stranger{99, Channel::Ticker};
	EXPECT_FALSE(registry.unsubscribe(stranger, frames).has_value());
	EXPECT_FALSE(
		registry.update(stranger, {.action = kalshi::ws::UpdateAction::GetSnapshot}, true, frames)
			.has_value());

	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {}, false, frames).value();
	const kalshi::Result<void> missing = registry.update(ticker, {}, true, frames);
	ASSERT_FALSE(missing.has_value());
	EXPECT_EQ(missing.error().code, kalshi::ErrorCode::InvalidRequest);
}

TEST(WsSubscriptions, AnAckNobodyWantsIsUnsubscribed) {
	SubscriptionRegistry registry;
	const Reaction reply = registry.on_subscribed({42, "ticker", 8});
	EXPECT_FALSE(reply.message.has_value());
	ASSERT_EQ(reply.frames.size(), 1U);
	EXPECT_NE(reply.frames[0].find(R"("cmd":"unsubscribe","params":{"sids":[8]})"),
			  std::string::npos);
}

TEST(WsSubscriptions, RejectedUpdatesAreNotResubscribed) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_tickers = {"A"}}, true, frames).value();
	registry.on_subscribed({2, "ticker", 4});
	ASSERT_TRUE(
		registry
			.update(ticker,
					{.market_tickers = {"BAD"}, .action = kalshi::ws::UpdateAction::AddMarkets},
					true, frames)
			.has_value());
	const Reaction rejected = registry.on_error({3, 4, std::nullopt, 11, "Invalid parameter"});
	ASSERT_TRUE(rejected.error.has_value());
	EXPECT_EQ(rejected.error->subscription, ticker);
	EXPECT_EQ(registry.subscriptions().size(), 1U); // a failed update keeps the subscription

	frames.clear();
	registry.on_disconnected();
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(R"("market_tickers":["A"])"), std::string::npos) << frames[0];
}

TEST(WsSubscriptions, EmptiedSubscriptionsWaitForMarketsBeforeResubscribing) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_tickers = {"A"}}, true, frames).value();
	registry.on_subscribed({2, "ticker", 4});
	ASSERT_TRUE(
		registry
			.update(ticker,
					{.market_tickers = {"A"}, .action = kalshi::ws::UpdateAction::DeleteMarkets},
					true, frames)
			.has_value());
	registry.on_ok({3, 4, std::nullopt, R"({"market_tickers":[]})"});

	frames.clear();
	registry.on_disconnected();
	registry.on_connected(frames);
	EXPECT_TRUE(frames.empty()); // resubscribing without markets would stream all of them
	EXPECT_EQ(registry.subscriptions().size(), 1U);

	ASSERT_TRUE(
		registry
			.update(ticker,
					{.market_tickers = {"B"}, .action = kalshi::ws::UpdateAction::AddMarkets}, true,
					frames)
			.has_value());
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(
				  R"("cmd":"subscribe","params":{"channels":["ticker"],"market_tickers":["B"]})"),
			  std::string::npos)
		<< frames[0];
}

TEST(WsSubscriptions, SequencedRepliesAdvanceTheSequence) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_tickers = {"A"}}, true, frames)
			.value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	kalshi::WsMessage first = delta(3, 5);
	registry.on_data(first, true);

	ASSERT_TRUE(
		registry
			.update(book, {.market_tickers = {"B"}, .action = kalshi::ws::UpdateAction::AddMarkets},
					true, frames)
			.has_value());
	registry.on_ok({3, 3, 6, R"({"market_tickers":["A","B"]})"});
	kalshi::WsMessage next = delta(3, 7);
	EXPECT_FALSE(registry.on_data(next, true).error.has_value());
}

TEST(WsSubscriptions, MaximumSequenceCannotOverflowGapDetection) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	ASSERT_TRUE(registry.subscribe(Channel::OrderbookDelta, {}, true, frames));
	registry.on_subscribed({2, "orderbook_delta", 9});
	kalshi::WsMessage first = delta(9, std::numeric_limits<std::int64_t>::max());
	registry.on_data(first, false);
	kalshi::WsMessage next = delta(9, 1);
	const Reaction reaction = registry.on_data(next, false);
	ASSERT_TRUE(reaction.error);
	EXPECT_NE(reaction.error->message.find("beyond INT64_MAX"), std::string::npos);
}

TEST(WsSubscriptions, RemovingAnAddedFilterDoesNotBroadenAfterReconnect) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {}, false, frames).value();
	ASSERT_TRUE(registry.update(
		ticker, {.market_ticker = "A", .action = kalshi::ws::UpdateAction::AddMarkets}, false,
		frames));
	ASSERT_TRUE(registry.update(
		ticker, {.market_ticker = "A", .action = kalshi::ws::UpdateAction::DeleteMarkets}, false,
		frames));
	registry.on_connected(frames);
	EXPECT_TRUE(frames.empty());
	EXPECT_EQ(registry.subscriptions().size(), 1U);
}

TEST(WsSubscriptions, RejectedUnsubscribeKeepsTheSubscriptionRetryable) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {}, true, frames).value();
	registry.on_subscribed({2, "ticker", 7});
	frames.clear();
	ASSERT_TRUE(registry.unsubscribe(ticker, frames));
	const Reaction failed = registry.on_error({3, 7, std::nullopt, 2, "invalid parameters"});
	ASSERT_TRUE(failed.error);
	EXPECT_EQ(failed.error->subscription, ticker);
	EXPECT_EQ(registry.subscriptions().size(), 1U);
	frames.clear();
	EXPECT_TRUE(registry.unsubscribe(ticker, frames));
	EXPECT_EQ(frames.size(), 1U);
}

TEST(WsSubscriptions, OrderbookHandleStaysReservedUntilUnsubscribeConfirmation) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	frames.clear();
	EXPECT_FALSE(registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "B"}, true, frames));
	EXPECT_TRUE(frames.empty());
	registry.on_subscribed({2, "orderbook_delta", 9});
	EXPECT_FALSE(registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "B"}, true, frames));
	kalshi::WsMessage update = delta(9, 1);
	registry.on_data(update, false);
	EXPECT_EQ(std::get<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>(update).subscription,
			  book.id);
	ASSERT_TRUE(registry.unsubscribe(book, frames));
	frames.clear();
	EXPECT_FALSE(registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "B"}, true, frames));
	EXPECT_TRUE(frames.empty());
	registry.on_unsubscribed({3, 9});
	EXPECT_TRUE(registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "B"}, true, frames));
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_EQ(registry.subscriptions().size(), 1U);
}

TEST(WsSubscriptions, RejectedOrderbookSubscribeCanBeRetried) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	ASSERT_TRUE(registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames));
	registry.on_error({.id = 2, .code = 11, .message = "rejected"});
	frames.clear();
	EXPECT_TRUE(registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "B"}, true, frames));
	ASSERT_EQ(frames.size(), 1U);
}

TEST(WsSubscriptions, UpdatesRejectClosingHandlesAndCanRetryAfterUnsubscribeRejection) {
	for (const bool acknowledged : {false, true}) {
		SCOPED_TRACE(acknowledged);
		SubscriptionRegistry registry;
		std::vector<std::string> frames;
		const kalshi::ws::Subscription book =
			registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames)
				.value();
		if (acknowledged) {
			registry.on_subscribed({2, "orderbook_delta", 9});
		}
		ASSERT_TRUE(registry.unsubscribe(book, frames));
		frames.clear();
		const kalshi::Result<void> update = registry.update(
			book, {.market_ticker = "B", .action = kalshi::ws::UpdateAction::AddMarkets}, true,
			frames);
		ASSERT_FALSE(update);
		EXPECT_EQ(update.error().code, kalshi::ErrorCode::InvalidRequest);
		EXPECT_TRUE(frames.empty());
		if (!acknowledged) {
			const Reaction ack = registry.on_subscribed({2, "orderbook_delta", 9});
			ASSERT_EQ(ack.frames.size(), 1U);
		}
		const Reaction failed = registry.on_error({3, 9, std::nullopt, 2, "invalid parameters"});
		EXPECT_TRUE(failed.frames.empty());
		ASSERT_TRUE(registry.update(
			book, {.market_ticker = "B", .action = kalshi::ws::UpdateAction::AddMarkets}, true,
			frames));
		ASSERT_EQ(frames.size(), 1U);
		EXPECT_EQ(
			frames[0],
			R"({"id":4,"cmd":"update_subscription","params":{"sid":9,"market_ticker":"B","action":"add_markets"}})");
	}
}

TEST(WsSubscriptions, TerminalChannelErrorsAllowOrderbookReplacement) {
	for (const std::int64_t code : {10, 25}) {
		for (const int command_kind : {0, 1, 2}) {
			SCOPED_TRACE(code);
			SCOPED_TRACE(command_kind);
			SubscriptionRegistry registry;
			std::vector<std::string> frames;
			const kalshi::ws::Subscription book =
				registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames)
					.value();
			registry.on_subscribed({2, "orderbook_delta", 9});
			ASSERT_TRUE(registry.update(
				book, {.market_ticker = "B", .action = kalshi::ws::UpdateAction::AddMarkets}, true,
				frames));
			std::optional<std::int64_t> command;
			if (command_kind == 1) {
				command = 3;
			} else if (command_kind == 2) {
				ASSERT_TRUE(registry.unsubscribe(book, frames));
				command = 4;
			}
			frames.clear();
			const Reaction failed = registry.on_error({command, 9, std::nullopt, code, ""});
			ASSERT_TRUE(failed.error);
			EXPECT_EQ(failed.error->subscription, book);
			EXPECT_TRUE(registry.subscriptions().empty());
			EXPECT_FALSE(registry.update(
				book, {.market_ticker = "B", .action = kalshi::ws::UpdateAction::AddMarkets}, true,
				frames));
			EXPECT_FALSE(registry.on_ok({3, 9, 1}).message);
			kalshi::WsMessage stale = delta(9, 2);
			registry.on_data(stale, false);
			EXPECT_EQ(std::get<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>(stale).subscription,
					  0);
			registry.on_connected(frames);
			EXPECT_TRUE(frames.empty());
			EXPECT_TRUE(
				registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "C"}, true, frames));
			EXPECT_EQ(frames.size(), 1U);
		}
	}
}

TEST(WsSubscriptions, NonterminalChannelErrorsKeepTheActiveHandle) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 9});
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {}, true, frames).value();
	registry.on_subscribed({4, "ticker", 10});
	const Reaction failed =
		registry.on_error({std::nullopt, 9, std::nullopt, 11, "invalid parameter"});
	ASSERT_TRUE(failed.error);
	EXPECT_EQ(failed.error->subscription, book);
	EXPECT_EQ(registry.subscriptions(), (std::vector<kalshi::ws::Subscription>{book, ticker}));
	registry.on_error({std::nullopt, 9, std::nullopt, 10, "channel stopped"});
	EXPECT_EQ(registry.subscriptions(), (std::vector<kalshi::ws::Subscription>{ticker}));
	kalshi::ws::Update<kalshi::ws::Ticker> update;
	update.sid = 10;
	kalshi::WsMessage message = update;
	registry.on_data(message, false);
	EXPECT_EQ(std::get<kalshi::ws::Update<kalshi::ws::Ticker>>(message).subscription, ticker.id);
}

// Kalshi selects markets by ID only on the ticker channel; elsewhere an ID
// filter is acknowledged but selects nothing, so an orderbook never resyncs.
TEST(WsSubscriptions, MarketIdsAreRejectedOutsideTheTickerChannel) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	for (const Channel channel :
		 {Channel::OrderbookDelta, Channel::Trade, Channel::MarketPositions}) {
		const kalshi::Result<kalshi::ws::Subscription> ids =
			registry.subscribe(channel, {.market_ids = {"M1"}}, true, frames);
		ASSERT_FALSE(ids.has_value());
		EXPECT_EQ(ids.error().code, kalshi::ErrorCode::InvalidRequest);
		EXPECT_FALSE(registry.subscribe(channel, {.market_id = "M1"}, true, frames).has_value());
	}
	EXPECT_TRUE(frames.empty());
	EXPECT_TRUE(registry.subscriptions().empty());

	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	frames.clear();
	EXPECT_FALSE(registry
					 .update(book,
							 {.market_ids = {"M2"}, .action = kalshi::ws::UpdateAction::AddMarkets},
							 true, frames)
					 .has_value());
	EXPECT_FALSE(registry
					 .update(book,
							 {.market_id = "M2", .action = kalshi::ws::UpdateAction::GetSnapshot},
							 true, frames)
					 .has_value());
	EXPECT_TRUE(frames.empty());

	ASSERT_TRUE(registry.subscribe(Channel::Ticker, {.market_ids = {"M1"}}, true, frames));
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(R"("channels":["ticker"],"market_ids":["M1"])"), std::string::npos)
		<< frames[0];
}

// Kalshi answers a market change on a ticker subscription made without markets
// with error 13 and keeps streaming every market.
TEST(WsSubscriptions, AnUnfilteredTickerSubscriptionCannotChangeMarkets) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription all =
		registry.subscribe(Channel::Ticker, {}, true, frames).value();
	const kalshi::ws::UpdateSubscriptionParams add{.market_tickers = {"A"},
												   .action = kalshi::ws::UpdateAction::AddMarkets};
	const kalshi::ws::UpdateSubscriptionParams remove{
		.market_tickers = {"A"}, .action = kalshi::ws::UpdateAction::DeleteMarkets};
	EXPECT_FALSE(registry.update(all, add, true, frames).has_value()); // pending
	registry.on_subscribed({2, "ticker", 4});
	EXPECT_FALSE(registry.update(all, add, true, frames).has_value());
	EXPECT_FALSE(registry.update(all, remove, true, frames).has_value());
	EXPECT_EQ(frames.size(), 1U); // only the subscribe

	SubscriptionRegistry filtered_registry;
	std::vector<std::string> filtered_frames;
	const kalshi::ws::Subscription filtered =
		filtered_registry.subscribe(Channel::Ticker, {.market_ticker = "B"}, true, filtered_frames)
			.value();
	filtered_registry.on_subscribed({2, "ticker", 5});
	filtered_frames.clear();
	ASSERT_TRUE(filtered_registry.update(filtered, add, true, filtered_frames).has_value());
	EXPECT_EQ(filtered_frames.size(), 1U);
}

// A subscribe carries no match IDs, so matches follow every confirmation.
TEST(WsSubscriptions, EbattleMatchesAreAddedAgainAfterEachConfirmation) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription scores =
		registry.subscribe(Channel::EbattleScores, {}, true, frames).value();
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_EQ(frames[0], R"({"id":2,"cmd":"subscribe","params":{"channels":["ebattle_scores"]}})");
	frames.clear();
	ASSERT_TRUE(registry
					.update(scores,
							{.action = kalshi::ws::UpdateAction::SubscribeMatches,
							 .match_ids = {"m1", "m2"}},
							true, frames)
					.has_value());
	EXPECT_TRUE(frames.empty()); // waits for the sid

	const Reaction ack = registry.on_subscribed({2, "ebattle_scores", 6});
	ASSERT_EQ(ack.frames.size(), 1U);
	EXPECT_EQ(
		ack.frames[0],
		R"({"id":3,"cmd":"update_subscription","params":{"sid":6,"action":"subscribe_matches","match_ids":["m1","m2"]}})");
	registry.on_ok({3, 6});
	ASSERT_TRUE(
		registry
			.update(scores,
					{.action = kalshi::ws::UpdateAction::UnsubscribeMatches, .match_ids = {"m1"}},
					true, frames)
			.has_value());
	registry.on_ok({4, 6});

	frames.clear();
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_EQ(frames[0], R"({"id":5,"cmd":"subscribe","params":{"channels":["ebattle_scores"]}})");
	const Reaction again = registry.on_subscribed({5, "ebattle_scores", 8});
	ASSERT_EQ(again.frames.size(), 1U);
	EXPECT_EQ(
		again.frames[0],
		R"({"id":6,"cmd":"update_subscription","params":{"sid":8,"action":"subscribe_matches","match_ids":["m2"]}})");
	// Restoring matches after a reconnect is not an update the caller asked
	// for, as with markets, which the subscribe itself restores.
	const Reaction restored = registry.on_ok({6, 8, std::nullopt, R"({"match_ids":["m2"]})"});
	EXPECT_FALSE(restored.message.has_value());
	EXPECT_FALSE(restored.error.has_value());
}

TEST(WsSubscriptions, EbattleMatchesChosenBeforeConnectingFollowTheFirstConfirmation) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription scores =
		registry.subscribe(Channel::EbattleScores, {}, false, frames).value();
	ASSERT_TRUE(
		registry
			.update(scores,
					{.action = kalshi::ws::UpdateAction::SubscribeMatches, .match_ids = {"all"}},
					false, frames)
			.has_value());
	EXPECT_TRUE(frames.empty());

	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	const Reaction ack = registry.on_subscribed({2, "ebattle_scores", 3});
	ASSERT_EQ(ack.frames.size(), 1U);
	EXPECT_NE(ack.frames[0].find(R"("sid":3,"action":"subscribe_matches","match_ids":["all"])"),
			  std::string::npos)
		<< ack.frames[0];
}

namespace {

kalshi::WsMessage snapshot(std::int64_t sid, std::int64_t seq,
						   std::optional<std::int64_t> id = {}) {
	kalshi::ws::Update<kalshi::ws::OrderbookSnapshot> update;
	update.sid = sid;
	update.seq = seq;
	update.id = id;
	return update;
}

} // namespace

// A delta for one market can go missing just before another market's snapshot
// or an `ok`; both carry the subscription's next seq.
TEST(WsSubscriptions, SnapshotsAndOkFramesRevealGaps) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	ASSERT_TRUE(
		registry.subscribe(Channel::OrderbookDelta, {.market_tickers = {"A", "B"}}, true, frames));
	registry.on_subscribed({2, "orderbook_delta", 3});
	kalshi::WsMessage first = delta(3, 1);
	EXPECT_FALSE(registry.on_data(first, true).error.has_value());
	kalshi::WsMessage after_gap = snapshot(3, 3);
	const Reaction hidden = registry.on_data(after_gap, true);
	ASSERT_TRUE(hidden.error.has_value());
	ASSERT_EQ(hidden.frames.size(), 1U);
	EXPECT_NE(hidden.frames[0].find(R"("action":"get_snapshot")"), std::string::npos);

	const Reaction ok = registry.on_ok({std::nullopt, 3, 7}, true);
	ASSERT_TRUE(ok.error.has_value());
	EXPECT_EQ(ok.error->seq, 7);
	EXPECT_EQ(ok.frames.size(), 1U);
	kalshi::WsMessage next = delta(3, 8);
	EXPECT_FALSE(registry.on_data(next, true).error.has_value());
}

// A get_snapshot reply is a snapshot carrying the command's id, not an `ok`.
TEST(WsSubscriptions, SnapshotRepliesCompleteTheirCommand) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	for (std::int64_t i = 0; i < 3; ++i) {
		ASSERT_TRUE(
			registry
				.update(book,
						{.market_tickers = {"A"}, .action = kalshi::ws::UpdateAction::GetSnapshot},
						true, frames)
				.has_value());
	}
	// Commands 3, 4, and 5 are in flight; replies to 3 and 4 arrive.
	kalshi::WsMessage reply = snapshot(3, 1, 3);
	registry.on_data(reply, true);
	kalshi::WsMessage second = snapshot(3, 2, 4);
	registry.on_data(second, true);
	// Only command 5 is left, so an `ok` naming 3 or 4 matches nothing.
	EXPECT_FALSE(registry.on_ok({3, 3}).message.has_value());
	EXPECT_FALSE(registry.on_ok({4, 3}).message.has_value());
	EXPECT_TRUE(registry.on_ok({5, 3}).message.has_value());
}

TEST(WsSubscriptions, AReplyIdNeverCompletesAPendingSubscribe) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	kalshi::WsMessage early = snapshot(3, 1, 2); // names the subscribe command
	registry.on_data(early, true);
	const Reaction ack = registry.on_subscribed({2, "orderbook_delta", 3});
	ASSERT_TRUE(ack.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Subscribed>(*ack.message).subscription, book);
}

// Error 7 means the server no longer knows the subscription, so it is gone.
TEST(WsSubscriptions, UnknownSubscriptionIdCompletesAnUnsubscribe) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 9});
	ASSERT_TRUE(registry.unsubscribe(book, frames).has_value());
	const Reaction unknown = registry.on_error({3, 9, std::nullopt, 7, "Unknown subscription ID"});
	ASSERT_TRUE(unknown.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Unsubscribed>(*unknown.message).subscription, book);
	EXPECT_TRUE(registry.subscriptions().empty());
	frames.clear();
	registry.on_connected(frames);
	EXPECT_TRUE(frames.empty());
	EXPECT_TRUE(registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "B"}, true, frames)
					.has_value());
}

// The spec lists `seq` as required in `unsubscribed`, but a confirmation
// without one must still end the subscription, or the orderbook handle stays
// reserved until the next reconnect.
TEST(WsSubscriptions, UnsubscribedWithoutASequenceCompletesTheUnsubscribe) {
	for (const std::string_view json : {
			 std::string_view{R"({"type":"unsubscribed","id":3,"sid":9})"},
			 // A server-initiated unsubscribe carries no command id.
			 std::string_view{R"({"type":"unsubscribed","sid":9})"},
		 }) {
		SCOPED_TRACE(json);
		SubscriptionRegistry registry;
		std::vector<std::string> frames;
		const kalshi::ws::Subscription book =
			registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames)
				.value();
		registry.on_subscribed({2, "orderbook_delta", 9});
		ASSERT_TRUE(registry.unsubscribe(book, frames).has_value());

		const kalshi::detail::Frame frame = kalshi::detail::parse_frame(std::string{json});
		const kalshi::detail::UnsubscribedFrame* unsubscribed =
			std::get_if<kalshi::detail::UnsubscribedFrame>(&frame);
		ASSERT_NE(unsubscribed, nullptr);
		const Reaction done = registry.on_unsubscribed(*unsubscribed);
		ASSERT_TRUE(done.message.has_value());
		EXPECT_EQ(std::get<kalshi::ws::Unsubscribed>(*done.message).subscription, book);
		EXPECT_TRUE(registry.subscriptions().empty());
		frames.clear();
		EXPECT_TRUE(
			registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "B"}, true, frames)
				.has_value());
		EXPECT_EQ(frames.size(), 1U);
	}
}

// The server drops subscriptions with the connection, so a pending unsubscribe is done.
TEST(WsSubscriptions, DisconnectingEndsPendingUnsubscribes) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	const kalshi::ws::Subscription trades =
		registry.subscribe(Channel::Trade, {}, true, frames).value();
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 9});
	ASSERT_TRUE(registry.unsubscribe(book, frames).has_value());   // sent
	ASSERT_TRUE(registry.unsubscribe(trades, frames).has_value()); // held until confirmed
	EXPECT_EQ(registry.on_disconnected(), (std::vector<kalshi::ws::Subscription>{book, trades}));
	EXPECT_EQ(registry.subscriptions(), (std::vector<kalshi::ws::Subscription>{ticker}));
}

namespace {

using kalshi::ws::UpdateAction;

void expect_invalid(const kalshi::Result<kalshi::ws::Subscription>& result) {
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest);
}

void expect_invalid(const kalshi::Result<void>& result) {
	ASSERT_FALSE(result.has_value());
	EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest);
}

} // namespace

// The spec makes market_ticker, market_tickers, market_id, and market_ids
// mutually exclusive in a subscribe (#100).
TEST(WsSubscriptions, ContradictoryMarketSelectorsAreRejected) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	for (const kalshi::ws::SubscribeParams& params : {
			 kalshi::ws::SubscribeParams{.market_ticker = "KXHIGHNY-26", .market_id = "uuid-1"},
			 kalshi::ws::SubscribeParams{.market_tickers = {"A"}, .market_ids = {"uuid-1"}},
			 kalshi::ws::SubscribeParams{.market_id = "uuid-1", .market_ids = {"uuid-2"}},
			 kalshi::ws::SubscribeParams{.market_ticker = "A", .market_tickers = {"B"}},
			 kalshi::ws::SubscribeParams{.market_ticker = "A", .market_ids = {"uuid-1"}},
			 kalshi::ws::SubscribeParams{.market_tickers = {"A"}, .market_id = "uuid-1"},
		 }) {
		expect_invalid(registry.subscribe(Channel::Ticker, params, true, frames));
	}
	expect_invalid(registry.subscribe(
		Channel::OrderbookDelta, {.market_ticker = "A", .market_tickers = {"B"}}, true, frames));
	EXPECT_TRUE(frames.empty());
	EXPECT_TRUE(registry.subscriptions().empty());

	ASSERT_TRUE(registry.subscribe(Channel::Ticker, {.market_id = "uuid-1"}, true, frames));
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":2,"cmd":"subscribe","params":{"channels":["ticker"],"market_id":"uuid-1"}})"}));
}

// An empty ticker or ID can never select a market (#100).
TEST(WsSubscriptions, EmptyMarketSelectorsAreRejected) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	for (const kalshi::ws::SubscribeParams& params : {
			 kalshi::ws::SubscribeParams{.market_ticker = ""},
			 kalshi::ws::SubscribeParams{.market_tickers = {"A", ""}},
			 kalshi::ws::SubscribeParams{.market_id = ""},
			 kalshi::ws::SubscribeParams{.market_ids = {"uuid-1", ""}},
		 }) {
		expect_invalid(registry.subscribe(Channel::Ticker, params, true, frames));
	}
	expect_invalid(
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = ""}, true, frames));
	EXPECT_TRUE(frames.empty());

	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_tickers = {"A"}}, true, frames).value();
	registry.on_subscribed({2, "ticker", 4});
	frames.clear();
	expect_invalid(registry.update(
		ticker, {.market_ticker = "", .action = UpdateAction::AddMarkets}, true, frames));
	expect_invalid(registry.update(
		ticker, {.market_tickers = {"B", ""}, .action = UpdateAction::DeleteMarkets}, true,
		frames));
	EXPECT_TRUE(frames.empty());
}

// No index, underlying, or match has an empty ID, so a list naming one would
// subscribe to nothing.
TEST(WsSubscriptions, EmptyListIdsAreRejected) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	expect_invalid(
		registry.subscribe(Channel::CfbenchmarksValue, {.index_ids = {""}}, true, frames));
	expect_invalid(
		registry.subscribe(Channel::CfbenchmarksValue, {.index_ids = {"BRTI", ""}}, true, frames));
	expect_invalid(
		registry.subscribe(Channel::PythValue, {.underlying_tickers = {""}}, true, frames));
	EXPECT_TRUE(frames.empty());

	const kalshi::ws::Subscription indices =
		registry.subscribe(Channel::CfbenchmarksValue, {}, true, frames).value();
	const kalshi::ws::Subscription pyth =
		registry.subscribe(Channel::PythValue, {}, true, frames).value();
	const kalshi::ws::Subscription scores =
		registry.subscribe(Channel::EbattleScores, {}, true, frames).value();
	registry.on_subscribed({2, "cfbenchmarks_value", 3});
	registry.on_subscribed({4, "pyth_value", 5});
	registry.on_subscribed({6, "ebattle_scores", 7});
	frames.clear();
	for (const UpdateAction action :
		 {UpdateAction::SubscribeIndices, UpdateAction::UnsubscribeIndices}) {
		expect_invalid(
			registry.update(indices, {.action = action, .index_ids = {""}}, true, frames));
	}
	for (const UpdateAction action :
		 {UpdateAction::SubscribeUnderlyings, UpdateAction::UnsubscribeUnderlyings}) {
		expect_invalid(registry.update(
			pyth, {.action = action, .underlying_tickers = {"Metal.XAU/USD", ""}}, true, frames));
	}
	for (const UpdateAction action :
		 {UpdateAction::SubscribeMatches, UpdateAction::UnsubscribeMatches}) {
		expect_invalid(
			registry.update(scores, {.action = action, .match_ids = {""}}, true, frames));
	}
	EXPECT_TRUE(frames.empty());

	SubscriptionRegistry fresh_pyth;
	ASSERT_TRUE(fresh_pyth.subscribe(Channel::PythValue, {.underlying_tickers = {"Metal.XAU/USD"}},
									 true, frames));
	ASSERT_TRUE(registry.update(
		scores, {.action = UpdateAction::SubscribeMatches, .match_ids = {"m1"}}, true, frames));
	EXPECT_EQ(frames.size(), 2U);
}

// Error codes 19 to 22 in the spec bound the communications shards.
TEST(WsSubscriptions, ShardParametersFollowTheSpecsBounds) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	for (const kalshi::ws::SubscribeParams& params : {
			 kalshi::ws::SubscribeParams{.shard_key = 3},
			 kalshi::ws::SubscribeParams{.shard_factor = 0},
			 kalshi::ws::SubscribeParams{.shard_factor = -1},
			 kalshi::ws::SubscribeParams{.shard_factor = 101},
			 kalshi::ws::SubscribeParams{.shard_factor = 4, .shard_key = 4},
			 kalshi::ws::SubscribeParams{.shard_factor = 4, .shard_key = -1},
		 }) {
		expect_invalid(registry.subscribe(Channel::Communications, params, true, frames));
	}
	EXPECT_TRUE(frames.empty());

	for (const kalshi::ws::SubscribeParams& params : {
			 kalshi::ws::SubscribeParams{.shard_factor = 4, .shard_key = 3},
			 kalshi::ws::SubscribeParams{.shard_factor = 100},
			 kalshi::ws::SubscribeParams{.shard_factor = 1, .shard_key = 0},
		 }) {
		SubscriptionRegistry one;
		ASSERT_TRUE(one.subscribe(Channel::Communications, params, true, frames));
	}
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":2,"cmd":"subscribe","params":{"channels":["communications"],"shard_factor":4,"shard_key":3}})",
			R"({"id":2,"cmd":"subscribe","params":{"channels":["communications"],"shard_factor":100}})",
			R"({"id":2,"cmd":"subscribe","params":{"channels":["communications"],"shard_factor":1,"shard_key":0}})"}));
}

TEST(WsSubscriptions, UpdatesRejectContradictorySelectors) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "ticker", 9});
	frames.clear();
	expect_invalid(registry.update(
		ticker, {.market_ticker = "B", .market_id = "uuid-9", .action = UpdateAction::AddMarkets},
		true, frames));
	expect_invalid(registry.update(
		ticker, {.market_ticker = "B", .market_tickers = {"C"}, .action = UpdateAction::AddMarkets},
		true, frames));
	expect_invalid(registry.update(
		ticker,
		{.market_id = "uuid-1", .market_ids = {"uuid-2"}, .action = UpdateAction::DeleteMarkets},
		true, frames));
	EXPECT_TRUE(frames.empty());

	frames.clear();
	registry.on_disconnected();
	registry.on_connected(frames);
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":3,"cmd":"subscribe","params":{"channels":["ticker"],"market_ticker":"A"}})"}));
}

// A subscription keeps the selector it was created with, so a resubscribe
// never names markets both by ticker and by ID.
TEST(WsSubscriptions, UpdatesKeepTheSubscriptionsSelectorKind) {
	SubscriptionRegistry ticker_registry;
	SubscriptionRegistry id_registry;
	SubscriptionRegistry later_registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription by_ticker =
		ticker_registry.subscribe(Channel::Ticker, {.market_tickers = {"A"}}, true, frames).value();
	const kalshi::ws::Subscription by_id =
		id_registry.subscribe(Channel::Ticker, {.market_id = "uuid-1"}, true, frames).value();
	ticker_registry.on_subscribed({2, "ticker", 4});
	id_registry.on_subscribed({2, "ticker", 5});
	frames.clear();
	expect_invalid(ticker_registry.update(
		by_ticker, {.market_ids = {"uuid-2"}, .action = UpdateAction::AddMarkets}, true, frames));
	expect_invalid(id_registry.update(
		by_id, {.market_ticker = "B", .action = UpdateAction::AddMarkets}, true, frames));
	EXPECT_TRUE(frames.empty());
	ASSERT_TRUE(id_registry.update(
		by_id, {.market_ids = {"uuid-2"}, .action = UpdateAction::AddMarkets}, true, frames));
	id_registry.on_ok({3, 5});

	// An unfiltered subscription not yet sent takes its selector from its first markets.
	const kalshi::ws::Subscription later =
		later_registry.subscribe(Channel::Ticker, {}, false, frames).value();
	ASSERT_TRUE(later_registry.update(
		later, {.market_ids = {"uuid-3"}, .action = UpdateAction::AddMarkets}, false, frames));
	expect_invalid(later_registry.update(
		later, {.market_tickers = {"C"}, .action = UpdateAction::AddMarkets}, false, frames));

	frames.clear();
	ticker_registry.on_disconnected();
	ticker_registry.on_connected(frames);
	id_registry.on_disconnected();
	id_registry.on_connected(frames);
	later_registry.on_disconnected();
	later_registry.on_connected(frames);
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":3,"cmd":"subscribe","params":{"channels":["ticker"],"market_tickers":["A"]}})",
			R"({"id":4,"cmd":"subscribe","params":{"channels":["ticker"],"market_ids":["uuid-1","uuid-2"]}})",
			R"({"id":2,"cmd":"subscribe","params":{"channels":["ticker"],"market_ids":["uuid-3"]}})"}));
}

// An `ok` reply may list markets both by ticker and by ID. Only the list in
// the subscription's own selector replaces its markets.
TEST(WsSubscriptions, UpdateRepliesReplaceOnlyTheSubscriptionsSelectorKind) {
	SubscriptionRegistry ticker_registry;
	SubscriptionRegistry id_registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription by_ticker =
		ticker_registry.subscribe(Channel::Ticker, {.market_tickers = {"A"}}, true, frames).value();
	const kalshi::ws::Subscription by_id =
		id_registry.subscribe(Channel::Ticker, {.market_ids = {"uuid-1"}}, true, frames).value();
	ticker_registry.on_subscribed({2, "ticker", 4});
	id_registry.on_subscribed({2, "ticker", 5});
	ASSERT_TRUE(ticker_registry.update(
		by_ticker, {.market_tickers = {"B"}, .action = UpdateAction::AddMarkets}, true, frames));
	ASSERT_TRUE(id_registry.update(
		by_id, {.market_ids = {"uuid-2"}, .action = UpdateAction::AddMarkets}, true, frames));
	ASSERT_TRUE(id_registry.update(
		by_id, {.market_ids = {"uuid-3"}, .action = UpdateAction::AddMarkets}, true, frames));

	const Reaction both = ticker_registry.on_ok(
		{3, 4, std::nullopt, R"({"market_tickers":["A","B"],"market_ids":["uuid-a","uuid-b"]})"});
	ASSERT_TRUE(both.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Updated>(*both.message).market_ids,
			  (std::vector<std::string>{"uuid-a", "uuid-b"})); // reported as sent
	id_registry.on_ok({3, 5, std::nullopt, R"({"market_tickers":["X","Y"]})"});
	id_registry.on_ok(
		{4, 5, std::nullopt,
		 R"({"market_tickers":["X","Y","Z"],"market_ids":["uuid-1","uuid-2","uuid-3"]})"});

	frames.clear();
	ticker_registry.on_disconnected();
	ticker_registry.on_connected(frames);
	id_registry.on_disconnected();
	id_registry.on_connected(frames);
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":4,"cmd":"subscribe","params":{"channels":["ticker"],"market_tickers":["A","B"]}})",
			R"({"id":5,"cmd":"subscribe","params":{"channels":["ticker"],"market_ids":["uuid-1","uuid-2","uuid-3"]}})"}));
}

// The server's subscriptions end with the connection, so an update it had not
// answered is sent again on its own. Folded into the resubscribe, a rejected
// change would end the whole subscription.
TEST(WsSubscriptions, UnconfirmedUpdatesAreResentAfterTheNewConfirmation) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_tickers = {"A"}}, true, frames).value();
	registry.on_subscribed({2, "ticker", 4});
	ASSERT_TRUE(registry.update(
		ticker, {.market_tickers = {"GOOD", "BAD"}, .action = UpdateAction::AddMarkets}, true,
		frames));

	frames.clear();
	registry.on_disconnected();
	registry.on_connected(frames);
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":4,"cmd":"subscribe","params":{"channels":["ticker"],"market_tickers":["A"]}})"}));
	const Reaction ack = registry.on_subscribed({4, "ticker", 8});
	EXPECT_EQ(
		ack.frames,
		(std::vector<std::string>{
			R"({"id":5,"cmd":"update_subscription","params":{"sid":8,"market_tickers":["GOOD","BAD"],"action":"add_markets"}})"}));

	const Reaction rejected = registry.on_error({5, 8, std::nullopt, 11, "Invalid parameter"});
	ASSERT_TRUE(rejected.error.has_value());
	EXPECT_EQ(rejected.error->subscription, ticker);
	EXPECT_EQ(registry.subscriptions(), (std::vector<kalshi::ws::Subscription>{ticker}));

	frames.clear();
	registry.on_disconnected();
	registry.on_connected(frames);
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":6,"cmd":"subscribe","params":{"channels":["ticker"],"market_tickers":["A"]}})"}));
	EXPECT_TRUE(registry.on_subscribed({6, "ticker", 9}).frames.empty());
}

// Updates waiting for a confirmation stay separate too, and updates made while
// disconnected queue behind them, in order.
TEST(WsSubscriptions, HeldUpdatesStaySeparateAndInOrderAcrossReconnects) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_tickers = {"A"}}, true, frames).value();
	ASSERT_TRUE(registry.update(
		ticker, {.market_tickers = {"BAD"}, .action = UpdateAction::AddMarkets}, true, frames));
	registry.on_disconnected();
	ASSERT_TRUE(registry.update(
		ticker, {.market_tickers = {"BAD"}, .action = UpdateAction::DeleteMarkets}, false, frames));
	ASSERT_TRUE(registry.update(
		ticker, {.market_tickers = {"C"}, .action = UpdateAction::AddMarkets}, false, frames));

	frames.clear();
	registry.on_connected(frames);
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":3,"cmd":"subscribe","params":{"channels":["ticker"],"market_tickers":["A"]}})"}));
	const Reaction ack = registry.on_subscribed({3, "ticker", 5});
	EXPECT_EQ(
		ack.frames,
		(std::vector<std::string>{
			R"({"id":4,"cmd":"update_subscription","params":{"sid":5,"market_tickers":["BAD"],"action":"add_markets"}})",
			R"({"id":5,"cmd":"update_subscription","params":{"sid":5,"market_tickers":["BAD"],"action":"delete_markets"}})",
			R"({"id":6,"cmd":"update_subscription","params":{"sid":5,"market_tickers":["C"],"action":"add_markets"}})"}));
	registry.on_error({4, 5, std::nullopt, 11, "Invalid parameter"});
	registry.on_error({5, 5, std::nullopt, 11, "Invalid parameter"});
	registry.on_ok({6, 5});
	EXPECT_EQ(registry.subscriptions(), (std::vector<kalshi::ws::Subscription>{ticker}));

	frames.clear();
	registry.on_disconnected();
	registry.on_connected(frames);
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":7,"cmd":"subscribe","params":{"channels":["ticker"],"market_tickers":["A","C"]}})"}));
}

// The new subscription sends fresh snapshots, so a snapshot request from the
// old connection is not sent again.
TEST(WsSubscriptions, SnapshotRequestsAreNotResentAfterAReconnect) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	ASSERT_TRUE(registry.update(
		book, {.market_tickers = {"A"}, .action = UpdateAction::GetSnapshot}, true, frames));
	ASSERT_TRUE(registry.update(book, {.market_tickers = {"B"}, .action = UpdateAction::AddMarkets},
								true, frames));

	frames.clear();
	registry.on_disconnected();
	ASSERT_TRUE(registry.update(
		book, {.market_tickers = {"A"}, .action = UpdateAction::GetSnapshot}, false, frames));
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(R"("market_ticker":"A")"), std::string::npos) << frames[0];
	const Reaction ack = registry.on_subscribed({5, "orderbook_delta", 7});
	EXPECT_EQ(
		ack.frames,
		(std::vector<std::string>{
			R"({"id":6,"cmd":"update_subscription","params":{"sid":7,"market_tickers":["B"],"action":"add_markets"}})"}));
}

// A subscription whose markets were all removed is not resubscribed, so
// markets added on the old connection become its next subscribe.
TEST(WsSubscriptions, AnEmptiedSubscriptionSubscribesWithItsUnconfirmedMarkets) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_tickers = {"A"}}, true, frames).value();
	registry.on_subscribed({2, "ticker", 4});
	ASSERT_TRUE(registry.update(
		ticker, {.market_tickers = {"A"}, .action = UpdateAction::DeleteMarkets}, true, frames));
	registry.on_ok({3, 4, std::nullopt, R"({"market_tickers":[]})"});
	ASSERT_TRUE(registry.update(
		ticker, {.market_tickers = {"B"}, .action = UpdateAction::AddMarkets}, true, frames));

	frames.clear();
	registry.on_disconnected();
	registry.on_connected(frames);
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":5,"cmd":"subscribe","params":{"channels":["ticker"],"market_tickers":["B"]}})"}));
	EXPECT_TRUE(registry.on_subscribed({5, "ticker", 6}).frames.empty());
}

TEST(WsSubscriptions, UnconfirmedMatchesFollowTheConfirmedOnes) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription scores =
		registry.subscribe(Channel::EbattleScores, {}, true, frames).value();
	registry.on_subscribed({2, "ebattle_scores", 6});
	ASSERT_TRUE(registry.update(
		scores, {.action = UpdateAction::SubscribeMatches, .match_ids = {"m1"}}, true, frames));
	registry.on_ok({3, 6});
	ASSERT_TRUE(registry.update(
		scores, {.action = UpdateAction::SubscribeMatches, .match_ids = {"m2"}}, true, frames));

	frames.clear();
	registry.on_disconnected();
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	const Reaction ack = registry.on_subscribed({5, "ebattle_scores", 8});
	EXPECT_EQ(
		ack.frames,
		(std::vector<std::string>{
			R"({"id":6,"cmd":"update_subscription","params":{"sid":8,"action":"subscribe_matches","match_ids":["m1"]}})",
			R"({"id":7,"cmd":"update_subscription","params":{"sid":8,"action":"subscribe_matches","match_ids":["m2"]}})"}));
}

// The spec's errors 23, 24, and 28: the list actions need their lists.
TEST(WsSubscriptions, ListActionsRequireTheirLists) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription scores =
		registry.subscribe(Channel::EbattleScores, {}, true, frames).value();
	const kalshi::ws::Subscription indices =
		registry.subscribe(Channel::CfbenchmarksValue, {}, true, frames).value();
	const kalshi::ws::Subscription fast =
		registry.subscribe(Channel::CfbenchmarksValue5hz, {}, true, frames).value();
	const kalshi::ws::Subscription pyth =
		registry.subscribe(Channel::PythValue, {}, false, frames).value(); // checked unsent too
	registry.on_subscribed({2, "ebattle_scores", 6});
	registry.on_subscribed({4, "cfbenchmarks_value", 7});
	registry.on_subscribed({6, "cfbenchmarks_value_5hz", 8});
	frames.clear();
	for (const UpdateAction action :
		 {UpdateAction::SubscribeMatches, UpdateAction::UnsubscribeMatches}) {
		expect_invalid(registry.update(scores, {.action = action}, true, frames));
	}
	for (const kalshi::ws::Subscription subscription : {indices, fast}) {
		for (const UpdateAction action :
			 {UpdateAction::SubscribeIndices, UpdateAction::UnsubscribeIndices}) {
			expect_invalid(registry.update(subscription, {.action = action}, true, frames));
		}
	}
	for (const UpdateAction action :
		 {UpdateAction::SubscribeUnderlyings, UpdateAction::UnsubscribeUnderlyings}) {
		expect_invalid(registry.update(pyth, {.action = action}, false, frames));
	}
	EXPECT_TRUE(frames.empty());

	ASSERT_TRUE(registry.update(
		scores, {.action = UpdateAction::SubscribeMatches, .match_ids = {"m1"}}, true, frames));
	ASSERT_TRUE(registry.update(scores, {.action = UpdateAction::Matchlist}, true, frames));
	ASSERT_TRUE(registry.update(
		fast, {.action = UpdateAction::SubscribeIndices, .index_ids = {"BRTI"}}, true, frames));
	ASSERT_TRUE(registry.update(indices, {.action = UpdateAction::Indexlist}, true, frames));
	EXPECT_EQ(
		frames,
		(std::vector<std::string>{
			R"({"id":8,"cmd":"update_subscription","params":{"sid":6,"action":"subscribe_matches","match_ids":["m1"]}})",
			R"({"id":9,"cmd":"update_subscription","params":{"sid":6,"action":"matchlist"}})",
			R"({"id":10,"cmd":"update_subscription","params":{"sid":8,"action":"subscribe_indices","index_ids":["BRTI"]}})",
			R"({"id":11,"cmd":"update_subscription","params":{"sid":7,"action":"indexlist"}})"}));
	frames.clear();
	ASSERT_TRUE(registry.update(
		pyth,
		{.action = UpdateAction::SubscribeUnderlyings, .underlying_tickers = {"Metal.XAU/USD"}},
		false, frames));
	ASSERT_TRUE(registry.update(pyth, {.action = UpdateAction::UnderlyingList}, false, frames));
	registry.on_connected(frames);
	EXPECT_NE(
		frames.back().find(R"("channels":["pyth_value"],"underlying_tickers":["Metal.XAU/USD"])"),
		std::string::npos)
		<< frames.back();
}

// The spec's error 14: a market action names at least one market.
TEST(WsSubscriptions, MarketActionsRequireAMarket) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	const kalshi::ws::Subscription trades =
		registry.subscribe(Channel::Trade, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	registry.on_subscribed({4, "trade", 5});
	frames.clear();
	for (const UpdateAction action :
		 {UpdateAction::AddMarkets, UpdateAction::DeleteMarkets, UpdateAction::GetSnapshot}) {
		expect_invalid(registry.update(book, {.action = action}, true, frames));
		expect_invalid(
			registry.update(book, {.market_tickers = {}, .action = action}, true, frames));
	}
	expect_invalid(registry.update(trades, {.action = UpdateAction::AddMarkets}, true, frames));
	EXPECT_TRUE(frames.empty());
	ASSERT_TRUE(registry.update(trades, {.market_ticker = "B", .action = UpdateAction::AddMarkets},
								true, frames));
	EXPECT_EQ(frames.size(), 1U);
}

// Each family of actions belongs to the channels the spec gives it.
TEST(WsSubscriptions, UpdateActionsBelongToTheirChannels) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_ticker = "A"}, true, frames).value();
	const kalshi::ws::Subscription indices =
		registry.subscribe(Channel::CfbenchmarksValue, {}, true, frames).value();
	const kalshi::ws::Subscription pyth =
		registry.subscribe(Channel::PythValue, {}, true, frames).value();
	const kalshi::ws::Subscription scores =
		registry.subscribe(Channel::EbattleScores, {}, true, frames).value();
	registry.on_subscribed({2, "ticker", 3});
	registry.on_subscribed({4, "cfbenchmarks_value", 5});
	registry.on_subscribed({6, "pyth_value", 7});
	registry.on_subscribed({8, "ebattle_scores", 9});
	frames.clear();

	const kalshi::ws::UpdateSubscriptionParams matches{.action = UpdateAction::SubscribeMatches,
													   .match_ids = {"m1"}};
	const kalshi::ws::UpdateSubscriptionParams index{.action = UpdateAction::SubscribeIndices,
													 .index_ids = {"BRTI"}};
	const kalshi::ws::UpdateSubscriptionParams underlying{
		.action = UpdateAction::SubscribeUnderlyings, .underlying_tickers = {"Metal.XAU/USD"}};
	const kalshi::ws::UpdateSubscriptionParams add{.market_ticker = "B",
												   .action = UpdateAction::AddMarkets};
	const kalshi::ws::UpdateSubscriptionParams snapshot{.market_ticker = "A",
														.action = UpdateAction::GetSnapshot};
	for (const kalshi::ws::UpdateSubscriptionParams& params :
		 {matches, index, underlying, snapshot}) {
		expect_invalid(registry.update(ticker, params, true, frames));
	}
	expect_invalid(registry.update(indices, underlying, true, frames));
	expect_invalid(registry.update(indices, matches, true, frames));
	expect_invalid(registry.update(pyth, index, true, frames));
	expect_invalid(registry.update(scores, {.action = UpdateAction::Indexlist}, true, frames));
	for (const kalshi::ws::Subscription subscription : {indices, pyth, scores}) {
		expect_invalid(registry.update(subscription, add, true, frames));
	}
	EXPECT_TRUE(frames.empty());

	ASSERT_TRUE(registry.update(ticker, add, true, frames));
	ASSERT_TRUE(registry.update(indices, index, true, frames));
	ASSERT_TRUE(registry.update(pyth, underlying, true, frames));
	ASSERT_TRUE(registry.update(scores, matches, true, frames));
	EXPECT_EQ(frames.size(), 4U);
}

TEST(WsSubscriptions, SidCollisionReportsErrorAndKeepsExistingOwner) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription a =
		registry.subscribe(Channel::Ticker, {.market_ticker = "A"}, true, frames).value();
	const kalshi::ws::Subscription b =
		registry.subscribe(Channel::Trade, {.market_ticker = "B"}, true, frames).value();
	ASSERT_TRUE(registry.on_subscribed({2, "ticker", 4}).message.has_value());

	const Reaction collision = registry.on_subscribed({4, "trade", 4});
	EXPECT_FALSE(collision.message.has_value());
	ASSERT_TRUE(collision.error.has_value());
	EXPECT_EQ(collision.error->subscription, b);
	EXPECT_EQ(collision.error->sid, 4);
	EXPECT_TRUE(collision.frames.empty());

	kalshi::ws::Update<kalshi::ws::Ticker> update;
	update.sid = 4;
	kalshi::WsMessage message = update;
	const Reaction data = registry.on_data(message, false);
	EXPECT_FALSE(data.drop_data);
	EXPECT_EQ(std::get<kalshi::ws::Update<kalshi::ws::Ticker>>(message).subscription, a.id);
	EXPECT_EQ(registry.subscriptions(), (std::vector<kalshi::ws::Subscription>{a}));
}

TEST(WsSubscriptions, DuplicateSubscribedForLiveSidDoesNotUnsubscribe) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription a =
		registry.subscribe(Channel::Ticker, {.market_ticker = "A"}, true, frames).value();
	ASSERT_TRUE(registry.on_subscribed({2, "ticker", 4}).message.has_value());

	const Reaction replay = registry.on_subscribed({2, "ticker", 4});
	EXPECT_TRUE(replay.frames.empty());
	EXPECT_FALSE(replay.message.has_value());
	EXPECT_FALSE(replay.error.has_value());
	EXPECT_EQ(registry.subscriptions(), (std::vector<kalshi::ws::Subscription>{a}));
}

TEST(WsSubscriptions, ReplayedAndOutOfOrderSeqsDoNotGapOrPoisonLastSeq) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	ASSERT_TRUE(registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames));
	registry.on_subscribed({2, "orderbook_delta", 3});

	kalshi::WsMessage s1 = delta(3, 1);
	kalshi::WsMessage s2 = delta(3, 2);
	kalshi::WsMessage s2_replay = delta(3, 2);
	kalshi::WsMessage s1_old = delta(3, 1);
	kalshi::WsMessage s3 = delta(3, 3);
	EXPECT_FALSE(registry.on_data(s1, true).error.has_value());
	EXPECT_FALSE(registry.on_data(s2, true).error.has_value());

	// Neither is delivered: a replay repeats a message, and an older one would be
	// applied out of seq order. Only the older one is reported.
	const Reaction dup = registry.on_data(s2_replay, true);
	EXPECT_TRUE(dup.drop_data);
	EXPECT_FALSE(dup.error.has_value());
	EXPECT_TRUE(dup.frames.empty());

	const Reaction older = registry.on_data(s1_old, true);
	EXPECT_TRUE(older.drop_data);
	ASSERT_TRUE(older.error.has_value());
	EXPECT_EQ(older.error->seq, 1);
	EXPECT_TRUE(older.frames.empty());

	// last_seq stayed at 2, so seq 3 is consecutive with no spurious gap.
	const Reaction next = registry.on_data(s3, true);
	EXPECT_FALSE(next.error.has_value());
	EXPECT_TRUE(next.frames.empty());

	// Sequenced ok frames with a duplicate seq behave the same way.
	const Reaction ok_dup = registry.on_ok({std::nullopt, 3, 3}, true);
	EXPECT_FALSE(ok_dup.error.has_value());
	EXPECT_TRUE(ok_dup.frames.empty());
}

TEST(WsSubscriptions, UnknownSidDataFramesAreMarkedDropped) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription a =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 5});

	kalshi::WsMessage live = delta(5, 1);
	const Reaction ok = registry.on_data(live, true);
	EXPECT_FALSE(ok.drop_data);
	EXPECT_EQ(std::get<kalshi::ws::Update<kalshi::ws::OrderbookDelta>>(live).subscription, a.id);

	ASSERT_TRUE(registry.unsubscribe(a, frames));
	registry.on_unsubscribed({3, 5});

	kalshi::WsMessage ghost = delta(5, 2);
	const Reaction dropped = registry.on_data(ghost, true);
	EXPECT_TRUE(dropped.drop_data);
	EXPECT_FALSE(dropped.error.has_value());
	EXPECT_TRUE(dropped.frames.empty());
}

TEST(WsSubscriptions, MalformedOrderbookFrameReportsSubscriptionAndResyncs) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 3});

	const Reaction malformed =
		registry.on_malformed(kalshi::detail::MalformedFrame{"orderbook_snapshot", 3, 1}, true);
	ASSERT_TRUE(malformed.error.has_value());
	EXPECT_EQ(malformed.error->subscription, book);
	EXPECT_EQ(malformed.error->sid, 3);
	EXPECT_EQ(malformed.error->seq, 1);
	EXPECT_FALSE(malformed.gap.has_value());
	ASSERT_EQ(malformed.frames.size(), 1U);
	EXPECT_NE(malformed.frames[0].find(R"("action":"get_snapshot")"), std::string::npos);

	// The malformed snapshot's seq was recorded, so a jump to seq 3 is caught as a gap.
	kalshi::WsMessage skipped = delta(3, 3);
	const Reaction gap = registry.on_data(skipped, true);
	ASSERT_TRUE(gap.error.has_value());
	EXPECT_NE(gap.error->message.find("expected seq 2, got 3"), std::string::npos);
}

// A malformed frame can skip a seq too. Without a resync, its gap report is the
// only sign that the skipped message is lost.
TEST(WsSubscriptions, MalformedFrameThatSkipsASeqReportsTheGap) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	kalshi::WsMessage five = delta(3, 5);
	ASSERT_FALSE(registry.on_data(five, false).error.has_value());

	const Reaction malformed =
		registry.on_malformed(kalshi::detail::MalformedFrame{"orderbook_delta", 3, 7}, false);
	ASSERT_TRUE(malformed.gap.has_value());
	EXPECT_NE(malformed.gap->message.find("expected seq 6, got 7"), std::string::npos)
		<< malformed.gap->message;
	EXPECT_EQ(malformed.gap->subscription, book);
	EXPECT_EQ(malformed.gap->sid, 3);
	EXPECT_EQ(malformed.gap->seq, 7);
	ASSERT_TRUE(malformed.error.has_value());
	EXPECT_EQ(malformed.error->message, "Could not parse a orderbook_delta frame");
	EXPECT_EQ(malformed.error->seq, 7);
	EXPECT_TRUE(malformed.frames.empty());

	// A replayed malformed frame skips nothing and leaves seq 7 recorded.
	const Reaction replay =
		registry.on_malformed(kalshi::detail::MalformedFrame{"orderbook_delta", 3, 6}, false);
	EXPECT_FALSE(replay.gap.has_value());
	EXPECT_TRUE(replay.error.has_value());
	kalshi::WsMessage eight = delta(3, 8);
	EXPECT_FALSE(registry.on_data(eight, false).error.has_value());
}

TEST(WsSubscriptions, MalformedFrameGapRequestsOneResync) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	ASSERT_TRUE(registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames));
	registry.on_subscribed({2, "orderbook_delta", 3});
	kalshi::WsMessage five = delta(3, 5);
	ASSERT_FALSE(registry.on_data(five, true).error.has_value());

	const Reaction malformed =
		registry.on_malformed(kalshi::detail::MalformedFrame{"orderbook_delta", 3, 7}, true);
	ASSERT_TRUE(malformed.gap.has_value());
	EXPECT_NE(malformed.gap->message.find("expected seq 6, got 7"), std::string::npos)
		<< malformed.gap->message;
	EXPECT_TRUE(malformed.error.has_value());
	ASSERT_EQ(malformed.frames.size(), 1U);
	EXPECT_NE(malformed.frames[0].find(R"("action":"get_snapshot")"), std::string::npos);
}

// Trades have no snapshot to resync from, so only the gap report tells the
// caller a trade was missed.
TEST(WsSubscriptions, MalformedTradeFrameThatSkipsASeqReportsTheGap) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription trades =
		registry.subscribe(Channel::Trade, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "trade", 4});
	kalshi::ws::Update<kalshi::ws::Trade> trade;
	trade.sid = 4;
	trade.seq = 5;
	kalshi::WsMessage five = trade;
	ASSERT_FALSE(registry.on_data(five, true).error.has_value());

	const Reaction malformed =
		registry.on_malformed(kalshi::detail::MalformedFrame{"trade", 4, 7}, true);
	ASSERT_TRUE(malformed.gap.has_value());
	EXPECT_NE(malformed.gap->message.find("expected seq 6, got 7"), std::string::npos)
		<< malformed.gap->message;
	EXPECT_EQ(malformed.gap->subscription, trades);
	EXPECT_TRUE(malformed.error.has_value());
	EXPECT_TRUE(malformed.frames.empty());
}

// An `error` frame on a sequenced channel shares the data's seq, so a skip it
// reveals is reported alongside the server's error.
TEST(WsSubscriptions, SequencedErrorFrameThatSkipsASeqReportsTheGap) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	kalshi::WsMessage five = delta(3, 5);
	ASSERT_FALSE(registry.on_data(five, false).error.has_value());

	const Reaction failed = registry.on_error({std::nullopt, 3, 7, 17, "Internal error"}, false);
	ASSERT_TRUE(failed.gap.has_value());
	EXPECT_NE(failed.gap->message.find("expected seq 6, got 7"), std::string::npos)
		<< failed.gap->message;
	EXPECT_EQ(failed.gap->subscription, book);
	ASSERT_TRUE(failed.error.has_value());
	EXPECT_EQ(failed.error->code, 17);
	EXPECT_EQ(failed.error->message, "Internal error");
	EXPECT_TRUE(failed.frames.empty());

	kalshi::WsMessage eight = delta(3, 8);
	EXPECT_FALSE(registry.on_data(eight, false).error.has_value());
}

TEST(WsSubscriptions, MalformedListReplyPreservesSequenceGap) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 5});
	kalshi::WsMessage ten = delta(5, 10);
	ASSERT_FALSE(registry.on_data(ten, true).error.has_value());

	const std::int64_t list_id = registry.list_subscriptions(frames);
	const Reaction reply = registry.on_ok({list_id, 5, 12, "{}", 1234}, true);
	ASSERT_TRUE(reply.gap.has_value());
	EXPECT_NE(reply.gap->message.find("expected seq 11, got 12"), std::string::npos)
		<< reply.gap->message;
	EXPECT_EQ(reply.gap->subscription, book);
	EXPECT_EQ(reply.gap->sid, 5);
	EXPECT_EQ(reply.gap->seq, 12);
	ASSERT_TRUE(reply.error.has_value());
	EXPECT_EQ(reply.error->message, "Could not parse a list_subscriptions reply");
	EXPECT_EQ(reply.error->id, list_id);
	EXPECT_EQ(reply.error->sending_ts_ms, 1234);
	EXPECT_FALSE(reply.message.has_value());
	ASSERT_EQ(reply.frames.size(), 1U);
	EXPECT_NE(reply.frames[0].find(R"("action":"get_snapshot")"), std::string::npos);

	kalshi::WsMessage thirteen = delta(5, 13);
	EXPECT_FALSE(registry.on_data(thirteen, true).error.has_value());

	// A valid list reply with a gap still delivers the list and reports the gap.
	const std::int64_t second_list_id = registry.list_subscriptions(frames);
	const Reaction valid = registry.on_ok(
		{second_list_id, 5, 15, R"([{"channel":"orderbook_delta","sid":5}])", 1235}, true);
	EXPECT_FALSE(valid.gap.has_value());
	ASSERT_TRUE(valid.error.has_value());
	EXPECT_NE(valid.error->message.find("expected seq 14, got 15"), std::string::npos)
		<< valid.error->message;
	ASSERT_TRUE(valid.message.has_value());
	EXPECT_TRUE(std::holds_alternative<kalshi::ws::SubscriptionList>(*valid.message));
}

TEST(WsSubscriptions, ReplayedFrameAtMaxSequenceDoesNotReportGap) {
	constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	ASSERT_TRUE(registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames));
	registry.on_subscribed({2, "orderbook_delta", 9});

	kalshi::WsMessage prev = delta(9, kMax - 1);
	kalshi::WsMessage at_max = delta(9, kMax);
	kalshi::WsMessage replay = delta(9, kMax);
	EXPECT_FALSE(registry.on_data(prev, true).error.has_value());
	EXPECT_FALSE(registry.on_data(at_max, true).error.has_value());

	const Reaction dup_data = registry.on_data(replay, true);
	EXPECT_TRUE(dup_data.drop_data);
	EXPECT_FALSE(dup_data.error.has_value());
	EXPECT_TRUE(dup_data.frames.empty());

	const Reaction dup_ok = registry.on_ok({std::nullopt, 9, kMax}, true);
	EXPECT_FALSE(dup_ok.error.has_value());
	EXPECT_TRUE(dup_ok.frames.empty());

	// Wrapping past INT64_MAX still reports a gap.
	kalshi::WsMessage wrapped = delta(9, 1);
	const Reaction overflow = registry.on_data(wrapped, false);
	ASSERT_TRUE(overflow.error.has_value());
	EXPECT_NE(overflow.error->message.find("beyond INT64_MAX"), std::string::npos);
}

TEST(WsSubscriptions, EbattleReplayDoesNotAmplifyAcrossFlappingDrops) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription scores =
		registry.subscribe(Channel::EbattleScores, {}, true, frames).value();
	registry.on_subscribed({2, "ebattle_scores", 6});
	frames.clear();
	ASSERT_TRUE(registry
					.update(scores, {.action = UpdateAction::SubscribeMatches, .match_ids = {"m1"}},
							true, frames)
					.has_value());
	registry.on_ok({3, 6, std::nullopt, R"({"match_ids":["m1"]})"});

	for (int drop = 0; drop < 3; ++drop) {
		frames.clear();
		registry.on_connected(frames);
		ASSERT_EQ(frames.size(), 1U);
		const Reaction ack =
			registry.on_subscribed({id_of(frames[0]), "ebattle_scores", 10 + drop});
		// Only one SubscribeMatches replay is emitted, regardless of prior drops before ack.
		ASSERT_EQ(ack.frames.size(), 1U);
		EXPECT_NE(ack.frames[0].find(R"("match_ids":["m1"])"), std::string::npos);
	}
}

TEST(WsSubscriptions, MergeRemovesAllDuplicateEntriesAndOnOkReconcilesSecondaryLists) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_tickers = {"A", "A", "B"}}, false, frames)
			.value();
	ASSERT_TRUE(registry
					.update(ticker,
							{.market_tickers = {"A"}, .action = UpdateAction::DeleteMarkets}, false,
							frames)
					.has_value());
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(R"("market_tickers":["B"])"), std::string::npos) << frames[0];

	const kalshi::ws::Subscription indices =
		registry.subscribe(Channel::CfbenchmarksValue, {.index_ids = {"BRTI"}}, true, frames)
			.value();
	ASSERT_EQ(frames.size(), 2U);
	const kalshi::ws::Subscription scores =
		registry.subscribe(Channel::EbattleScores, {}, true, frames).value();
	ASSERT_EQ(frames.size(), 3U);
	registry.on_subscribed({id_of(frames[1]), "cfbenchmarks_value", 7});
	registry.on_subscribed({id_of(frames[2]), "ebattle_scores", 8});
	frames.clear();
	ASSERT_TRUE(registry
					.update(indices,
							{.action = UpdateAction::SubscribeIndices, .index_ids = {"all"}}, true,
							frames)
					.has_value());
	ASSERT_TRUE(registry
					.update(scores, {.action = UpdateAction::SubscribeMatches, .match_ids = {"m1"}},
							true, frames)
					.has_value());
	ASSERT_EQ(frames.size(), 2U);
	const Reaction idx_ok =
		registry.on_ok({id_of(frames[0]), 7, std::nullopt, R"({"index_ids":["all"]})"});
	ASSERT_TRUE(idx_ok.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Updated>(*idx_ok.message).index_ids,
			  (std::vector<std::string>{"all"}));
	const Reaction match_ok =
		registry.on_ok({id_of(frames[1]), 8, std::nullopt, R"({"match_ids":["all"]})"});
	ASSERT_TRUE(match_ok.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Updated>(*match_ok.message).match_ids,
			  (std::vector<std::string>{"all"}));

	frames.clear();
	registry.on_connected(frames);
	EXPECT_NE(frames[1].find(R"("index_ids":["BRTI","all"])"), std::string::npos) << frames[1];
	const Reaction score_ack = registry.on_subscribed({id_of(frames[2]), "ebattle_scores", 11});
	ASSERT_EQ(score_ack.frames.size(), 1U);
	EXPECT_NE(score_ack.frames[0].find(R"("match_ids":["m1","all"])"), std::string::npos);
}

TEST(WsSubscriptions, PythPreservesExplicitUnderlyingsThroughAllMode) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription pyth =
		registry
			.subscribe(Channel::PythValue, {.underlying_tickers = {"Metal.XAU/USD"}}, true, frames)
			.value();
	ASSERT_EQ(frames.size(), 1U);
	registry.on_subscribed({id_of(frames[0]), "pyth_value", 5});
	frames.clear();

	ASSERT_TRUE(
		registry
			.update(pyth,
					{.action = UpdateAction::SubscribeUnderlyings, .underlying_tickers = {"all"}},
					true, frames)
			.has_value());
	ASSERT_EQ(frames.size(), 1U);
	const Reaction all_ok =
		registry.on_ok({id_of(frames[0]), 5, std::nullopt, R"({"underlying_tickers":["all"]})"});
	ASSERT_TRUE(all_ok.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Updated>(*all_ok.message).underlying_tickers,
			  (std::vector<std::string>{"all"}));

	frames.clear();
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(R"("underlying_tickers":["Metal.XAU/USD","all"])"), std::string::npos)
		<< frames[0];
	registry.on_subscribed({id_of(frames[0]), "pyth_value", 6});
	frames.clear();

	ASSERT_TRUE(
		registry
			.update(pyth,
					{.action = UpdateAction::UnsubscribeUnderlyings, .underlying_tickers = {"all"}},
					true, frames)
			.has_value());
	ASSERT_EQ(frames.size(), 1U);
	registry.on_ok({id_of(frames[0]), 6, std::nullopt, "{}"});

	frames.clear();
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(R"("underlying_tickers":["Metal.XAU/USD"])"), std::string::npos)
		<< frames[0];
}

TEST(WsSubscriptions, TerminalErrorGapDoesNotRequestSnapshotAndMismatchedIdsAreIgnored) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_tickers = {"KXA"}}, true, frames)
			.value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	kalshi::WsMessage first = delta(3, 1);
	ASSERT_FALSE(registry.on_data(first, true).error.has_value());

	ASSERT_TRUE(registry
					.update(book, {.market_tickers = {"KXB"}, .action = UpdateAction::AddMarkets},
							true,
							frames)
					.has_value()); // id 3 (mutating AddMarkets)

	// Stray subscribed/unsubscribed referencing Update command id 3 must not consume command 3.
	(void)registry.on_subscribed({3, "ticker", 99});
	(void)registry.on_unsubscribed({3, 99, std::nullopt});
	// Data frame with unknown sid 99 carrying Update command id 3 must not erase command 3.
	kalshi::ws::Update<kalshi::ws::OrderbookDelta> orphan;
	orphan.sid = 99;
	orphan.seq = 1;
	orphan.id = 3;
	kalshi::WsMessage orphan_msg{orphan};
	EXPECT_TRUE(registry.on_data(orphan_msg, true).drop_data);
	// Data frame on sid 3 echoing AddMarkets id 3 must not complete the AddMarkets command.
	kalshi::ws::Update<kalshi::ws::OrderbookDelta> tagged;
	tagged.sid = 3;
	tagged.seq = 2;
	tagged.id = 3;
	kalshi::WsMessage tagged_msg{tagged};
	EXPECT_FALSE(registry.on_data(tagged_msg, true).error.has_value());
	EXPECT_TRUE(
		registry.on_ok({3, 3, 3, R"({"market_tickers":["KXA","KXB"]})"}).message.has_value());

	// Terminal buffer-overflow error (code 25) with skipped seq reports gap without get_snapshot.
	const Reaction fatal = registry.on_error({std::nullopt, 3, 6, 25, "Slow consumer"}, true);
	ASSERT_TRUE(fatal.gap.has_value());
	EXPECT_EQ(fatal.gap->subscription, book);
	ASSERT_TRUE(fatal.error.has_value());
	EXPECT_EQ(fatal.error->code, 25);
	EXPECT_TRUE(fatal.frames.empty());
	EXPECT_TRUE(registry.subscriptions().empty());
}

TEST(WsSubscriptions, OutOfRangeUpdateActionIsRejected) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_ticker = "KXA"}, true, frames).value();
	expect_invalid(
		registry.update(ticker, {.action = static_cast<UpdateAction>(99)}, true, frames));
}

// A subscription receives only its channel's messages. Anything else on its sid
// is dropped with an error and leaves the subscription's sequence alone.
TEST(WsSubscriptions, DataOfAnotherChannelIsDroppedAndKeepsTheSequence) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "KXA"}, true, frames).value();
	registry.on_subscribed({id_of(frames.back()), "orderbook_delta", 3});
	kalshi::WsMessage one = delta(3, 1);
	kalshi::WsMessage two = delta(3, 2);
	ASSERT_FALSE(registry.on_data(one, true).error.has_value());
	ASSERT_FALSE(registry.on_data(two, true).error.has_value());

	kalshi::ws::Update<kalshi::ws::Trade> trade;
	trade.sid = 3;
	trade.seq = 50;
	kalshi::WsMessage foreign = trade;
	const Reaction dropped = registry.on_data(foreign, true);
	EXPECT_TRUE(dropped.drop_data);
	ASSERT_TRUE(dropped.error.has_value());
	EXPECT_EQ(dropped.error->subscription, book);
	EXPECT_EQ(dropped.error->sid, 3);
	EXPECT_EQ(dropped.error->seq, 50);
	EXPECT_NE(dropped.error->message.find("orderbook_delta"), std::string::npos)
		<< dropped.error->message;
	EXPECT_TRUE(dropped.frames.empty());
	EXPECT_EQ(std::get<kalshi::ws::Update<kalshi::ws::Trade>>(foreign).subscription, 0);

	kalshi::WsMessage three = delta(3, 3);
	EXPECT_FALSE(registry.on_data(three, true).error.has_value());
	kalshi::WsMessage ten = delta(3, 10);
	const Reaction gap = registry.on_data(ten, false);
	ASSERT_TRUE(gap.error.has_value());
	EXPECT_NE(gap.error->message.find("expected seq 4, got 10"), std::string::npos)
		<< gap.error->message;
}

TEST(WsSubscriptions, EachChannelAcceptsOnlyItsOwnMessages) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	ASSERT_TRUE(registry.subscribe(Channel::Trade, {.market_ticker = "KXA"}, true, frames));
	ASSERT_TRUE(registry.on_subscribed({id_of(frames.back()), "trade", 11}).message);
	ASSERT_TRUE(registry.subscribe(Channel::MarketLifecycleV2, {}, true, frames));
	ASSERT_TRUE(registry.on_subscribed({id_of(frames.back()), "market_lifecycle_v2", 12}).message);
	ASSERT_TRUE(registry.subscribe(Channel::MultivariateMarketLifecycle, {}, true, frames));
	ASSERT_TRUE(registry.on_subscribed({id_of(frames.back()), "multivariate_market_lifecycle", 13})
					.message);
	ASSERT_TRUE(registry.subscribe(Channel::CoverMarketLifecycle, {}, true, frames));
	ASSERT_TRUE(
		registry.on_subscribed({id_of(frames.back()), "cover_market_lifecycle", 14}).message);

	kalshi::ws::Update<kalshi::ws::Ticker> ticker;
	ticker.sid = 11;
	kalshi::WsMessage on_trades = ticker;
	EXPECT_TRUE(registry.on_data(on_trades, false).drop_data);

	// event_lifecycle belongs to all three lifecycle channels.
	for (const std::int64_t sid : {12, 13, 14}) {
		kalshi::ws::Update<kalshi::ws::EventLifecycle> event;
		event.sid = sid;
		event.seq = 1;
		kalshi::WsMessage message = event;
		const Reaction reaction = registry.on_data(message, false);
		EXPECT_FALSE(reaction.drop_data) << sid;
		EXPECT_FALSE(reaction.error.has_value()) << sid;
	}
	kalshi::ws::Update<kalshi::ws::CoverMarketLifecycle> cover;
	cover.sid = 14;
	cover.seq = 2;
	kalshi::WsMessage on_cover = cover;
	const Reaction cover_reaction = registry.on_data(on_cover, false);
	EXPECT_FALSE(cover_reaction.drop_data);
	EXPECT_FALSE(cover_reaction.error.has_value());

	cover.sid = 13;
	kalshi::WsMessage cover_on_multivariate = cover;
	EXPECT_TRUE(registry.on_data(cover_on_multivariate, false).drop_data);

	kalshi::ws::Update<kalshi::ws::MarketMetadataUpdated> metadata;
	metadata.sid = 13;
	metadata.seq = 2;
	kalshi::WsMessage on_multivariate = metadata;
	EXPECT_TRUE(registry.on_data(on_multivariate, false).drop_data);
}

// subscribe names one channel, so a confirmation of another is not this subscription's.
TEST(WsSubscriptions, AConfirmationOfAnotherChannelFailsTheSubscribe) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_ticker = "KXA"}, true, frames).value();
	const std::int64_t asked = id_of(frames.back());

	const Reaction wrong = registry.on_subscribed({asked, "trade", 5});
	EXPECT_FALSE(wrong.message.has_value());
	ASSERT_TRUE(wrong.error.has_value());
	EXPECT_EQ(wrong.error->subscription, ticker);
	EXPECT_EQ(wrong.error->sid, 5);
	EXPECT_EQ(wrong.error->id, asked);
	EXPECT_NE(wrong.error->message.find("trade"), std::string::npos) << wrong.error->message;
	// The server's subscription is ended; nothing here wants it.
	ASSERT_EQ(wrong.frames.size(), 1U);
	EXPECT_NE(wrong.frames[0].find(R"("cmd":"unsubscribe","params":{"sids":[5]})"),
			  std::string::npos)
		<< wrong.frames[0];
	EXPECT_TRUE(registry.subscriptions().empty());

	kalshi::ws::Update<kalshi::ws::Trade> trade;
	trade.sid = 5;
	trade.seq = 1;
	kalshi::WsMessage message = trade;
	EXPECT_TRUE(registry.on_data(message, false).drop_data);

	// A channel this SDK version does not know is not the one asked for either.
	const kalshi::ws::Subscription fills =
		registry.subscribe(Channel::Fill, {}, true, frames).value();
	const std::int64_t command = id_of(frames.back());
	const Reaction unknown = registry.on_subscribed({command, "fill_v2", 6});
	ASSERT_TRUE(unknown.error.has_value());
	EXPECT_EQ(unknown.error->subscription, fills);
}

// A malformed frame of another channel's type does not move the sequence or
// resync the subscription that owns its sid.
TEST(WsSubscriptions, MalformedFrameOfAnotherChannelLeavesTheSubscriptionAlone) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	ASSERT_TRUE(
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "KXA"}, true, frames));
	registry.on_subscribed({id_of(frames.back()), "orderbook_delta", 3});
	kalshi::WsMessage one = delta(3, 1);
	kalshi::WsMessage two = delta(3, 2);
	ASSERT_FALSE(registry.on_data(one, true).error.has_value());
	ASSERT_FALSE(registry.on_data(two, true).error.has_value());

	const Reaction foreign =
		registry.on_malformed(kalshi::detail::MalformedFrame{"trade", 3, 50}, true);
	ASSERT_TRUE(foreign.error.has_value());
	EXPECT_FALSE(foreign.error->subscription.has_value());
	EXPECT_FALSE(foreign.gap.has_value());
	EXPECT_TRUE(foreign.frames.empty());

	kalshi::WsMessage ten = delta(3, 10);
	const Reaction gap = registry.on_data(ten, false);
	ASSERT_TRUE(gap.error.has_value());
	EXPECT_NE(gap.error->message.find("expected seq 3, got 10"), std::string::npos)
		<< gap.error->message;

	// A malformed frame of its own channel still resyncs it.
	const Reaction own =
		registry.on_malformed(kalshi::detail::MalformedFrame{"orderbook_snapshot", 3, 11}, true);
	EXPECT_FALSE(own.frames.empty());
}

// A confirmation that fails to parse is reported against the subscribe its `id`
// answers. Its sid is not yet that subscription's, so it resyncs nothing.
TEST(WsSubscriptions, MalformedConfirmationNamesTheSubscriptionItAnswers) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "KXA"}, true, frames).value();
	registry.on_subscribed({id_of(frames.back()), "orderbook_delta", 5});
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_ticker = "KXB"}, true, frames).value();
	const std::int64_t command = id_of(frames.back());
	frames.clear();

	const Reaction malformed = registry.on_malformed(
		kalshi::detail::MalformedFrame{"subscribed", 5, std::nullopt, command}, true);
	ASSERT_TRUE(malformed.error.has_value());
	EXPECT_EQ(malformed.error->subscription, ticker);
	EXPECT_EQ(malformed.error->sid, 5);
	EXPECT_EQ(malformed.error->id, command);
	EXPECT_FALSE(malformed.gap.has_value());
	EXPECT_TRUE(malformed.frames.empty());
	EXPECT_NE(malformed.error->subscription, book);

	// The subscribe still waits for its confirmation.
	const Reaction confirmed = registry.on_subscribed({command, "ticker", 6});
	ASSERT_TRUE(confirmed.message.has_value());
}

TEST(WsSubscriptions, RejectsDuplicateSubscribeOnEveryChannelAndUnknownUserFilter) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::Result<kalshi::ws::Subscription> ticker =
		registry.subscribe(Channel::Ticker, {.market_ticker = "KXA"}, true, frames);
	ASSERT_TRUE(ticker.has_value());
	frames.clear();
	const kalshi::Result<kalshi::ws::Subscription> duplicate =
		registry.subscribe(Channel::Ticker, {.market_ticker = "KXB"}, true, frames);
	ASSERT_FALSE(duplicate.has_value());
	EXPECT_EQ(duplicate.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_TRUE(frames.empty());

	// Unknown user_filter is rejected instead of serializing "".
	const kalshi::Result<kalshi::ws::Subscription> bad_filter = registry.subscribe(
		Channel::Communications, {.user_filter = kalshi::ws::UserFilter::Unknown}, true, frames);
	ASSERT_FALSE(bad_filter.has_value());
	EXPECT_EQ(bad_filter.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_TRUE(frames.empty());

	// Unset is the spec's "" (its default), a valid value.
	const kalshi::Result<kalshi::ws::Subscription> unset_filter = registry.subscribe(
		Channel::Communications, {.user_filter = kalshi::ws::UserFilter::Unset}, true, frames);
	ASSERT_TRUE(unset_filter.has_value()) << unset_filter.error().message;
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(R"("user_filter":"")"), std::string::npos) << frames[0];
}

// Only update_subscription and list_subscriptions are answered with `ok`. An
// `ok` carrying another command's id must leave that command waiting.
TEST(WsSubscriptions, OkRepliesLeaveSubscribeAndUnsubscribeCommandsInFlight) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_ticker = "KXA"}, true, frames).value();
	const std::int64_t subscribe_id = id_of(frames.back());
	frames.clear();
	EXPECT_FALSE(registry.on_ok({subscribe_id, std::nullopt}).message.has_value());
	const Reaction confirmed = registry.on_subscribed({subscribe_id, "ticker", 5});
	ASSERT_TRUE(confirmed.message.has_value());
	EXPECT_TRUE(confirmed.frames.empty()); // no unsubscribe for an unowned sid

	ASSERT_TRUE(registry.unsubscribe(ticker, frames).has_value());
	const std::int64_t unsubscribe_id = id_of(frames.back());
	frames.clear();
	EXPECT_FALSE(registry.on_ok({unsubscribe_id, 5}).message.has_value());
	// The server refuses the unsubscribe, so the subscription is active again.
	(void)registry.on_error({unsubscribe_id, 5, std::nullopt, 9, "refused", std::nullopt}, false);
	ASSERT_TRUE(registry.unsubscribe(ticker, frames).has_value());
	ASSERT_EQ(frames.size(), 1U);
	EXPECT_NE(frames[0].find(R"("cmd":"unsubscribe")"), std::string::npos) << frames[0];
}

TEST(WsSubscriptions, ExplicitEmptyOkListClearsServerPrunedMarkets) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_tickers = {"M1", "M2"}}, true, frames)
			.value();
	registry.on_subscribed({id_of(frames.back()), "orderbook_delta", 5});
	frames.clear();

	// M1 was pruned on the server; deleting M2 returns explicit [].
	ASSERT_TRUE(registry.update(
		book, {.market_tickers = {"M2"}, .action = UpdateAction::DeleteMarkets}, true, frames));
	const std::int64_t cmd = id_of(frames.back());
	registry.on_ok({cmd, 5, std::nullopt, R"({"market_tickers":[]})"});

	// Reconnecting should not resubscribe to determined M1.
	frames.clear();
	registry.on_disconnected();
	registry.on_connected(frames);
	EXPECT_TRUE(frames.empty());

	// Requesting a snapshot while connected with no active markets fails locally.
	const kalshi::Result<void> snap = registry.update(
		book, {.market_tickers = {"M1"}, .action = UpdateAction::GetSnapshot}, true, frames);
	ASSERT_FALSE(snap.has_value());
	EXPECT_EQ(snap.error().code, kalshi::ErrorCode::InvalidRequest);
	EXPECT_TRUE(frames.empty());
}

TEST(WsSubscriptions, PreConnectListQueryRunsAfterConfirmationAndUnsentDeleteLeavesSelectorFree) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription pyth =
		registry.subscribe(Channel::PythValue, {}, false, frames).value();
	ASSERT_TRUE(registry.update(pyth, {.action = UpdateAction::UnderlyingList}, false, frames));
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 1U);
	const Reaction ack = registry.on_subscribed({id_of(frames.back()), "pyth_value", 9});
	ASSERT_EQ(ack.frames.size(), 1U);
	EXPECT_NE(ack.frames[0].find(R"("action":"underlying_list")"), std::string::npos)
		<< ack.frames[0];

	// Deleting a ticker from an unfiltered unsent Ticker subscription does not lock its selector.
	SubscriptionRegistry ticker_reg;
	std::vector<std::string> ticker_frames;
	const kalshi::ws::Subscription ticker =
		ticker_reg.subscribe(Channel::Ticker, {}, false, ticker_frames).value();
	ASSERT_TRUE(ticker_reg.update(ticker,
								  {.market_ticker = "M1", .action = UpdateAction::DeleteMarkets},
								  false, ticker_frames));
	ASSERT_TRUE(ticker_reg.update(
		ticker, {.market_id = "uuid-1", .action = UpdateAction::AddMarkets}, false, ticker_frames));
}

TEST(WsSubscriptions, IdlessConfirmationActivatesThePendingSubscribeOnItsChannel) {
	// A confirmation's `id` is optional, and a channel has one subscription here.
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_ticker = "BTC"}, true, frames).value();
	ASSERT_TRUE(registry.subscribe(Channel::Trade, {}, true, frames));

	const Reaction confirmed = registry.on_subscribed({std::nullopt, "ticker", 7});
	EXPECT_TRUE(confirmed.frames.empty());
	EXPECT_FALSE(confirmed.error.has_value());
	ASSERT_TRUE(confirmed.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Subscribed>(*confirmed.message).subscription, ticker);
	kalshi::ws::Update<kalshi::ws::Ticker> update;
	update.sid = 7;
	kalshi::WsMessage data = update;
	EXPECT_FALSE(registry.on_data(data, true).drop_data);

	// The reply with the id comes too late to change anything.
	const Reaction late = registry.on_subscribed({2, "ticker", 7});
	EXPECT_TRUE(late.frames.empty());
	EXPECT_FALSE(late.message.has_value());

	// With nothing pending on its channel, the server's subscription is ended.
	const Reaction stray = registry.on_subscribed({std::nullopt, "fill", 9});
	ASSERT_EQ(stray.frames.size(), 1U);
	EXPECT_NE(stray.frames[0].find(R"("sids":[9])"), std::string::npos) << stray.frames[0];
}

TEST(WsSubscriptions, OptionsOfOtherChannelsAreRejected) {
	// Kalshi accepts these on other channels and ignores them.
	struct Case {
		Channel channel;
		kalshi::ws::SubscribeParams params;
	};
	const std::vector<Case> rejected{
		{Channel::Ticker, {.market_ticker = "A", .use_yes_price = true}},
		{Channel::Ticker,
		 {.market_ticker = "A", .update_interval_ms = kalshi::ws::UpdateIntervalMs::V100}},
		{Channel::Communications, {.update_interval_ms = kalshi::ws::UpdateIntervalMs::V0}},
		{Channel::Ticker, {.market_ticker = "A", .user_filter = kalshi::ws::UserFilter::Self}},
		{Channel::Trade, {.shard_factor = 4, .shard_key = 1}},
		{Channel::Ticker, {.market_ticker = "A", .index_ids = {"BRTI"}}},
		{Channel::PythValue, {.index_ids = {"BRTI"}}},
		{Channel::CfbenchmarksValue, {.underlying_tickers = {"Metal.XAU/USD"}}},
		{Channel::OrderbookDelta, {.market_ticker = "A", .send_initial_snapshot = true}},
	};
	for (const Case& item : rejected) {
		SubscriptionRegistry registry;
		std::vector<std::string> frames;
		const kalshi::Result<kalshi::ws::Subscription> result =
			registry.subscribe(item.channel, item.params, true, frames);
		ASSERT_FALSE(result.has_value()) << kalshi::ws::to_string(item.channel);
		EXPECT_EQ(result.error().code, kalshi::ErrorCode::InvalidRequest);
		EXPECT_TRUE(frames.empty());
	}

	const std::vector<Case> accepted{
		{Channel::OrderbookDelta,
		 {.market_ticker = "A",
		  .use_yes_price = true,
		  .update_interval_ms = kalshi::ws::UpdateIntervalMs::V100}},
		{Channel::Communications,
		 {.user_filter = kalshi::ws::UserFilter::Self, .shard_factor = 4, .shard_key = 3}},
		{Channel::CfbenchmarksValue5hz, {.index_ids = {"BRTI"}}},
		{Channel::PythValue, {.underlying_tickers = {"Metal.XAU/USD"}}},
		{Channel::Ticker, {.market_ticker = "A", .send_initial_snapshot = true}},
	};
	for (const Case& item : accepted) {
		SubscriptionRegistry registry;
		std::vector<std::string> frames;
		EXPECT_TRUE(registry.subscribe(item.channel, item.params, true, frames).has_value())
			<< kalshi::ws::to_string(item.channel);
	}

	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	EXPECT_FALSE(registry
					 .update(book,
							 {.market_ticker = "B",
							  .send_initial_snapshot = true,
							  .action = kalshi::ws::UpdateAction::AddMarkets},
							 true, frames)
					 .has_value());
}

TEST(WsSubscriptions, ReplyListsKeepEachEntryOnce) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription ticker =
		registry.subscribe(Channel::Ticker, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "ticker", 4});
	ASSERT_TRUE(registry.update(
		ticker, {.market_tickers = {"B"}, .action = kalshi::ws::UpdateAction::AddMarkets}, true,
		frames));
	const Reaction ok =
		registry.on_ok({3, 4, std::nullopt, R"({"market_tickers":["A","","B","A"]})"});
	ASSERT_TRUE(ok.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Updated>(*ok.message).market_tickers,
			  (std::vector<std::string>{"A", "B"}));

	const kalshi::ws::Subscription indices =
		registry.subscribe(Channel::CfbenchmarksValue, {.index_ids = {"BRTI"}}, true, frames)
			.value();
	registry.on_subscribed({5, "cfbenchmarks_value", 6});
	ASSERT_TRUE(registry.update(
		indices, {.action = kalshi::ws::UpdateAction::SubscribeIndices, .index_ids = {"ETH"}}, true,
		frames));
	registry.on_ok({6, 6, std::nullopt, R"({"index_ids":["","BRTI","BRTI","ETH"]})"});

	frames.clear();
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 2U);
	EXPECT_NE(frames[0].find(R"("market_tickers":["A","B"]})"), std::string::npos) << frames[0];
	EXPECT_NE(frames[1].find(R"("index_ids":["BRTI","ETH"]})"), std::string::npos) << frames[1];
}

TEST(WsSubscriptions, AReplyNamingAnotherSubscriptionChangesNeither) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription a =
		registry.subscribe(Channel::Ticker, {.market_ticker = "KXA"}, true, frames).value();
	registry.on_subscribed({2, "ticker", 5});
	ASSERT_TRUE(
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "KXB"}, true, frames));
	registry.on_subscribed({4, "orderbook_delta", 9});
	kalshi::WsMessage b10 = delta(9, 10);
	ASSERT_FALSE(registry.on_data(b10, true).error.has_value());

	ASSERT_TRUE(registry.update(
		a, {.market_ticker = "KXC", .action = kalshi::ws::UpdateAction::AddMarkets}, true, frames));
	const std::int64_t add = id_of(frames.back());
	// It answers A's update but names B's sid, seq, and markets.
	const Reaction crossed =
		registry.on_ok({add, 9, 50, R"({"market_tickers":["KXB","KXZZ"]})"}, true);
	EXPECT_FALSE(crossed.message.has_value());
	EXPECT_FALSE(crossed.gap.has_value());
	EXPECT_TRUE(crossed.frames.empty());
	ASSERT_TRUE(crossed.error.has_value());
	EXPECT_EQ(crossed.error->subscription, a);

	ASSERT_TRUE(registry.update(
		a, {.market_ticker = "KXD", .action = kalshi::ws::UpdateAction::AddMarkets}, true, frames));
	const Reaction crossed_error =
		registry.on_error({id_of(frames.back()), 9, 70, 2, "Params required"}, true);
	EXPECT_FALSE(crossed_error.gap.has_value());
	EXPECT_TRUE(crossed_error.frames.empty());

	// B's sequence never moved, and A's update still waits for its own reply.
	kalshi::WsMessage b11 = delta(9, 11);
	EXPECT_FALSE(registry.on_data(b11, true).error.has_value());
	const Reaction real =
		registry.on_ok({add, 5, std::nullopt, R"({"market_tickers":["KXA","KXC"]})"});
	ASSERT_TRUE(real.message.has_value());
	frames.clear();
	registry.on_connected(frames);
	ASSERT_EQ(frames.size(), 2U);
	EXPECT_NE(frames[0].find(R"("market_tickers":["KXA","KXC"]})"), std::string::npos) << frames[0];
	EXPECT_NE(frames[1].find(R"("market_ticker":"KXB")"), std::string::npos) << frames[1];
}

TEST(WsSubscriptions, AReplyWithAnUnownedSidStillAnswersItsCommand) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription a =
		registry.subscribe(Channel::Ticker, {.market_ticker = "KXA"}, true, frames).value();
	registry.on_subscribed({2, "ticker", 5});
	ASSERT_TRUE(registry.update(
		a, {.market_ticker = "KXC", .action = kalshi::ws::UpdateAction::AddMarkets}, true, frames));
	const Reaction ok = registry.on_ok(
		{id_of(frames.back()), 99, std::nullopt, R"({"market_tickers":["KXA","KXC"]})"});
	EXPECT_FALSE(ok.error.has_value());
	ASSERT_TRUE(ok.message.has_value());
	EXPECT_EQ(std::get<kalshi::ws::Updated>(*ok.message).market_tickers,
			  (std::vector<std::string>{"KXA", "KXC"}));
}

TEST(WsSubscriptions, AGapAtAnUpdateReplyResyncsTheMarketsItConfirmed) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_tickers = {"A", "B"}}, true, frames)
			.value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	kalshi::WsMessage first = delta(3, 1);
	ASSERT_FALSE(registry.on_data(first, true).error.has_value());

	ASSERT_TRUE(registry.update(
		book, {.market_ticker = "B", .action = kalshi::ws::UpdateAction::DeleteMarkets}, true,
		frames));
	const Reaction deleted =
		registry.on_ok({id_of(frames.back()), 3, 5, R"({"market_tickers":["A"]})"}, true);
	ASSERT_TRUE(deleted.error.has_value());
	ASSERT_EQ(deleted.frames.size(), 1U);
	EXPECT_NE(deleted.frames[0].find(R"("market_tickers":["A"],"action":"get_snapshot")"),
			  std::string::npos)
		<< deleted.frames[0];

	ASSERT_TRUE(registry.update(
		book, {.market_ticker = "C", .action = kalshi::ws::UpdateAction::AddMarkets}, true,
		frames));
	const Reaction added = registry.on_ok(
		{id_of(frames.back()), std::nullopt, 8, R"({"market_tickers":["A","C"]})"}, true);
	ASSERT_EQ(added.frames.size(), 1U);
	EXPECT_NE(added.frames[0].find(R"("market_tickers":["A","C"],"action":"get_snapshot")"),
			  std::string::npos)
		<< added.frames[0];
}

TEST(WsSubscriptions, ASidlessReplysSeqBelongsToTheSubscriptionItAnswers) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	kalshi::WsMessage first = delta(3, 1);
	ASSERT_FALSE(registry.on_data(first, true).error.has_value());

	ASSERT_TRUE(registry.update(
		book, {.market_ticker = "B", .action = kalshi::ws::UpdateAction::AddMarkets}, true,
		frames));
	frames.clear();
	const Reaction ok = registry.on_ok({3, std::nullopt, 5}, true);
	ASSERT_TRUE(ok.message.has_value());
	ASSERT_TRUE(ok.error.has_value()); // seq 2 to 4 were missed
	EXPECT_EQ(ok.error->subscription, book);
	EXPECT_EQ(ok.frames.size(), 1U); // the snapshot request

	ASSERT_TRUE(registry.update(
		book, {.market_ticker = "B", .action = kalshi::ws::UpdateAction::DeleteMarkets}, true,
		frames));
	const Reaction rejected = registry.on_error({id_of(frames.back()), std::nullopt, 8, 2, ""});
	ASSERT_TRUE(rejected.gap.has_value()); // seq 6 and 7 were missed
	EXPECT_EQ(rejected.gap->subscription, book);
}

TEST(WsSubscriptions, DataCompletesOnlyItsOwnSubscriptionsRequests) {
	SubscriptionRegistry registry;
	std::vector<std::string> frames;
	const kalshi::ws::Subscription book =
		registry.subscribe(Channel::OrderbookDelta, {.market_ticker = "A"}, true, frames).value();
	registry.on_subscribed({2, "orderbook_delta", 3});
	ASSERT_TRUE(registry.subscribe(Channel::Ticker, {.market_ticker = "T"}, true, frames));
	registry.on_subscribed({4, "ticker", 5});
	ASSERT_TRUE(registry.update(
		book, {.market_ticker = "A", .action = kalshi::ws::UpdateAction::GetSnapshot}, true,
		frames));
	const std::int64_t snapshot = id_of(frames.back());

	kalshi::ws::Update<kalshi::ws::Ticker> stray;
	stray.sid = 5;
	stray.id = snapshot;
	kalshi::WsMessage data = stray;
	ASSERT_FALSE(registry.on_data(data, true).drop_data);

	// The request is still in flight, so its error names the orderbook.
	const Reaction error = registry.on_error({snapshot, std::nullopt, std::nullopt, 1, "x"});
	ASSERT_TRUE(error.error.has_value());
	EXPECT_EQ(error.error->subscription, book);
}
