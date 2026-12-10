# WebSocket channels

Covers Kalshi's AsyncAPI 2.0.0 document (`spec/asyncapi.yaml`).
Subscribe with `WebSocketClient::subscribe(ws::Channel::..., params)`; each message
arrives in `on_message` as `ws::Update<T>`.

- Keep one handle per channel: Kalshi allows one subscription per channel on a
  connection, so extend it with `update_subscription` or `add_markets`.
- Name a subscription's markets one way: `market_ticker` or `market_tickers`, or
  on `Ticker` only, `market_id` or `market_ids`.
- Subscriptions survive reconnects. Updates the server had not confirmed are sent
  again; snapshot requests are not.
- Options the spec gives one channel, such as `use_yes_price`, are rejected on
  the others.

The [`WebSocketClient` reference](https://reddimus.github.io/kalshi-cpp/classkalshi_1_1WebSocketClient.html)
lists every rule.

| Channel | `ws::Channel` | Messages |
| --- | --- | --- |
| `orderbook_delta` | `OrderbookDelta` | `ws::OrderbookSnapshot`, `ws::OrderbookDelta` |
| `ticker` | `Ticker` | `ws::Ticker` |
| `trade` | `Trade` | `ws::Trade` |
| `fill` | `Fill` | `ws::Fill` |
| `market_positions` | `MarketPositions` | `ws::MarketPosition` |
| `market_lifecycle_v2` | `MarketLifecycleV2` | `ws::EventLifecycle`, `ws::MilestoneUpdated`, `ws::EventFeeUpdate`, `ws::EventFinalized`, `ws::MarketMetadataUpdated`, `ws::MarketLifecycleV2` |
| `multivariate_market_lifecycle` | `MultivariateMarketLifecycle` | `ws::EventLifecycle`, `ws::MultivariateMarketLifecycle` |
| `cover_market_lifecycle` | `CoverMarketLifecycle` | `ws::EventLifecycle`, `ws::CoverMarketLifecycle` |
| `communications` | `Communications` | `ws::RfqCreated`, `ws::RfqDeleted`, `ws::QuoteCreated`, `ws::QuoteAccepted`, `ws::QuoteExecuted`, `ws::RfqBatchCreated`, `ws::RfqBatchDeleted`, `ws::BatchQuoteCreated`, `ws::RfqBatchBestQuotes`, `ws::BatchQuoteAccepted`, `ws::RfqBatchExecuted`, `ws::BatchQuoteExecuted` |
| `order_group_updates` | `OrderGroupUpdates` | `ws::OrderGroupUpdates` |
| `user_orders` | `UserOrders` | `ws::UserOrder` |
| `cfbenchmarks_value` | `CfbenchmarksValue` | `ws::CfbenchmarksValue`, `ws::CfbenchmarksIndexList` |
| `cfbenchmarks_value_5hz` | `CfbenchmarksValue5hz` | `ws::CfbenchmarksValue5Hz`, `ws::Cfbenchmarks5HzIndexList` |
| `pyth_value` | `PythValue` | `ws::PythValue`, `ws::PythUnderlyingList` |
| `ebattle_scores` | `EbattleScores` | `ws::EbattleScores`, `ws::EbattleScoresMatchlist` |
