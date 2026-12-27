#include "subscriptions.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>

#include "wire.hpp"

namespace kalshi::detail {

namespace {

constexpr std::int64_t kMaxSeq = std::numeric_limits<std::int64_t>::max();

template <typename T>
struct IsUpdate : std::false_type {};

template <typename Msg>
struct IsUpdate<ws::Update<Msg>> : std::true_type {};

// Adds missing values or removes every copy of listed values in O(N + M).
void merge(std::vector<std::string>& list, const std::vector<std::string>& values,
		   const std::optional<std::string>& single, bool add) {
	if (add) {
		const std::size_t incoming = values.size() + (single ? 1U : 0U);
		if (incoming == 0) {
			return;
		}
		// Reserve before building `seen` so short-string (SSO) buffers inside `list` never move.
		list.reserve(list.size() + incoming);
		std::unordered_set<std::string_view> seen;
		seen.reserve(list.size() + incoming);
		for (const std::string& existing : list) {
			seen.insert(existing);
		}
		const auto append_unique = [&list, &seen](const std::string& value) {
			if (seen.find(value) == seen.end()) {
				list.push_back(value);
				seen.insert(list.back());
			}
		};
		for (const std::string& value : values) {
			append_unique(value);
		}
		if (single) {
			append_unique(*single);
		}
		return;
	}
	if (values.empty() && !single) {
		return;
	}
	std::unordered_set<std::string_view> remove_set;
	remove_set.reserve(values.size() + (single ? 1U : 0U));
	for (const std::string& value : values) {
		remove_set.insert(value);
	}
	if (single) {
		remove_set.insert(*single);
	}
	std::erase_if(list,
				  [&remove_set](const std::string& item) { return remove_set.contains(item); });
}

bool is_all_mode_reply(const std::vector<std::string>& items) noexcept {
	return items.size() == 1 && items.front() == "all";
}

void reconcile_list(std::vector<std::string>& stored, const std::vector<std::string>& reply,
					bool has_reply, const std::vector<std::string>& delta, bool add) {
	if (!has_reply) {
		merge(stored, delta, std::nullopt, add);
	} else if (is_all_mode_reply(reply)) {
		// Servers in all-mode echo ["all"] while preserving explicit entries underneath.
		merge(stored, delta, std::nullopt, add);
		merge(stored, reply, std::nullopt, true);
	} else {
		stored = reply;
	}
}

// Keeps the parameters a resubscribe sends in step with confirmed updates.
void apply(ws::SubscribeParams& params, const ws::UpdateSubscriptionParams& update) {
	switch (update.action) {
		case ws::UpdateAction::AddMarkets:
		case ws::UpdateAction::DeleteMarkets: {
			if (params.market_ticker) {
				params.market_tickers.insert(params.market_tickers.begin(), *params.market_ticker);
				params.market_ticker.reset();
			}
			if (params.market_id) {
				params.market_ids.insert(params.market_ids.begin(), *params.market_id);
				params.market_id.reset();
			}
			const bool add = update.action == ws::UpdateAction::AddMarkets;
			merge(params.market_tickers, update.market_tickers, update.market_ticker, add);
			merge(params.market_ids, update.market_ids, update.market_id, add);
			break;
		}
		case ws::UpdateAction::SubscribeIndices:
		case ws::UpdateAction::UnsubscribeIndices:
			merge(params.index_ids, update.index_ids, std::nullopt,
				  update.action == ws::UpdateAction::SubscribeIndices);
			break;
		case ws::UpdateAction::SubscribeUnderlyings:
		case ws::UpdateAction::UnsubscribeUnderlyings:
			merge(params.underlying_tickers, update.underlying_tickers, std::nullopt,
				  update.action == ws::UpdateAction::SubscribeUnderlyings);
			break;
		default:
			break; // snapshots and lists leave the subscription as it is
	}
}

bool has_markets(const ws::SubscribeParams& params) {
	return params.market_ticker || !params.market_tickers.empty() || params.market_id ||
		   !params.market_ids.empty();
}

/// Actions that change what a subscription receives, as opposed to requests
/// such as get_snapshot and the list actions, whose replies go to the
/// connection that asked.
bool changes_subscription(ws::UpdateAction action) {
	switch (action) {
		case ws::UpdateAction::AddMarkets:
		case ws::UpdateAction::DeleteMarkets:
		case ws::UpdateAction::SubscribeIndices:
		case ws::UpdateAction::UnsubscribeIndices:
		case ws::UpdateAction::SubscribeUnderlyings:
		case ws::UpdateAction::UnsubscribeUnderlyings:
		case ws::UpdateAction::SubscribeMatches:
		case ws::UpdateAction::UnsubscribeMatches:
			return true;
		default:
			return false;
	}
}

Error invalid_request(std::string message) {
	return Error{ErrorCode::InvalidRequest, std::move(message), 0, {}};
}

bool is_empty(const std::string& value) {
	return value.empty();
}

/// Checks a command's market selectors and returns the kind it uses. Kalshi
/// selects markets by ID only on the ticker channel. Elsewhere an ID filter is
/// acknowledged but selects nothing, so an orderbook would never receive its
/// snapshots. The spec makes the four selectors mutually exclusive, and an
/// empty ticker or ID selects no market.
template <typename Params>
Result<MarketSelector> check_selectors(ws::Channel channel, const Params& params) {
	const bool ticker = params.market_ticker.has_value();
	const bool tickers = !params.market_tickers.empty();
	const bool id = params.market_id.has_value();
	const bool ids = !params.market_ids.empty();
	if (channel != ws::Channel::Ticker && (id || ids)) {
		return std::unexpected(invalid_request(
			"market_id and market_ids select markets only on the ticker channel; use market "
			"tickers"));
	}
	if (static_cast<int>(ticker) + static_cast<int>(tickers) + static_cast<int>(id) +
			static_cast<int>(ids) >
		1) {
		return std::unexpected(invalid_request(
			"Give only one of market_ticker, market_tickers, market_id, and market_ids"));
	}
	if ((ticker && params.market_ticker->empty()) || (id && params.market_id->empty()) ||
		std::any_of(params.market_tickers.begin(), params.market_tickers.end(), is_empty) ||
		std::any_of(params.market_ids.begin(), params.market_ids.end(), is_empty)) {
		return std::unexpected(invalid_request("Market tickers and IDs must not be empty"));
	}
	if (ticker || tickers) {
		return MarketSelector::Tickers;
	}
	return id || ids ? MarketSelector::Ids : MarketSelector::None;
}

bool cfbenchmarks(ws::Channel channel) {
	return channel == ws::Channel::CfbenchmarksValue ||
		   channel == ws::Channel::CfbenchmarksValue5hz;
}

/// Channels that take no subscription updates. Kalshi answers any update on
/// them with `ok` and changes nothing.
bool lifecycle(ws::Channel channel) {
	return channel == ws::Channel::MarketLifecycleV2 ||
		   channel == ws::Channel::MultivariateMarketLifecycle ||
		   channel == ws::Channel::CoverMarketLifecycle;
}

/// Checks an update against the channels the spec gives its action, and that
/// the action has the list it needs: the spec's errors 13, 14, 23, 24, and 28.
/// An empty ID in that list names nothing, so it is rejected too. Updates
/// Kalshi acknowledges without applying are rejected as well, so the markets a
/// resubscribe sends stay what the server has.
Result<void> check_action(ws::Channel channel, const ws::UpdateSubscriptionParams& params) {
	bool allowed = true;
	const std::vector<std::string>* list = nullptr;
	std::string_view list_name;
	switch (params.action) {
		case ws::UpdateAction::AddMarkets:
		case ws::UpdateAction::DeleteMarkets:
			allowed = !cfbenchmarks(channel) && channel != ws::Channel::PythValue &&
					  channel != ws::Channel::EbattleScores && !lifecycle(channel);
			break;
		case ws::UpdateAction::GetSnapshot:
			allowed = channel == ws::Channel::OrderbookDelta;
			break;
		case ws::UpdateAction::SubscribeIndices:
		case ws::UpdateAction::UnsubscribeIndices:
			list = &params.index_ids;
			list_name = "index_ids";
			allowed = cfbenchmarks(channel);
			break;
		case ws::UpdateAction::Indexlist:
			allowed = cfbenchmarks(channel);
			break;
		case ws::UpdateAction::SubscribeUnderlyings:
		case ws::UpdateAction::UnsubscribeUnderlyings:
			list = &params.underlying_tickers;
			list_name = "underlying_tickers";
			allowed = channel == ws::Channel::PythValue;
			break;
		case ws::UpdateAction::UnderlyingList:
			allowed = channel == ws::Channel::PythValue;
			break;
		case ws::UpdateAction::SubscribeMatches:
		case ws::UpdateAction::UnsubscribeMatches:
			list = &params.match_ids;
			list_name = "match_ids";
			allowed = channel == ws::Channel::EbattleScores;
			break;
		case ws::UpdateAction::Matchlist:
			allowed = channel == ws::Channel::EbattleScores;
			break;
		case ws::UpdateAction::Unknown:
			break;
	}
	const std::string action{ws::to_string(params.action)};
	if (!allowed) {
		return std::unexpected(invalid_request(action + " is not available on the " +
											   std::string{ws::to_string(channel)} + " channel"));
	}
	if (params.send_initial_snapshot && channel != ws::Channel::Ticker) {
		return std::unexpected(
			invalid_request("send_initial_snapshot works only on the ticker channel"));
	}
	if (channel == ws::Channel::UserOrders && params.market_ticker) {
		// Kalshi reads only market_tickers here and ignores a single market_ticker.
		return std::unexpected(
			invalid_request(action + " on the user_orders channel takes market_tickers, not "
									 "market_ticker"));
	}
	if (list != nullptr && list->empty()) {
		return std::unexpected(invalid_request(action + " requires " + std::string{list_name}));
	}
	if (list != nullptr && std::any_of(list->begin(), list->end(), is_empty)) {
		return std::unexpected(invalid_request(std::string{list_name} + " must not be empty"));
	}
	const bool market_action = params.action == ws::UpdateAction::AddMarkets ||
							   params.action == ws::UpdateAction::DeleteMarkets ||
							   params.action == ws::UpdateAction::GetSnapshot;
	if (market_action && !params.market_ticker && params.market_tickers.empty() &&
		!params.market_id && params.market_ids.empty()) {
		return std::unexpected(invalid_request(
			action + " requires market_ticker, market_tickers, market_id, or market_ids"));
	}
	return {};
}

/// Rejects options the spec gives only to other channels. Kalshi accepts them
/// there and ignores them, so they would do nothing.
Result<void> check_channel_options(ws::Channel channel, const ws::SubscribeParams& params) {
	std::string_view option;
	std::string_view owner;
	if ((params.use_yes_price || params.update_interval_ms) &&
		channel != ws::Channel::OrderbookDelta) {
		option = params.use_yes_price ? "use_yes_price" : "update_interval_ms";
		owner = "orderbook_delta channel";
	} else if ((params.user_filter || params.shard_factor || params.shard_key) &&
			   channel != ws::Channel::Communications) {
		option = params.user_filter ? "user_filter" : "shard_factor and shard_key";
		owner = "communications channel";
	} else if (!params.index_ids.empty() && !cfbenchmarks(channel)) {
		option = "index_ids";
		owner = "cfbenchmarks_value channels";
	} else if (!params.underlying_tickers.empty() && channel != ws::Channel::PythValue) {
		option = "underlying_tickers";
		owner = "pyth_value channel";
	} else if (params.send_initial_snapshot && channel != ws::Channel::Ticker) {
		option = "send_initial_snapshot";
		owner = "ticker channel";
	}
	if (option.empty()) {
		return {};
	}
	return std::unexpected(invalid_request("SubscribeParams." + std::string{option} +
										   " works only on the " + std::string{owner}));
}

/// The bounds behind the spec's error codes 19 to 22.
Result<void> check_shards(const ws::SubscribeParams& params) {
	if (params.shard_key && !params.shard_factor) {
		return std::unexpected(invalid_request("SubscribeParams.shard_key requires shard_factor"));
	}
	if (params.shard_factor && (*params.shard_factor < 1 || *params.shard_factor > 100)) {
		return std::unexpected(
			invalid_request("SubscribeParams.shard_factor must be from 1 to 100"));
	}
	if (params.shard_key && (*params.shard_key < 0 || *params.shard_key >= *params.shard_factor)) {
		return std::unexpected(invalid_request(
			"SubscribeParams.shard_key must be at least 0 and less than shard_factor"));
	}
	return {};
}

Error unknown_subscription(ws::Subscription subscription) {
	return invalid_request("Unknown subscription " + std::to_string(subscription.id));
}

} // namespace

Result<ws::Subscription> SubscriptionRegistry::subscribe(ws::Channel channel,
														 ws::SubscribeParams params, bool connected,
														 std::vector<std::string>& frames) {
	if (ws::to_string(channel).empty()) {
		return std::unexpected(invalid_request("A known channel is required"));
	}
	if (Result<void> options = check_channel_options(channel, params); !options) {
		return std::unexpected(std::move(options.error()));
	}
	if (params.update_interval_ms && ws::to_string(*params.update_interval_ms).empty()) {
		return std::unexpected(
			invalid_request("SubscribeParams.update_interval_ms must be 0, 100, or 1000"));
	}
	if (params.user_filter && *params.user_filter == ws::UserFilter::Unknown) {
		return std::unexpected(invalid_request("SubscribeParams.user_filter must be known"));
	}
	if (Result<void> shards = check_shards(params); !shards) {
		return std::unexpected(std::move(shards.error()));
	}
	// No index or underlying has an empty ID, so naming one subscribes to nothing.
	if (std::any_of(params.index_ids.begin(), params.index_ids.end(), is_empty) ||
		std::any_of(params.underlying_tickers.begin(), params.underlying_tickers.end(), is_empty)) {
		return std::unexpected(
			invalid_request("Index IDs and underlying tickers must not be empty"));
	}
	Result<MarketSelector> selector = check_selectors(channel, params);
	if (!selector) {
		return std::unexpected(std::move(selector.error()));
	}
	if (channel == ws::Channel::OrderbookDelta && *selector == MarketSelector::None) {
		// Kalshi answers with error 2.
		return std::unexpected(invalid_request(
			"An orderbook_delta subscription requires market_ticker or market_tickers"));
	}
	if (std::any_of(entries_.begin(), entries_.end(),
					[channel](const std::pair<const std::int64_t, Entry>& item) {
						return item.second.handle.channel == channel;
					})) {
		return std::unexpected(
			invalid_request("A subscription to channel " + std::string{ws::to_string(channel)} +
							" already exists; update it, or wait for unsubscribe confirmation"));
	}
	const ws::Subscription handle{next_id(), channel};
	Entry& entry = entries_[handle.id];
	entry.handle = handle;
	entry.params = std::move(params);
	entry.filtered = has_markets(entry.params);
	entry.selector = *selector;
	if (connected) {
		frames.push_back(subscribe_frame(entry));
	}
	return handle;
}

Result<void> SubscriptionRegistry::unsubscribe(ws::Subscription subscription,
											   std::vector<std::string>& frames) {
	Entry* entry = find(subscription.id);
	if (entry == nullptr) {
		return std::unexpected(unknown_subscription(subscription));
	}
	switch (entry->state) {
		case State::Unsent:
			erase(subscription.id);
			break;
		case State::Pending:
			entry->unsubscribe_held = true;
			entry->held.clear();
			break;
		case State::Active:
			frames.push_back(unsubscribe_frame(*entry));
			break;
		case State::Unsubscribing:
			break;
	}
	return {};
}

Result<void> SubscriptionRegistry::update(ws::Subscription subscription,
										  const ws::UpdateSubscriptionParams& params,
										  bool connected, std::vector<std::string>& frames) {
	if (ws::to_string(params.action).empty()) {
		return std::unexpected(invalid_request("UpdateSubscriptionParams.action is required"));
	}
	Entry* entry = find(subscription.id);
	if (entry == nullptr) {
		return std::unexpected(unknown_subscription(subscription));
	}
	if (entry->unsubscribe_held || entry->state == State::Unsubscribing) {
		return std::unexpected(
			invalid_request("Subscription is awaiting unsubscribe confirmation"));
	}
	if (Result<void> action = check_action(entry->handle.channel, params); !action) {
		return std::unexpected(std::move(action.error()));
	}
	Result<MarketSelector> selector = check_selectors(entry->handle.channel, params);
	if (!selector) {
		return std::unexpected(std::move(selector.error()));
	}
	if (*selector != MarketSelector::None && entry->selector != MarketSelector::None &&
		*selector != entry->selector) {
		// Mixing kinds would leave a resubscribe naming markets both ways.
		return std::unexpected(invalid_request(
			entry->selector == MarketSelector::Tickers
				? "This subscription names markets by ticker; use market_ticker or market_tickers"
				: "This subscription names markets by ID; use market_id or market_ids"));
	}
	const bool changes_markets = params.action == ws::UpdateAction::AddMarkets ||
								 params.action == ws::UpdateAction::DeleteMarkets;
	if (entry->handle.channel == ws::Channel::Ticker && !entry->filtered && changes_markets &&
		entry->state != State::Unsent) {
		// Kalshi answers with error 13 and keeps streaming every market. An
		// unsent subscription has no server state yet, so the change is its filter.
		return std::unexpected(
			invalid_request("A ticker subscription made without markets cannot change; "
							"unsubscribe, then subscribe with markets"));
	}
	if (entry->state == State::Unsent && !changes_subscription(params.action)) {
		if (connected) {
			return std::unexpected(invalid_request(
				"Subscription has no active markets on the server; add markets first"));
		}
		if (params.action != ws::UpdateAction::GetSnapshot) {
			entry->queued_queries.push_back(params);
		}
		return {};
	}
	if ((params.action == ws::UpdateAction::AddMarkets ||
		 (params.action == ws::UpdateAction::DeleteMarkets && entry->filtered)) &&
		entry->selector == MarketSelector::None) {
		entry->selector = *selector;
	}
	switch (entry->state) {
		case State::Unsent:
			if (!entry->held.empty()) {
				// Changes from a lost connection follow the next confirmation;
				// this one goes after them. Requests never get here: the early
				// return above takes them, and the resubscribe sends fresh snapshots.
				entry->held.push_back(params);
				break;
			}
			// No server subscription to change; the next subscribe carries it. A
			// subscription left out for having no markets starts again here.
			record_update(*entry, params);
			if (connected && (!entry->filtered || has_markets(entry->params))) {
				frames.push_back(subscribe_frame(*entry));
			}
			break;
		case State::Pending:
			entry->held.push_back(params);
			break;
		case State::Active:
			frames.push_back(update_frame(*entry, params));
			break;
		case State::Unsubscribing:
			break;
	}
	return {};
}

std::int64_t SubscriptionRegistry::list_subscriptions(std::vector<std::string>& frames) {
	const std::int64_t id = next_id();
	commands_[id] = InFlight{Kind::List, 0};
	frames.push_back(render_command(BareCommand{id, "list_subscriptions"}));
	return id;
}

void SubscriptionRegistry::on_connected(std::vector<std::string>& frames) {
	(void)on_disconnected();
	for (std::pair<const std::int64_t, Entry>& item : entries_) {
		if (resubscribes(item.second)) {
			frames.push_back(subscribe_frame(item.second));
		}
	}
}

std::vector<ws::Subscription> SubscriptionRegistry::on_disconnected() {
	// Whether the server applied these is unknown, and its subscriptions end
	// with the connection anyway. They go again, in the order sent.
	std::map<std::int64_t, std::vector<ws::UpdateSubscriptionParams>> unconfirmed;
	for (const std::pair<const std::int64_t, InFlight>& item : commands_) {
		if (!item.second.replay && item.second.update &&
			changes_subscription(item.second.update->action)) {
			unconfirmed[item.second.subscription].push_back(*item.second.update);
		}
	}
	commands_.clear();
	by_sid_.clear();
	std::vector<ws::Subscription> ended;
	for (const std::pair<const std::int64_t, Entry>& item : entries_) {
		if (item.second.state == State::Unsubscribing || item.second.unsubscribe_held) {
			ended.push_back(item.second.handle);
		}
	}
	std::erase_if(entries_, [](const std::pair<const std::int64_t, Entry>& item) {
		return item.second.state == State::Unsubscribing || item.second.unsubscribe_held;
	});
	for (std::pair<const std::int64_t, Entry>& item : entries_) {
		Entry& entry = item.second;
		const bool was_sent = entry.state != State::Unsent;
		entry.state = State::Unsent;
		entry.sid = 0;
		entry.last_seq.reset();
		if (was_sent) {
			entry.queued_queries.clear();
		}
		// Sent changes come before held ones, which were made later.
		std::vector<ws::UpdateSubscriptionParams> pending;
		if (const std::map<std::int64_t, std::vector<ws::UpdateSubscriptionParams>>::iterator
				found = unconfirmed.find(item.first);
			found != unconfirmed.end()) {
			pending = std::move(found->second);
		}
		for (ws::UpdateSubscriptionParams& params : entry.held) {
			if (changes_subscription(params.action)) {
				pending.push_back(std::move(params));
			}
		}
		entry.held.clear();
		if (resubscribes(entry)) {
			// Sent on their own after the next confirmation, a rejected change
			// is reported and leaves the subscription as it was.
			entry.held = std::move(pending);
		} else {
			// Not resubscribed until it has markets, so these are its next
			// subscribe, as for a subscription never sent.
			for (const ws::UpdateSubscriptionParams& params : pending) {
				record_update(entry, params);
			}
		}
	}
	return ended;
}

void SubscriptionRegistry::clear() {
	entries_.clear();
	by_sid_.clear();
	commands_.clear();
}

void SubscriptionRegistry::clear_through(std::int64_t max_id) {
	if (max_id <= 0) {
		return;
	}
	std::erase_if(entries_, [max_id](const std::pair<const std::int64_t, Entry>& item) {
		return item.first <= max_id;
	});
	std::erase_if(by_sid_, [max_id](const std::pair<const std::int64_t, std::int64_t>& item) {
		return item.second <= max_id;
	});
	std::erase_if(commands_, [max_id](const std::pair<const std::int64_t, InFlight>& item) {
		return item.second.subscription > 0 && item.second.subscription <= max_id;
	});
}

Reaction SubscriptionRegistry::on_subscribed(const SubscribedFrame& frame) {
	Reaction reaction;
	std::optional<InFlight> command = take(frame.id, Kind::Subscribe);
	if (!command && !frame.id) {
		// The spec makes `id` optional, and a channel has one subscription here.
		const ws::Channel channel = parse_ws_channel(frame.channel);
		const std::map<std::int64_t, InFlight>::iterator pending =
			std::find_if(commands_.begin(), commands_.end(),
						 [this, channel](const std::pair<const std::int64_t, InFlight>& item) {
							 const Entry* owner = item.second.kind == Kind::Subscribe
													  ? find(item.second.subscription)
													  : nullptr;
							 return owner != nullptr && owner->handle.channel == channel;
						 });
		if (pending != commands_.end()) {
			command = std::move(pending->second);
			commands_.erase(pending);
		}
	}
	Entry* entry = command ? find(command->subscription) : nullptr;
	if (entry == nullptr) {
		// A replayed confirmation for a live subscription must not unsubscribe it.
		if (find_by_sid(frame.sid) != nullptr) {
			return reaction;
		}
		// Nothing here wants this subscription any more; end it.
		reaction.frames.push_back(end_unowned(frame.sid));
		return reaction;
	}
	if (const Entry* owner = find_by_sid(frame.sid); owner != nullptr && owner != entry) {
		const ws::Subscription failed = entry->handle;
		erase(failed.id);
		reaction.error =
			WsError{0,
					"Server assigned sid " + std::to_string(frame.sid) + " to subscription " +
						std::to_string(failed.id) + ", already owned by subscription " +
						std::to_string(owner->handle.id),
					frame.id,
					frame.sid,
					std::nullopt,
					failed,
					frame.sending_ts_ms};
		return reaction;
	}
	// subscribe names one channel, so a confirmation of another is not this one.
	if (const ws::Channel confirmed = parse_ws_channel(frame.channel);
		confirmed != entry->handle.channel) {
		const ws::Subscription failed = entry->handle;
		erase(failed.id);
		reaction.frames.push_back(end_unowned(frame.sid));
		reaction.error =
			WsError{0,
					"Server confirmed subscription " + std::to_string(failed.id) + " on channel " +
						frame.channel + ", not " + std::string{ws::to_string(failed.channel)},
					frame.id,
					frame.sid,
					std::nullopt,
					failed,
					frame.sending_ts_ms};
		return reaction;
	}
	entry->sid = frame.sid;
	entry->state = State::Active;
	entry->last_seq.reset();
	by_sid_[frame.sid] = entry->handle.id;
	if (entry->unsubscribe_held) {
		entry->unsubscribe_held = false;
		reaction.frames.push_back(unsubscribe_frame(*entry));
		return reaction;
	}
	if (!entry->match_ids.empty()) {
		ws::UpdateSubscriptionParams matches;
		matches.action = ws::UpdateAction::SubscribeMatches;
		matches.match_ids = entry->match_ids;
		reaction.frames.push_back(update_frame(*entry, matches, true));
	}
	for (const ws::UpdateSubscriptionParams& params : entry->held) {
		reaction.frames.push_back(update_frame(*entry, params));
	}
	entry->held.clear();
	for (const ws::UpdateSubscriptionParams& query : entry->queued_queries) {
		reaction.frames.push_back(update_frame(*entry, query));
	}
	entry->queued_queries.clear();
	reaction.message = ws::Subscribed{entry->handle, frame.sid, frame.sending_ts_ms};
	return reaction;
}

Reaction SubscriptionRegistry::on_unsubscribed(const UnsubscribedFrame& frame) {
	Reaction reaction;
	const std::optional<InFlight> command = take(frame.id, Kind::Unsubscribe);
	const std::int64_t subscription = subscription_for(command, frame.sid);
	if (const Entry* entry = find(subscription)) {
		reaction.message = ws::Unsubscribed{entry->handle, frame.sending_ts_ms};
		erase(subscription);
	}
	return reaction;
}

Reaction SubscriptionRegistry::on_ok(const OkFrame& frame, bool resync) {
	Reaction reaction;
	// Only list_subscriptions and update_subscription are answered with `ok`;
	// a subscribe or unsubscribe with the same id still waits for its reply.
	const std::map<std::int64_t, InFlight>::iterator found =
		frame.id ? commands_.find(*frame.id) : commands_.end();
	const bool answers = found != commands_.end() &&
						 (found->second.kind == Kind::List || found->second.kind == Kind::Update);
	Entry* entry =
		answers && found->second.kind == Kind::Update ? find(found->second.subscription) : nullptr;
	if (const Entry* other = owner_besides(entry, frame.sid)) {
		// A reply naming another subscription than its command's contradicts
		// itself, so neither its seq nor its lists are used, and the command waits.
		reaction.error =
			WsError{0,
					"Server answered command " + std::to_string(found->first) +
						" of subscription " + std::to_string(entry->handle.id) +
						" with the sid of subscription " + std::to_string(other->handle.id),
					frame.id,
					frame.sid,
					frame.seq,
					entry->handle,
					frame.sending_ts_ms};
		return reaction;
	}
	// A reply's seq is in the stream of the sid it names, or else of the
	// subscription whose command it answers. An update reply is checked after its
	// lists are stored, so a resync asks for the markets the reply confirmed.
	const std::optional<std::int64_t> sid = frame.sid ? frame.sid : sid_of(entry);
	if (!answers) {
		reaction.error = check_frame_seq(sid, frame.seq, resync, reaction.frames);
		return reaction;
	}
	const InFlight command = std::move(found->second);
	commands_.erase(found);
	if (command.kind == Kind::List) {
		reaction.error = check_frame_seq(sid, frame.seq, resync, reaction.frames);
		std::optional<std::vector<ws::ListedSubscription>> list =
			parse_subscription_list(frame.msg);
		if (!list) {
			// Reporting an empty list would tell the caller it has no subscriptions.
			reaction.gap = std::move(reaction.error);
			reaction.error = WsError{0,
									 "Could not parse a list_subscriptions reply",
									 frame.id,
									 std::nullopt,
									 std::nullopt,
									 std::nullopt,
									 frame.sending_ts_ms};
			return reaction;
		}
		// The command was found, so the reply carried its id.
		reaction.message =
			ws::SubscriptionList{frame.id.value_or(0), std::move(*list), frame.sending_ts_ms};
		return reaction;
	}
	if (entry == nullptr) {
		reaction.error = check_frame_seq(sid, frame.seq, resync, reaction.frames);
		return reaction;
	}
	ParsedUpdated parsed = parse_updated_fields(frame.msg);
	ws::Updated& updated = parsed.updated;
	updated.subscription = entry->handle;
	updated.sending_ts_ms = frame.sending_ts_ms;
	if (command.update) {
		// Reconcile confirmed lists from the reply whenever the server included
		// them (even when empty, e.g. after server-pruned determined markets);
		// fall back to local merge only when omitted (e.g. skip_ticker_ack).
		const ws::UpdateSubscriptionParams& upd = *command.update;
		if (upd.action == ws::UpdateAction::AddMarkets ||
			upd.action == ws::UpdateAction::DeleteMarkets) {
			if (entry->selector == MarketSelector::Tickers && parsed.has_market_tickers) {
				entry->params.market_ticker.reset();
				entry->params.market_tickers = updated.market_tickers;
			} else if (entry->selector == MarketSelector::Ids && parsed.has_market_ids) {
				entry->params.market_id.reset();
				entry->params.market_ids = updated.market_ids;
			} else {
				apply(entry->params, upd);
			}
		}
		if (upd.action == ws::UpdateAction::SubscribeIndices ||
			upd.action == ws::UpdateAction::UnsubscribeIndices) {
			reconcile_list(entry->params.index_ids, updated.index_ids, parsed.has_index_ids,
						   upd.index_ids, upd.action == ws::UpdateAction::SubscribeIndices);
		}
		if (upd.action == ws::UpdateAction::SubscribeUnderlyings ||
			upd.action == ws::UpdateAction::UnsubscribeUnderlyings) {
			reconcile_list(entry->params.underlying_tickers, updated.underlying_tickers,
						   parsed.has_underlying_tickers, upd.underlying_tickers,
						   upd.action == ws::UpdateAction::SubscribeUnderlyings);
		}
		if (upd.action == ws::UpdateAction::SubscribeMatches ||
			upd.action == ws::UpdateAction::UnsubscribeMatches) {
			reconcile_list(entry->match_ids, updated.match_ids, parsed.has_match_ids, upd.match_ids,
						   upd.action == ws::UpdateAction::SubscribeMatches);
		}
	}
	entry->filtered = entry->filtered || has_markets(entry->params);
	// Restoring matches after a confirmation is not an update the caller asked
	// for, just as markets restored by a subscribe are not.
	if (!command.replay) {
		reaction.message = std::move(updated);
	}
	reaction.error = check_frame_seq(sid, frame.seq, resync, reaction.frames);
	return reaction;
}

Reaction SubscriptionRegistry::on_error(const ErrorFrame& frame, bool resync) {
	Reaction reaction;
	WsError error{frame.code, frame.message, frame.id,			 frame.sid,
				  frame.seq,  std::nullopt,	 frame.sending_ts_ms};
	if (error.message.empty()) {
		error.message = std::string{ws::error_code_name(frame.code)};
	}
	const std::optional<InFlight> command = take(frame.id);
	const std::int64_t subscription = subscription_for(command, frame.sid);
	Entry* entry = find(subscription);
	const bool unsubscribing = command && command->kind == Kind::Unsubscribe;
	// The subscription ends, or the server no longer has it (unknown subscription ID).
	const bool ends =
		frame.code == 10 || frame.code == 25 || (command && command->kind == Kind::Subscribe);
	const bool gone = unsubscribing && frame.code == 7;
	const bool terminal = entry != nullptr && (ends || gone);
	// A gap the error reveals is reported before it, but a terminated subscription
	// no longer exists on the server so do not ask for snapshots on its dead sid.
	// Its seq is trusted as on_ok() trusts a reply's.
	if (owner_besides(entry, frame.sid) == nullptr) {
		reaction.gap = check_frame_seq(frame.sid ? frame.sid : sid_of(entry), frame.seq,
									   resync && !terminal, reaction.frames);
	}
	if (entry != nullptr) {
		error.subscription = entry->handle;
		if (ends) {
			erase(subscription);
		} else if (gone) {
			reaction.message = ws::Unsubscribed{entry->handle, frame.sending_ts_ms};
			erase(subscription);
		} else if (unsubscribing) {
			entry->state = State::Active; // rejection does not confirm removal
		}
	}
	reaction.error = std::move(error);
	return reaction;
}

Reaction SubscriptionRegistry::on_data(WsMessage& message, bool resync) {
	Reaction reaction;
	std::visit(
		[&]<typename T>(T& update) {
			if constexpr (IsUpdate<T>::value) {
				Entry* entry = find_by_sid(update.sid);
				if (entry == nullptr) {
					reaction.drop_data = true;
					return;
				}
				if (!carried_by(update.msg, entry->handle.channel)) {
					reaction.drop_data = true;
					reaction.error =
						WsError{0,
								"Dropped a message of another channel on subscription " +
									std::to_string(entry->handle.id) + " (" +
									std::string{ws::to_string(entry->handle.channel)} + ")",
								std::nullopt,
								update.sid,
								update.seq,
								entry->handle,
								update.sending_ts_ms};
					return;
				}
				if (update.seq && entry->last_seq && *update.seq <= *entry->last_seq &&
					(*update.seq == *entry->last_seq || *entry->last_seq != kMaxSeq)) {
					// Kalshi sends a subscription's frames in seq order, so a replay
					// repeats a delivered message and an older one is out of order.
					reaction.drop_data = true;
					if (*update.seq < *entry->last_seq) {
						reaction.error = WsError{0,
												 "Dropped a message on subscription " +
													 std::to_string(entry->handle.id) + ": seq " +
													 std::to_string(*update.seq) + " after seq " +
													 std::to_string(*entry->last_seq),
												 std::nullopt,
												 update.sid,
												 update.seq,
												 entry->handle,
												 update.sending_ts_ms};
					}
					return;
				}
				if (update.id) {
					// Request actions such as get_snapshot get no `ok` and complete on the
					// data frame; subscription-mutating updates still await their `ok` reply.
					const std::map<std::int64_t, InFlight>::iterator command =
						commands_.find(*update.id);
					if (command != commands_.end() && command->second.kind == Kind::Update &&
						command->second.subscription == entry->handle.id &&
						(!command->second.update ||
						 !changes_subscription(command->second.update->action))) {
						commands_.erase(command);
					}
				}
				update.subscription = entry->handle.id;
				if (update.seq) {
					reaction.error =
						check_seq(*entry, update.sid, *update.seq, resync, reaction.frames);
				}
			}
		},
		message);
	return reaction;
}

Reaction SubscriptionRegistry::on_malformed(const MalformedFrame& frame, bool resync) {
	Reaction reaction;
	WsError error{0,		 "Could not parse a " + frame.type + " frame",
				  frame.id,	 frame.sid,
				  frame.seq, std::nullopt};
	if (frame.type == "subscribed") {
		// The sid is not yet any subscription's, so it attributes and resyncs nothing.
		const std::map<std::int64_t, InFlight>::const_iterator command =
			frame.id ? commands_.find(*frame.id) : commands_.end();
		if (command != commands_.end() && command->second.kind == Kind::Subscribe) {
			if (const Entry* entry = find(command->second.subscription)) {
				error.subscription = entry->handle;
			}
		}
	} else if (frame.sid) {
		Entry* entry = find_by_sid(*frame.sid);
		// A data frame of another channel's type is not this subscription's.
		if (entry != nullptr && is_data_type(frame.type) &&
			!carries_type(entry->handle.channel, frame.type)) {
			entry = nullptr;
		}
		if (entry != nullptr) {
			error.subscription = entry->handle;
			if (frame.seq) {
				// A seq the frame skipped is lost like one a valid frame skips. The
				// resync below covers both, so the check requests none of its own.
				reaction.gap = check_seq(*entry, *frame.sid, *frame.seq, false, reaction.frames);
			}
			if (resync) {
				append_resync(*entry, reaction.frames);
			}
		}
	}
	reaction.error = std::move(error);
	return reaction;
}

std::vector<ws::Subscription> SubscriptionRegistry::subscriptions() const {
	std::vector<ws::Subscription> handles;
	handles.reserve(entries_.size());
	for (const std::pair<const std::int64_t, Entry>& item : entries_) {
		if (item.second.state != State::Unsubscribing && !item.second.unsubscribe_held) {
			handles.push_back(item.second.handle);
		}
	}
	return handles;
}

bool SubscriptionRegistry::resubscribes(const Entry& entry) {
	return !entry.filtered || has_markets(entry.params);
}

SubscriptionRegistry::Entry* SubscriptionRegistry::find(std::int64_t subscription) {
	const std::map<std::int64_t, Entry>::iterator found = entries_.find(subscription);
	return found == entries_.end() ? nullptr : &found->second;
}

void SubscriptionRegistry::record_update(Entry& entry, const ws::UpdateSubscriptionParams& params) {
	apply(entry.params, params);
	entry.filtered = entry.filtered || has_markets(entry.params);
	if (params.action == ws::UpdateAction::SubscribeMatches ||
		params.action == ws::UpdateAction::UnsubscribeMatches) {
		merge(entry.match_ids, params.match_ids, std::nullopt,
			  params.action == ws::UpdateAction::SubscribeMatches);
	}
}

void SubscriptionRegistry::erase(std::int64_t subscription) {
	const std::map<std::int64_t, Entry>::iterator found = entries_.find(subscription);
	if (found == entries_.end()) {
		return;
	}
	if (found->second.sid != 0) {
		const std::unordered_map<std::int64_t, std::int64_t>::iterator sid_it =
			by_sid_.find(found->second.sid);
		if (sid_it != by_sid_.end() && sid_it->second == subscription) {
			by_sid_.erase(sid_it);
		}
	}
	entries_.erase(found);
	std::erase_if(commands_, [subscription](const std::pair<const std::int64_t, InFlight>& item) {
		return item.second.subscription == subscription;
	});
}

const SubscriptionRegistry::Entry*
SubscriptionRegistry::owner_besides(const Entry* entry, std::optional<std::int64_t> sid) {
	const Entry* owner = entry != nullptr && sid ? find_by_sid(*sid) : nullptr;
	return owner == entry ? nullptr : owner;
}

std::optional<std::int64_t> SubscriptionRegistry::sid_of(const Entry* entry) {
	return entry != nullptr && entry->sid != 0 ? std::optional<std::int64_t>{entry->sid}
											   : std::nullopt;
}

SubscriptionRegistry::Entry* SubscriptionRegistry::find_by_sid(std::int64_t sid) {
	const std::unordered_map<std::int64_t, std::int64_t>::const_iterator found = by_sid_.find(sid);
	return found == by_sid_.end() ? nullptr : find(found->second);
}

void SubscriptionRegistry::append_resync(Entry& entry, std::vector<std::string>& frames) {
	if (entry.handle.channel != ws::Channel::OrderbookDelta || entry.state != State::Active) {
		return;
	}
	ws::UpdateSubscriptionParams snapshots;
	snapshots.action = ws::UpdateAction::GetSnapshot;
	snapshots.market_tickers = entry.params.market_tickers;
	if (entry.params.market_ticker) {
		snapshots.market_tickers.push_back(*entry.params.market_ticker);
	}
	if (!snapshots.market_tickers.empty()) {
		frames.push_back(update_frame(entry, snapshots));
	}
}

std::optional<WsError> SubscriptionRegistry::check_seq(Entry& entry, std::int64_t sid,
													   std::int64_t seq, bool resync,
													   std::vector<std::string>& frames) {
	std::optional<std::string> expected; // set when frames were missed
	if (entry.last_seq) {
		if (seq == *entry.last_seq) {
			// Exact replay: nothing was missed, even at INT64_MAX.
			return std::nullopt;
		}
		if (*entry.last_seq == kMaxSeq) {
			expected = "beyond INT64_MAX";
		} else if (seq < *entry.last_seq) {
			// Out-of-order frame: nothing was missed; keep last_seq intact.
			return std::nullopt;
		} else if (seq > *entry.last_seq + 1) {
			expected = std::to_string(*entry.last_seq + 1);
		}
	}
	entry.last_seq = seq;
	if (!expected) {
		return std::nullopt;
	}
	if (resync) {
		append_resync(entry, frames);
	}
	return WsError{0,
				   "Missed messages on subscription " + std::to_string(entry.handle.id) +
					   ": expected seq " + *expected + ", got " + std::to_string(seq),
				   std::nullopt,
				   sid,
				   seq,
				   entry.handle};
}

std::optional<WsError> SubscriptionRegistry::check_frame_seq(std::optional<std::int64_t> sid,
															 std::optional<std::int64_t> seq,
															 bool resync,
															 std::vector<std::string>& frames) {
	if (!sid || !seq) {
		return std::nullopt;
	}
	Entry* entry = find_by_sid(*sid);
	return entry == nullptr ? std::nullopt : check_seq(*entry, *sid, *seq, resync, frames);
}

std::optional<SubscriptionRegistry::InFlight>
SubscriptionRegistry::take(std::optional<std::int64_t> command, std::optional<Kind> kind) {
	if (!command) {
		return std::nullopt;
	}
	const std::map<std::int64_t, InFlight>::iterator found = commands_.find(*command);
	if (found == commands_.end() || (kind && found->second.kind != *kind)) {
		return std::nullopt;
	}
	InFlight in_flight = std::move(found->second);
	commands_.erase(found);
	return in_flight;
}

std::int64_t SubscriptionRegistry::subscription_for(const std::optional<InFlight>& command,
													std::optional<std::int64_t> sid) const {
	if (command && command->subscription != 0) {
		return command->subscription;
	}
	const std::unordered_map<std::int64_t, std::int64_t>::const_iterator found =
		sid ? by_sid_.find(*sid) : by_sid_.end();
	return found == by_sid_.end() ? 0 : found->second;
}

std::string SubscriptionRegistry::subscribe_frame(Entry& entry) {
	const std::int64_t id = next_id();
	commands_[id] = InFlight{Kind::Subscribe, entry.handle.id};
	entry.state = State::Pending;
	entry.sid = 0;
	entry.last_seq.reset();
	return render_command(Command<SubscribeWire>{
		id, "subscribe", to_wire(std::vector<ws::Channel>{entry.handle.channel}, entry.params)});
}

std::string SubscriptionRegistry::update_frame(Entry& entry,
											   const ws::UpdateSubscriptionParams& params,
											   bool replay) {
	const std::int64_t id = next_id();
	commands_[id] = InFlight{Kind::Update, entry.handle.id, params, replay};
	return render_command(
		Command<UpdateSubscriptionWire>{id, "update_subscription", to_wire(entry.sid, params)});
}

std::string SubscriptionRegistry::end_unowned(std::int64_t sid) {
	const std::int64_t id = next_id();
	commands_[id] = InFlight{Kind::Unsubscribe, 0};
	return render_command(Command<SidsWire>{id, "unsubscribe", {{sid}}});
}

std::string SubscriptionRegistry::unsubscribe_frame(Entry& entry) {
	const std::int64_t id = next_id();
	commands_[id] = InFlight{Kind::Unsubscribe, entry.handle.id};
	entry.state = State::Unsubscribing;
	return render_command(Command<SidsWire>{id, "unsubscribe", SidsWire{{entry.sid}}});
}

} // namespace kalshi::detail
