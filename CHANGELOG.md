# Changelog

All notable changes to **kalshi-cpp** are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project
uses [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.14.2] - 2026-12-26

### Fixed

- Start HTTP writes on a fresh connection so libcurl cannot repeat them
  when a server closes a reused connection without replying.
- Cap `WsConfig::connect_timeout` at `2^31 - 1` milliseconds (~24.8 days), matching
  `ClientConfig::connect_timeout`, preventing signed 64-bit nanosecond overflow and hangs in
  `std::condition_variable::wait_for` on extreme timeouts.
- Guard WebSocket `ok` reply market-list reconciliation in `SubscriptionRegistry::on_ok` so
  non-mutating update actions (such as `get_snapshot`) cannot overwrite the subscription's
  tracked markets if a reply carries `market_tickers` or `market_ids`.
- Guard empty WebSocket receive fragments against calling `std::string::append(nullptr, 0)`
  and check `SSL_CTX_get_cert_store()` for null before cloning OpenSSL trust-store objects.
- Keep `WebSocketClient::Impl` pinned across public calls (`connect()`, `disconnect()`, and
  callback/subscription methods) so destroying a client inside its `Connected` callback during
  `connect()` cannot release `Impl` while the connecting thread is still using it.
- Let clients disconnect or destroy each other from network callbacks without
  deadlocking. The stopped client finishes its callback before reporting
  `Disconnected`. Disconnecting or destroying a client during a reconnect
  prevents a replacement connection from starting. A callback can
  connect an idle backup without joining any worker, and still reports
  `Disconnected` if another callback cancels the attempt before a worker
  launches. Adopted workers from destroyed clients are reaped
  non-blockingly using OS-level exit checks without a background thread,
  and each client retains its orphan pool so shutdown cannot hit a
  destroyed pool. A backup callback can retry `connect()` once the prior
  worker finishes. Repeated disconnects inside nested `Disconnected`
  notifications (including workerless cancellations and non-reconnecting
  sessions) preserve the next connection and its subscriptions. A first
  disconnect during reconnection still cancels it. A thread-local destructor can close a
  client without joining its own worker. Teardown publishes the closed
  state and prevents callback registration during capture release.
  Move assignment acquires the incoming client before releasing
  callbacks that may own it. Destroying a client no longer waits for unrelated
  clients whose callbacks are still running.

### Documentation

- Add separate build and test instructions for native Windows 11 x64 and
  Ubuntu 24.04 or 26.04 on WSL 2 in `CONTRIBUTING.md`.

## [0.14.1] - 2026-12-13

### Fixed

- Preserve inner `null` values verbatim inside `RawJson` fields (`custom_strike`,
  `product_metadata`, `details`, `events`, and `milestone`) when REST `decode()` or WebSocket
  frame parsing retries after stripping a `null` on a non-nullable sibling field
  ([#204](https://github.com/Reddimus/kalshi-cpp/issues/204)). Non-`RawJson` struct vectors such
  as `GetEventsResponse::events` continue to strip null members on their typed fields.

### Added

- Add opt-in Clang `libFuzzer` targets (`KALSHI_BUILD_FUZZERS=ON`, off by default) for
  `strip_null_members`, REST decoding, and WebSocket frame parsing alongside a compact seed
  corpus in `fuzz/seeds/` replayed deterministically under `make test` and `make sanitize`, plus
  seeded property-based invariant checks for `FixedPoint` arithmetic and example orderbook state
  transitions ([#203](https://github.com/Reddimus/kalshi-cpp/issues/203)).

### Docs

- Add quick-navigation links and a collapsible setup troubleshooting section to `README.md`,
  update `ARCHITECTURE.md` and `CONTRIBUTING.md` for `RawJson` retry preservation and fuzzing,
  and add an API reference link to the issue chooser.

## [0.14.0] - 2026-12-11

### Added

- `get_order_group_multipliers()` and `update_order_group_multiplier()` target Kalshi's
  [December 17, 2026 rollout](https://docs.kalshi.com/changelog) and may not work before then. Set `multiplier`
  explicitly: `0` exempts a market from order group limits and `1` restores the default.

### Fixed

- The WebSocket parser uses `/bigobj` on MSVC to avoid the object file section limit
  (C1128) in x64 and ARM64 Debug builds.

### Changed

- `example_stream_orderbook` prints a market's best bids only when they change.
- The API reference draws the Mermaid diagrams and adds the architecture page, and the
  README shows the order book stream running.

## [0.13.0] - 2026-12-09

### Added

- Follow Kalshi's OpenAPI 3.40.0 and its current AsyncAPI 2.0.0 contract:
  - `KalshiClient::get_quote_stats()` (`GET /communications/quotes/stats`), with
    `GetQuoteStatsResponse` and `QuoteCounts`. `RateLimitedTransport` paces it in its own
    one-call-per-second bucket, `RateLimitConfig::quote_stats`, as Kalshi does. Kalshi's
    changelog dates the endpoint to its December 10 release; until then production reads the
    path as `GET /communications/quotes/{quote_id}` and answers 400.
  - `ws::EventFinalized` (`event_finalized`) on `ws::Channel::MarketLifecycleV2`, sent once every
    market in an event has settled.
  - `MultivariateEventCollection::allowed_leg_misses`.
  - `DepositType::BankTransfer` and `DepositType::CashVoucher`.

### Changed

- `subscribe` rejects options the spec gives only to another channel, such as `use_yes_price`
  on `Ticker` or `shard_factor` on `Trade`, and `update` rejects `send_initial_snapshot` off
  `Ticker`. Kalshi accepts them there and ignores them.
- A sequenced data message whose `seq` is not past the subscription's last one is dropped
  instead of delivered; an older one is also reported through `on_error`.
- `Withdrawal::type` is now `WithdrawalType`, which adds `BankTransfer`. It was `DepositType`,
  whose values no longer match: deposits also take `cash_voucher`. Code that compares a
  withdrawal's type with `DepositType` values must use `WithdrawalType`.
- Requests Kalshi rejects now fail with `InvalidRequest` before they are sent:
  - an order with `post_only` and a `time_in_force` other than `good_till_canceled`, in
    `create_order`, `batch_create_orders`, and `create_order_with_exit_trigger`;
  - a quote whose `yes_bid` or `no_bid` is 1.00 or more, or whose bids are both zero;
  - an order group `contracts_limit_fp` that is not a whole number of contracts;
  - `get_orders` with both `ticker` and `event_ticker`.
- `get_markets` accepts `status=paused` with `min_created_ts` or `max_created_ts`, which Kalshi
  now allows.
- The WebSocket client rejects updates Kalshi acknowledges without applying, which left the
  markets a resubscribe sends out of step with the server: any update on the three lifecycle
  channels, and a `user_orders` market change that uses `market_ticker` instead of
  `market_tickers`. An `orderbook_delta` subscribe without a market, which Kalshi answers with
  error 2, is rejected too.
- `DELETE /communications/rfqs/{rfq_id}/quotes/{quote_id}` now costs 1 token instead of 2 in
  `documented_endpoint_costs()`, as Kalshi documents.
- Doc comments no longer break a hyphenated word such as `per-subtrader` across two lines.

### Removed

- `Market::functional_strike`. Kalshi never filled it in and has removed it from the spec, so
  code that reads it no longer compiles.

### Fixed

- Confirm a subscription when Kalshi's `subscribed` reply leaves out the optional `id`. The
  client unsubscribed it instead and never reported it confirmed.
- Treat a frame with two different `type` keys as malformed. A trade could reach `on_message`
  as a ticker with empty prices.
- Keep an `ok` or `error` reply whose `sid` names another subscription than the one its command
  belongs to from moving that subscription's sequence or replacing the other's markets. An `ok`
  like that is reported, and the command waits for its real reply.
- Check the `seq` of a reply without a `sid` against the subscription whose command it answers.
- Drop empty and repeated entries from the lists in `update_subscription` replies, which the
  client would otherwise send again when it resubscribes.
- Complete a `get_snapshot` request only on its own subscription's snapshot.

## [0.12.1] - 2026-12-03

### Changed

- WebSocket data frames parse `msg` in the same pass as their envelope instead of reading it
  twice. In the benchmarks most frame types take 30–50% less time with Apple clang and GCC, and
  `market_lifecycle_v2` at least 16% less. Frames that hold `null` where the spec says a member
  is never null still take the two-step read and now cost 2–14% more; none turned up in 211,086
  live frames.

### Fixed

- Read WebSocket frames whose `type`, or `market_lifecycle_v2` `event_type`, contains a JSON
  escape such as `\u0074rade`. They were ignored, so an escaped `subscribed` reply never
  confirmed its subscription.
- Pick the message type of a `market_lifecycle_v2` frame that repeats `msg` from the last
  `msg`, which is the one its content is read from.

## [0.12.0] - 2026-12-03

### Added

- Follow Kalshi's latest published contracts (OpenAPI still labelled 3.39.0, AsyncAPI 2.0.0):
  - `KalshiClient::get_dlp_programs()` (`GET /dlp_programs`), with `GetDlpProgramsResponse`,
    `DlpBiddingProgram`, and `DlpIncentivizedProgram`. Kalshi's production and demo servers
    still answered 404 for this path when this release was cut.
  - Exact fixed-point dollar amounts beside the deprecated whole-cent ones:
    `GetBalanceResponse::portfolio_value_dollars`, `Settlement::revenue_dollars`, and
    `GetPortfolioRestingOrderTotalValueResponse::total_resting_order_value_dollars`.
  - `ws::MilestoneUpdated` (`milestone_updated`) on `ws::Channel::MarketLifecycleV2`, carrying
    the complete milestone as `RawJson`.

### Changed

- `AmendOrderV2Request::price` is now `std::optional`. Leave it unset for an expiry-only
  amendment, which keeps the resting price and queue position.
- A blank line in a spec description now ends a doc comment's first sentence, so two paragraphs
  no longer run together (`ws::Ticker::volume_fp` and three other members).

### Fixed

- A WebSocket data frame whose `msg` holds nothing but an enum value this SDK does not know
  (or, for an enum without an empty-string value, `""`) is now rejected as malformed instead
  of delivered as an all-default update. This covers plain and optional enum members
  ([#173](https://github.com/Reddimus/kalshi-cpp/issues/173),
  [#177](https://github.com/Reddimus/kalshi-cpp/issues/177)).
- `WebSocketClient::subscribe()` accepts `ws::UserFilter::Unset`, the spec's `""` default; it
  used to reject it as unknown.
- An `ok` reply carrying the id of a pending `subscribe` or `unsubscribe` no longer consumes that
  command, which left the subscription stuck in `Pending` or `Unsubscribing`.
- Reconnecting an `ebattle_scores` subscription no longer delivers a `ws::Updated` for the match
  IDs it restores, matching how markets restored by a resubscribe behave.
- Reading a bare JSON enum string without a null terminator, where the closing quote ends the
  buffer, now yields its value and rejects invalid escapes. It used to leave the value `Unknown`
  and accept invalid input. Every current caller reads enums inside an object, so no shipped
  parse was affected.
- `create_flight_disruption_market()` now rejects a `delayed` or `either` request without
  `delay_basis`, and a `cancelled` one with it, before sending; Kalshi answers both with
  `invalid_parameters`. Only `delay_minutes` was checked before.
- `example_stream_orderbook` now rebuilds its books after a sequence gap or an unparsable frame.
  It matched error text the SDK never sends, so a gap left stale books in place.
- A FetchContent build now defines the per-layer targets the installed package exports
  (`kalshi::kalshi_core`, `_auth`, `_http`, `_models`, `_ws`, and `_api`).
- The API reference no longer shows the build machine's path in Markdown page titles.
- A `WebSocketClient` destroyed inside its own callback no longer leaves its finished network
  thread unjoined until another client is destroyed elsewhere or the process exits. Apps that
  replace their client from a callback no longer accumulate thread stacks.
- `WebSocketClient::connect()` now returns `ErrorCode::InvalidRequest` unless the host in
  `WsConfig::url` is a DNS name, an IPv4 address, or a bracketed IPv6 address. libwebsockets
  reads a host that starts with `+` as a UNIX socket path, so `ws://+name/ws` connected to a
  local socket. IPv6 zone IDs such as `[fe80::1%eth0]` are no longer accepted.
- The WebSocket handshake's `Host` header now matches the URL: it includes a port other than
  the scheme's default and puts an IPv6 address in brackets. It used to carry the bare host.

### Security

- `WebSocketClient::connect()` now returns `ErrorCode::InvalidRequest` for a `wss://` URL whose
  host is an IPv6 address. With libwebsockets older than 5.1, the client accepted any
  certificate from a trusted authority for such a URL, whatever host it named. DNS names and
  IPv4 addresses were always checked.

## [0.11.0] - 2026-12-02

### Added

- Follow Predictions OpenAPI 3.39.0 and the updated AsyncAPI contract:
  - `Settlement::value_dollars`, the exact payout of a single Yes contract in fixed-point
    dollars (with `Settlement::value` marked deprecated).
  - `ws::Channel::CoverMarketLifecycle` (`cover_market_lifecycle`) and `ws::CoverMarketLifecycle`
    (alongside `ws::EventLifecycle` on that channel) for cover-market lifecycle events.

### Changed

- CMake (`CMakeLists.txt` and installed `kalshiConfig.cmake`) now enforces the documented
  libcurl 7.65+ minimum at configure time.
- The fetched Google Benchmark moves from v1.9.5 to v1.10.0.

### Fixed

- `HttpClient::request()` now signs after acquiring its internal lock, preventing stale
  `KALSHI-ACCESS-TIMESTAMP` headers under concurrent contention, and passes a non-null empty
  string to `CURLOPT_POSTFIELDS` on empty POST/PUT/DELETE bodies.
- `Signer::from_pem()` returns `ErrorCode::InvalidKey` (instead of `ErrorCode::SigningError`)
  when `BIO_new_mem_buf` allocation fails, matching `include/kalshi/signer.hpp`.
- WebSocket client & subscription hardening:
  - Enforce Kalshi's one-subscription-per-channel rule across all channels instead of only
    `OrderbookDelta`, so duplicate subscribes fail fast with `InvalidRequest` instead of
    stranding the second handle in `Pending`.
  - Distinguish explicit empty arrays (`[]`) from omitted lists (`skip_ticker_ack`) in
    `update_subscription` `ok` replies so server-pruned determined markets are cleared locally.
  - Queue pre-connect `Indexlist`/`UnderlyingList`/`Matchlist` queries for delivery after
    confirmation and reject non-mutating requests on connected subscriptions with no active
    markets.
  - Reject `ws::UserFilter::Unknown` on subscribe, avoid locking an unfiltered unsent
    subscription's selector on `DeleteMarkets`, drain newly adopted callback-destroyed threads
    in `Orphans::~Orphans()`, retry `keep_openssl_initialized()` after transient context
    creation failure, check `stopping` in `on_frame()` and `on_failed()`, fix the `lws_write`
    size comparison cast, shrink oversized `rx`/`tx` buffers after large frames, and read
    malformed-frame envelopes with `kWsReadOptions` so non-positive `seq` values are always
    dropped under GCC 15 `-O3`.
- Request validation and codegen:
  - Reject `Enum::Unknown` on optional and vector enum members of request bodies.
  - Enforce spec prose rules for `GetWeatherIndexParams` (`from` requires `to`),
    `GetConcertsParams` (`date_to >= date_from`), `CreateFCMPositionTransferRequest` (whole
    contracts), `CreateFlightDisruptionMarketRequest` (`delay_minutes` by cover), and
    `CreateWeatherPointMarketRequest` (`floor_value`/`cap_value` by `strike_type`).
  - Preserve full sentences across abbreviations (`e.g.`, `i.e.`) and parentheticals in
    generated `///` comments, preserve intermediate constraints across nested one-member
    `allOf`, avoid double `utf8_length` scans, and avoid heap allocations when decoding
    unescaped enum strings.
  - Fix quadratic token scanning and C++20/23 syntax handling in `tools/cpp_auto_audit.py`.

## [0.10.0] - 2026-12-01

### Added

- Follow Predictions OpenAPI 3.38.0:
  - `allowed_leg_misses` on `Market`, `RFQ`, `CreateQuoteRequest`, and
    `CreateRFQBatchQuoteRequest`, and on the `rfq_created` and `rfq_batch_created` WebSocket
    messages. It is the number of a combo's legs that may lose while the combo still pays Yes.
    A quote must state it when it is above 0. A combo without it has an unknown rule, not a
    standard one.
  - The `failed` transfer status, `IntraExchangeInstanceTransferStatus::Failed`. It read as
    `Unknown` before.
  - `GetPositionsParams::sort_by`, which orders event positions by ticker.
- `Error::retry_after` holds the wait from a `Retry-After` header, or from the `X-Retry-After`
  header of a 409 that pauses quoting.

### Changed

- Fields the spec marks deprecated say so in their documentation, with the replacement when
  the spec names one. Among them are `Market::title`, `Market::subtitle`,
  `BatchCancelOrdersRequest::ids`, and `MultivariateEventCollection::is_ordered`.
- `RetryingTransport` limits a `Retry-After` wait only by `RetryPolicy::max_delay`, as
  documented. Before, it also capped the wait at one hour.
- The fetched Glaze moves to v9.1.0. Its string reader no longer allocates for padding, so
  decoding a page of 1,000 markets makes 41% fewer allocations (17,013 to 10,013) and runs
  9% fewer instructions. `KALSHI_USE_SYSTEM_GLAZE=ON` still accepts Glaze 8.3 or newer.

## [0.9.12] - 2026-12-01

### Added

- `documented_endpoint_costs()` lists the endpoint token costs spec/openapi.yaml documents.
  It is generated from the spec, and `RateLimitConfig::costs` now defaults to it.

### Changed

- Request validation rejects contract counts with more than 2 decimal places, as
  `FixedPointCount` documents ([#156](https://github.com/Reddimus/kalshi-cpp/issues/156)).
- A `subscribed` confirmation naming a different channel than the one subscribed now fails
  that subscription with an error and unsubscribes the server's sid
  ([#160](https://github.com/Reddimus/kalshi-cpp/issues/160)).
- `kalshi/detail/http_path.hpp` is no longer installed. It was only ever an implementation
  detail.
- `connect()` now fails inside the state callback that `disconnect()` or a failed
  `connect()` runs on the caller's thread, as it already did on the network thread.

### Fixed

- `RateLimitConfig{}` charged every request the default 10 tokens, although the spec
  documents lower and higher costs. For example, it rejected batch cancels of more than 10
  orders locally, which Kalshi charges 2 tokens per order.
- `rate_limit_config()` now matches the account's endpoint costs, which Kalshi writes as
  `/a/:id` and `/a/*rest`. Before, every rule with a path parameter was ignored. The
  account's list also replaces the documented costs instead of adding to them, and, as in
  Kalshi's router, a fixed path such as `GET /portfolio/orders/queue_positions` is never
  charged as a path parameter's operation.
- `POST /flight_disruption_markets` draws from the Write budget, as the spec says.
- Request validation counts the characters of length-limited strings rather than their
  UTF-8 bytes. Before, a 30-character CJK concert search was rejected, while a
  1-character one was sent.
- A numeric query value with an exponent escapes its `+`, which a query string would read
  as a space.
- A `connect()` that fails while the client is reconnecting now reports `Disconnected`.
  Before, observers last heard `Reconnecting`, although the client had stopped and would
  not reconnect on its own.
- Each session reports `Disconnected` once. A `disconnect()` racing with giving up on
  reconnecting, an internal failure, or a failed `connect()` no longer reports it twice.
- A data frame on the sid of a subscription to another channel is dropped with an error
  instead of being delivered. Neither it nor a malformed frame of that other channel moves
  the subscription's sequence or resyncs it
  ([#158](https://github.com/Reddimus/kalshi-cpp/issues/158)).
- Reject WebSocket data frames whose `msg` holds only empty strings, including empty enum
  values ([#157](https://github.com/Reddimus/kalshi-cpp/issues/157)), and `list_subscriptions`
  entries with an empty channel ([#161](https://github.com/Reddimus/kalshi-cpp/issues/161)).
- Errors for malformed `subscribed` frames carry the frame's `msg.sid` and command `id`, and
  name the subscription the confirmation was for
  ([#155](https://github.com/Reddimus/kalshi-cpp/issues/155)).

## [0.9.11] - 2026-11-28

### Security

- Disable HTTP 3xx redirect following during WebSocket handshakes so signed `KALSHI-ACCESS-*` headers are never replayed to redirect targets.

### Added

- Support `match_ids` on `kalshi::ws::Updated` replies for `ebattle_scores` subscription updates.
- Support optional item containers (such as `GetStructuredTargetsResponse::structured_targets`) in `kalshi::collect_pages`, moving single-page results directly without copying.

### Changed

- Enforce required array bounds (`BatchCreateOrdersV2Request`, `BatchCancelOrdersV2Request`, `CreateMarketInMultivariateEventCollectionRequest`, `GetLiveDatasParams`, `GetEventForecastPercentilesHistoryParams`), order-group limit presence (`CreateOrderGroupRequest`, `UpdateOrderGroupLimitRequest`), mutually exclusive account/filter fields, `write`-requires-`read` API key scopes, and balanced path-template braces in request validation.
- Clear moved-from inline storage in `kalshi::FixedPoint` and manage `libcurl` global initialization via shared client ownership instead of a process-exit hook.

### Fixed

- Reject WebSocket data frames whose `msg` object carries only unrecognized members, nested all-null objects, or only an event discriminator ([#151](https://github.com/Reddimus/kalshi-cpp/issues/151)), and decode data envelopes in a single pass.
- Reject non-positive sequence numbers (`seq <= 0`) on `ok`, `error`, `unsubscribed`, and unsequenced data frames, and attach extracted `sid`/`seq` to malformed control frames.
- Prevent `ebattle_scores` reconnect match replays from multiplying across flapping drops, switch subscription list updates to O(N + M) deduplication, skip doomed `get_snapshot` commands on terminal subscription errors, and reconcile confirmed secondary subscription lists in `on_ok`.
- Stop the WebSocket service thread cleanly after non-reconnecting disconnects or exhausted retries, avoid spurious `Reconnecting` flicker on final failed attempts, guard `lws_context` against startup exceptions, and reject `connect_timeout <= 0`.
- Populate `Error::http_status` when HTTP responses exceed `max_response_bytes`, reject empty PEM strings and empty or NUL-containing key paths in `Signer`, omit spurious slashes before `?` or `#` in `request_url`, strip URL fragments in `RateLimitedTransport` routing, and reject negative or non-finite costs in `TokenBucket` while allowing zero-cost acquires immediately.
- Fix WebSocket codegen dependency ordering for nested element containers, reject multi-type unions and nullable array items, and add resync retry bounds and zero-count snapshot cleanup in `example_stream_orderbook`.
- Generate `include/kalshi/version.hpp` during Doxygen builds and export consumer CMake dependencies cleanly.

## [0.9.10] - 2026-11-28

### Fixed

- Reject WebSocket data frames whose `msg` object is empty (including all-null objects) or that
  omit a positive `seq` on sequenced channels
  ([#146](https://github.com/Reddimus/kalshi-cpp/issues/146)).
- Require non-empty path segments when matching `{param}` route rules in
  `RateLimitedTransport`
  ([#147](https://github.com/Reddimus/kalshi-cpp/issues/147)).

## [0.9.9] - 2026-11-27

### Fixed

- Preserve a sequence gap revealed by a malformed `list_subscriptions` reply in `Reaction::gap`
  instead of overwriting it with the list parse error, so `on_error` still receives the gap before
  the parse error
  ([#141](https://github.com/Reddimus/kalshi-cpp/issues/141)).
- Treat a replayed WebSocket frame at `INT64_MAX` as a replay rather than a missed-message gap
  ([#142](https://github.com/Reddimus/kalshi-cpp/issues/142)).

## [0.9.8] - 2026-11-27

### Fixed

- Validate `get_event_forecast_percentiles_history`'s `period_interval` (0, 1, 60 or 1440) and
  its `percentiles` (each 0 to 9999). The code generator dropped integer `enum` values and bounds
  on array items. It now checks both, and it stops when a request uses a schema keyword that
  `validate()` cannot check, such as `pattern`
  ([#135](https://github.com/Reddimus/kalshi-cpp/issues/135)).
- Enforce the prose rules that Kalshi rejects with 400 `invalid_parameters`:
  - `contracts` and `contracts_fp` on `create_rfq` must match;
  - `contracts_limit` and `contracts_limit_fp` on `create_order_group` and
    `update_order_group_limit` must match;
  - `target_cost_excludes_fees` needs a target cost on `create_rfq`, and children sized by target
    cost on `create_rfq_batch`;
  - every child of `create_rfq_batch` must be sized the same way, by contracts or by target cost.

  A zero `contracts` still counts as unset, as Kalshi reads it
  ([#136](https://github.com/Reddimus/kalshi-cpp/issues/136)).
- Charge `POST /fcm/positions/transfers` to its own `RateLimitConfig::fcm_transfer` bucket, as
  Kalshi meters it, instead of the Read bucket. FCM transfers no longer use up Read tokens, and
  bursts of them are paced. Kalshi publishes no size for this bucket, so it defaults to the
  intra-account transfer bucket's 600 tokens, refilling at 10 per second
  ([#137](https://github.com/Reddimus/kalshi-cpp/issues/137)).
- Choose the same `RateLimitedTransport` bucket and cost for a path without its leading slash,
  which `HttpClient` accepts. Such a path fell through to Read for balance, transfers and every
  Write operation, and endpoint cost rules did not match it.

## [0.9.7] - 2026-11-26

### Fixed

- Send a string literal or `const char*` passed to the internal query builder as text. It bound
  to the `bool` overload and went out as `key=true`. No shipped operation passed one
  ([#130](https://github.com/Reddimus/kalshi-cpp/issues/130)).
- Enforce the limits the spec gives only as go-validator tags (`x-oapi-codegen-extra-tags`).
  Requests that break them now fail with `InvalidRequest` before they are sent, instead of
  getting a 400 from the server. Covered:
  - latitude and longitude ranges;
  - `YYYY-MM-DD` dates on the weather, flight and concert market requests and on the concert and
    flight queries;
  - letter and digit rules, and lengths, for flight carriers, flight numbers and airport codes;
  - `delay_minutes >= 1` and a non-zero `position_centicount`;
  - non-negative exchange and subaccount indexes;
  - candlestick `period_interval` of 1, 60 or 1440;
  - `get_market_orderbooks` tickers of at most 200 characters.

  `create_subaccount` now validates its body
  ([#131](https://github.com/Reddimus/kalshi-cpp/issues/131)).

## [0.9.6] - 2026-11-24

### Fixed

- Charge one item in `RateLimitedTransport::cost()` for batch bodies that hold empty array slots
  (such as trailing commas) or content after the top-level object, instead of counting each empty
  slot as an order and ignoring the trailing content
  ([#123](https://github.com/Reddimus/kalshi-cpp/issues/123)).
- Report a missed-message gap to `on_error` when a malformed WebSocket frame or a sequenced
  `error` frame skips a sequence number, before that frame's own error. The skip used to move
  `last_seq` forward silently, so with `resync_on_gap` off, or on channels without snapshots such
  as `trade`, the missed message went unreported
  ([#125](https://github.com/Reddimus/kalshi-cpp/issues/125)).

## [0.9.5] - 2026-11-22

### Fixed

- Reject WebSocket data frames missing `sid`, carrying `sid < 1`, or missing a JSON object `msg`
  as malformed instead of delivering default-filled updates
  ([#112](https://github.com/Reddimus/kalshi-cpp/issues/112)).
- Reject `subscribed` frames whose `sid` collides with another live subscription without
  corrupting routing, and ignore replayed `subscribed` confirmations for an already-live `sid`
  instead of sending `unsubscribe`
  ([#113](https://github.com/Reddimus/kalshi-cpp/issues/113)).
- Ignore replayed and out-of-order WebSocket sequence numbers (`seq <= last_seq`) without
  reporting a missed-message gap, requesting a snapshot resync, or rewinding `last_seq`
  ([#114](https://github.com/Reddimus/kalshi-cpp/issues/114)).
- Drop WebSocket data frames whose `sid` does not belong to a live subscription instead of
  delivering unattributed updates after unsubscribe or reconnect
  ([#118](https://github.com/Reddimus/kalshi-cpp/issues/118)).
- Extract optional `sid` and `seq` from malformed WebSocket data frames so active
  `orderbook_delta` subscriptions attach the error, record the sequence number, and request a
  `get_snapshot` resync when `resync_on_gap` is enabled
  ([#120](https://github.com/Reddimus/kalshi-cpp/issues/120)).
- Enforce OpenAPI schema bounds (`minimum`, `maximum`, `minItems`, `maxItems`, `minLength`,
  `maxLength`) and prose-only cross-field rules in client-side validation for request bodies
  (`DecreaseOrderV2Request`, `CreateRFQBatchChild`, `CreateRFQBatchRequest`,
  `CreateOrderV2Request`, `CreateOrderWithExitTriggerRequest`, `AmendOrderV2Request`,
  `ProposeBlockTradeRequest`) and query-parameter structs (`GetMarketsParams`,
  `GetWeatherIndexParams`, `GetHistoricalMarketsParams`, `GetEventsParams`, and others),
  returning `InvalidRequest` before sending
  ([#115](https://github.com/Reddimus/kalshi-cpp/issues/115),
  [#117](https://github.com/Reddimus/kalshi-cpp/issues/117),
  [#119](https://github.com/Reddimus/kalshi-cpp/issues/119)).

### Docs

- `Signer::from_pem_file` documents two existing behaviours. Opening a FIFO waits for a
  writer, so the call blocks until one appears. Where building the error itself must
  allocate, running out of memory can throw `std::bad_alloc` instead of returning
  `InvalidKey`: MSVC builds with a nonzero `_ITERATOR_DEBUG_LEVEL` (the Debug default), and
  libstdc++'s old copy-on-write string ABI.

### Tests

- A loopback test checks that paths holding raw bytes above 0x7f are signed as libcurl sends
  them: percent-encoded from 7.84, raw before. The suite passes against libcurl 7.65.0, 7.81.0,
  7.83.1, and 7.84.0.

## [0.9.4] - 2026-11-20

### Fixed

- `WebSocketClient::subscribe` and `update_subscription` return `InvalidRequest`, without
  sending anything, when `index_ids`, `underlying_tickers`, or `match_ids` holds an empty
  string. The server acknowledged such a command, but no index, underlying, or match has an
  empty ID, so the subscription streamed nothing
  ([#106](https://github.com/Reddimus/kalshi-cpp/issues/106)).

## [0.9.3] - 2026-11-20

### Fixed

- `WebSocketClient::subscribe` returns `InvalidRequest`, without sending anything, when more
  than one of `market_ticker`, `market_tickers`, `market_id`, and `market_ids` names markets,
  or when a ticker or ID is empty. `update_subscription` rejects the same selectors, and
  market changes named by ID on a subscription that names markets by ticker, or the reverse.
  Such a subscription was sent and sent again on every reconnect
  ([#100](https://github.com/Reddimus/kalshi-cpp/issues/100)).
- Return `InvalidRequest` locally for commands the spec's error table rejects, instead of
  sending them. `subscribe` rejects `shard_key` without `shard_factor`, a `shard_factor`
  outside 1 to 100, and a `shard_key` below 0 or not below `shard_factor`.
  `update_subscription` rejects `subscribe_matches`, `unsubscribe_matches`,
  `subscribe_indices`, `unsubscribe_indices`, `subscribe_underlyings`, and
  `unsubscribe_underlyings` without their lists; `add_markets`, `delete_markets`, and
  `get_snapshot` without a market; and actions on channels the spec does not give them:
  index actions outside the CF Benchmarks channels, underlying actions outside `pyth_value`,
  match actions outside `ebattle_scores`, `get_snapshot` outside `orderbook_delta`, and
  market changes on those four channels
  ([#101](https://github.com/Reddimus/kalshi-cpp/issues/101)).
- Resubscribe with markets named one way after an `ok` reply lists them both by ticker and by
  ID. The registry kept both lists, so the next resubscribe contradicted itself.
- Keep a subscription alive across a reconnect when the server rejects an update it had not
  answered before the connection dropped. Such updates were treated as applied and folded
  into the resubscribe, so one bad ticker made the server reject the whole subscribe and the
  handle was removed. The resubscribe now carries only confirmed updates; the others, and
  updates held for a confirmation, follow it as separate commands in their original order,
  and a rejection is reported in `on_error`. A subscription whose markets were all removed
  still subscribes with its new markets rather than every market, and `get_snapshot`
  requests from the old connection are not sent again, since the new subscription sends
  fresh snapshots.

## [0.9.2] - 2026-11-20

### Fixed

- Stop CMake from warning about an OpenSSL mismatch when libwebsockets comes from vcpkg. vcpkg
  lists each library in a per-configuration generator expression, which the check compared as
  a path. Only plain paths, such as Homebrew's, are compared now.

## [0.9.1] - 2026-11-20

### Fixed

- Finish an unsubscribe when the `unsubscribed` confirmation has no `seq`. The confirmation was
  dropped as malformed, so the subscription never ended and a new `orderbook_delta`
  subscription was refused until the next reconnect.
- Load a key from a FIFO or pipe when a signal interrupts `Signer::from_pem_file` while it waits
  for a writer to open the other end. Only an interrupted read was retried before.
- Keep the key file's descriptor out of child processes started while `Signer::from_pem_file`
  reads it.
- Leave libwebsockets' WebSocket trust store alone when it uses GnuTLS, Schannel, BearSSL,
  OpenHiTLS, PolarSSL, or CyaSSL for TLS. The SDK would have passed their TLS contexts to
  OpenSSL, corrupting memory.
- `HttpClient::request` returns `InvalidRequest`, without sending anything, for a base URL
  with no host once its user information and port are removed, such as
  `https://:443/trade-api/v2`. It returned `NetworkError`.
- `HttpClient::request` returns `InvalidRequest`, without sending anything, when the base URL or
  the request path has a `.` or `..` segment, `%2e` included. libcurl removed those segments
  before sending, so the request was signed over a path the server never received
  ([#95](https://github.com/Reddimus/kalshi-cpp/issues/95)).
- Sign each REST request over the path libcurl actually sends. libcurl rewrites some paths
  while parsing them, and each version differently: 8.22, which vcpkg ships for Windows,
  uppercases percent escapes, so a path such as `/markets/a%2fb` failed authentication.

### Changed

- `Signer::from_pem_file` reads with the operating system's file calls instead of C stdio, so
  no stream buffer outside its own, which it wipes, can hold key bytes.
- CMake warns when libwebsockets' CMake package links a different OpenSSL from the one found
  for kalshi-cpp. Both must be the same, because the SDK calls OpenSSL on libwebsockets' TLS
  connections. The README's macOS steps now build against the OpenSSL that Homebrew's
  libwebsockets links.
- kalshi-cpp needs libcurl 7.65 or newer.
- A base URL and request path that libcurl cannot parse return `InvalidRequest`, without
  sending anything, instead of `NetworkError`.

## [0.9.0] - 2026-11-20

### Added

- Follow Predictions OpenAPI 3.37.0: cancel and reject block-trade proposals, on-request weather
  point, concert cancellation, and flight disruption markets, and incentive schedules.
- Support the `ebattle_scores` WebSocket channel with `subscribe_matches`, `unsubscribe_matches`,
  and `matchlist`. Matches are added again after each reconnect, since a subscribe carries none.
- Add `RateLimitConfig::transfer` for intra-account transfers, which Kalshi meters in their own
  bucket of 600 tokens per minute.
- Add the `KALSHI_INSTALL` CMake option, on by default only for a top-level build.
- Add [ARCHITECTURE.md](https://github.com/Reddimus/kalshi-cpp/blob/main/ARCHITECTURE.md), an
  overview of the layers, request flow, and WebSocket lifecycle.

### Changed

- Remove `Market::expiration_time`, which the upstream contract no longer lists.
- Name the subscription with `sid` in `update_subscription` commands. Every command variant
  accepts it, and eBattle updates require it.
- Reject market changes to a ticker subscription sent without markets, which Kalshi answers
  with error 13 while it keeps streaming every market.
- A FetchContent consumer's install no longer installs kalshi-cpp. Set `KALSHI_INSTALL=ON` to
  keep the old behavior.
- Build the static libraries as position-independent code unless
  `CMAKE_POSITION_INDEPENDENT_CODE` is set, so they can link into shared libraries.
- `WebSocketClient::connect()` rejects a non-positive `ping_interval` and an `idle_timeout` no
  longer than it, which would drop healthy connections.
- `Signer::from_pem` accepts RSA-PSS keys ([#90](https://github.com/Reddimus/kalshi-cpp/issues/90)) and signs a test message while loading.
  A key that cannot produce Kalshi's signature now fails there with `InvalidKey` instead of on
  every request: an RSA-PSS key restricted to another digest, another MGF1 digest, or a longer
  salt, or an RSA key shorter than 522 bits.
- `Signer::from_pem_file` rejects key files larger than 1 MiB.
- `HttpClient::request` returns `InvalidRequest` when `ClientConfig::base_url` names no host or
  contains a query string or a fragment, or when `timeout` or `connect_timeout` is zero or
  negative.
- WebSocket `subscribed`, `unsubscribed`, and `error` messages that lack a field Kalshi's
  contract requires, and those and `ok` messages that carry a subscription ID below 1, are
  reported through `on_error` and otherwise ignored. Only an `ok` that answers
  `list_subscriptions` has its contents checked.
- An HTTP response larger than `max_response_bytes` returns `ParseError` instead of
  `InvalidRequest`. The request was sent by then and may have taken effect, which
  `InvalidRequest` denied.
- Glaze, GoogleTest, and Google Benchmark are downloaded as release archives pinned by
  SHA-256 instead of by git tag, so a moved tag fails the build instead of changing it.

### Fixed

- Reject `market_id` and `market_ids` outside the ticker channel. An orderbook subscribed by ID
  received no snapshots and could not recover from a gap
  ([#85](https://github.com/Reddimus/kalshi-cpp/issues/85)).
- Retry HTTP 408 responses like network errors: reads by default, writes only with
  `retry_writes` ([#86](https://github.com/Reddimus/kalshi-cpp/issues/86)).
- Keep public enum names stable when the upstream contract reorders its schemas.
- Charge exit triggers, target balance allocation, API usage upgrades, block-trade accepts, and
  weather point and concert market creation to the Write bucket, and block-trade proposals,
  rejections, and cancels to Read, matching Kalshi's assignments.
- Fail calls on a moved-from `KalshiClient` with `NetworkError`, and `scaled_integer` on a
  moved-from `FixedPoint` with `InvalidRequest`, instead of crashing.
- Bound the parallel jobs in `tools/test_consumers.sh` by `JOBS`.
- Report sequence gaps that an orderbook snapshot or an `ok` or `error` frame reveals; they
  share the subscription's sequence.
- Complete `get_snapshot` and other commands whose reply is a data message, so they no longer
  accumulate on a long-lived connection.
- Treat error 7 on an unsubscribe as the end of the subscription, and deliver `Unsubscribed`
  for unsubscribes still pending when the connection drops.
- Return `InvalidKey` from `Signer::from_pem_file` instead of throwing when a key file opens
  but cannot be read, such as a directory ([#89](https://github.com/Reddimus/kalshi-cpp/issues/89)).
- Wipe key file contents from memory before freeing it, and stop reading endless files such
  as `/dev/zero`.
- Keep a base URL's query string or fragment out of the signed request path ([#84](https://github.com/Reddimus/kalshi-cpp/issues/84)).
- Stop a zero or negative HTTP timeout from disabling the timeout and letting requests hang
  ([#87](https://github.com/Reddimus/kalshi-cpp/issues/87)).
- Stop a `subscribed` message without a subscription ID from confirming a subscription as
  ID 0 or sending an `unsubscribe` for ID 0 ([#88](https://github.com/Reddimus/kalshi-cpp/issues/88)).
- Report a malformed `list_subscriptions` reply as an error instead of an empty list.
- Reject `.` and `..` as path parameters such as a market ticker. They reached a different
  route than the one requested, which could answer with another resource's data.
- Trust only OpenSSL's default verify paths for WebSocket TLS, which `SSL_CERT_FILE` and
  `SSL_CERT_DIR` override, plus the system's root certificates on Windows. libwebsockets also
  trusted a `../share` directory relative to the working directory.
- Report and retry a reconnect attempt whose handshake cannot be signed, instead of staying
  in `Reconnecting` for good.
- Publish a release only after CI passes on the tagged commit itself. A pull request's run no
  longer counts, and a cancelled run is started again.

## [0.8.0] - 2026-11-03

### Added

- Follow Predictions OpenAPI 3.35.0: credit history and event-contract exit triggers.
- Support WebSocket order-book update intervals and the refreshed message fields.

### Changed

- Remove `kalshi::ws::Channel::BatchCommunications`, which the upstream contract no longer lists.

### Fixed

- Reject invalid update intervals, duplicate orderbook handles, and updates during unsubscribe.
  Use `add_markets` to extend an open handle.
- Request fresh snapshots after invalid data in the orderbook example; reject exit triggers without a leg.

- Follow `next_cursor` when collecting incentive-program pages and stop cursor cycles.
- Keep public headers compatible with Windows `min` and `max` macros.
- Reject leap-second timestamps instead of silently returning another instant.

- Accept case-insensitive WebSocket URL schemes.
- Read all portfolio pages and reject malformed or overflowing order-book updates in examples.

- Dispatch missing CI runs before release and leave time for publication.

- Keep emptied market filters from broadening subscriptions after reconnect.
- Preserve subscription handles when the server rejects an unsubscribe.
- Remove stopped subscriptions after terminal channel errors so callers can resubscribe.

## [0.7.1] - 2026-10-25

### Fixed

- Release replaced WebSocket callback captures outside the registration mutex,
  so captured-object cleanup can safely register another callback.

## [0.7.0] - 2026-10-25

### Changed

- Refresh Predictions OpenAPI to 3.34.0: 128 operations, including ten
  prelaunch RFQ-batch operations. AsyncAPI adds batch communications and
  optional server-send timestamps on data and control messages.

### Fixed

- Reject malformed JSON, trailing data, and invalid JSON hidden by null fallback.
- Pace balance requests independently and classify RFQ-batch writes correctly.
- Bound HTTP response bodies, contain callback exceptions, preserve headers on
  allocation failure, and reject non-HTTP protocols.
- Keep retry jitter effective at its cap and bound extreme retry, rate-limit,
  and WebSocket reconnect durations.
- Bound WebSocket messages, contain callback exceptions, and prevent sequence
  counter overflow.
- Reject control bytes in WebSocket URLs and invalid API-key identifiers.
- Use the default HTTP client when a null transport is supplied.
- Deploy API documentation only from its matching release tag.

### Added

- vcpkg has a `kalshi-cpp` port. Add it to `vcpkg.json` and use
  `find_package(kalshi CONFIG REQUIRED)`; the README shows how.

## [0.6.2] - 2026-09-25

### Fixed

- `RateLimitedTransport` counted a batch's orders past the end of the body
  it was given. A truncated body was read one byte beyond its end, and a
  view over the start of a longer buffer was counted from the bytes after
  it. Counting also no longer copies each order: 20 orders now take 6
  allocations instead of 26.
- A connection the peer reset can no longer end the process with SIGPIPE.
  `WebSocketClient` relied on libwebsockets ignoring SIGPIPE process-wide,
  which an application that restores the default handler undoes. Its sockets
  now set `SO_NOSIGPIPE` where the OS has it (macOS and the BSDs, which signal
  the whole process), and its network thread blocks SIGPIPE (Linux, which
  signals the writing thread). Callbacks on that thread see SIGPIPE blocked.
- On macOS, the benchmarks' `allocs` and `alloc_bytes` no longer count the
  allocation that recording the `instructions` counter makes.

### Changed

- `KALSHI_NATIVE_ARCH` stops at configure time when the compiler rejects
  `-march=native` for the target, as in universal macOS builds, instead of
  failing mid-build.
- `make lint`, `make format`, and `make tidy` find Homebrew's keg-only
  `llvm@18` without `PATH` changes.
- README is shorter and states the macOS 13.3 minimum deployment target, which
  CI now builds against.

## [0.6.1] - 2026-09-25

### Fixed

- Public headers compile without warnings under `-Wall -Wextra -Wpedantic`,
  so projects that build with `-Werror` can include them. `Error` values in
  `error.hpp` and `fixed_point.hpp` left a field uninitialized, which
  `-Wmissing-field-initializers` reported. The consumer check now builds with
  those flags.
- A request refused by the local rate limiter reports `http_status` 0, since
  no server answered; it reported 429.
- README's examples copy the `Signer` instead of moving it, so later snippets
  still have a key, and its Ubuntu setup installs a compiler and a new enough
  CMake. The docs, comments, and pre-commit hook were corrected where the
  final review found them out of date.

## [0.6.0] - 2026-09-25

0.6.0 rebuilds the SDK from Kalshi's published specs. `KalshiClient` covers all
117 Predictions REST operations and `WebSocketClient` every channel, with the
specs' names and types. The WebSocket client reconnects and resubscribes on its
own, and Ed25519 keys, retries, and rate limits are new. This release breaks
the 0.5 API; "Migrating from 0.5" below lists what changed.

### Added

- An API reference built from the headers with `make docs` and published to
  <https://reddimus.github.io/kalshi-cpp/> for each release.
- `WebSocketClient` covers every channel and command in Kalshi's AsyncAPI
  document: all 13 channels, `update_subscription` for markets, snapshots, CF
  Benchmarks indices, and Pyth underlyings, and `list_subscriptions`. Message
  types in `kalshi/ws_models.hpp` are generated from `spec/asyncapi.yaml`, and
  [docs/channels.md](https://github.com/Reddimus/kalshi-cpp/blob/main/docs/channels.md) maps channels to them.
- The WebSocket client reconnects with backoff after a dropped connection,
  signs each attempt, and resubscribes with each subscription's current
  markets. `ws::Subscription` handles survive reconnects, and every
  `ws::Update` names its subscription.
- Commands on a subscription the server has not confirmed yet wait for the
  confirmation, so they never name a stale `sid`.
- Skipped sequence numbers are reported to `on_error`, and order book gaps
  request fresh snapshots (`WsConfig::resync_on_gap`).
- `WsConfig::connect_timeout`, `ping_interval`, `idle_timeout`, and
  `max_reconnect_delay`. A silent connection is pinged and then dropped, which
  triggers a reconnect.
- `WsError` carries the failed command's `id`, `sid`, `seq`, and subscription,
  and `WsState` reports connecting, connected, reconnecting, and disconnected.
- `KalshiClient` covers all 117 operations in Kalshi Predictions OpenAPI 3.31.0,
  up from 70. New areas include historical data, live data, fee changes, event
  candlesticks and forecasts, order-group triggers and limits, intra-exchange
  transfers, target balance allocation, block trades, API usage levels, search
  filters, and FCM. [docs/operations.md](https://github.com/Reddimus/kalshi-cpp/blob/main/docs/operations.md) lists every one.
- `tools/codegen/generate.py` generates the client, models, route tests, and
  operation list from the vendored `spec/openapi.yaml`. CI fails if they drift.
- Requests are validated before sending: required fields must be set and
  fixed-point strings must parse.
- `ErrorCode::NotFound` and `Error::api_code` (Kalshi's machine-readable code).
  HTTP errors map to specific codes and keep Kalshi's error message.
- Response parsing tolerates `null` where Kalshi's spec says a field cannot be
  null, and unknown enum values read as `Unknown` instead of failing.
- `collect_pages()` follows cursors for any list operation. `to_cents()`,
  `to_contracts()`, and `parse_timestamp()` convert exact wire values.
- Ed25519 API keys, which Kalshi recommends. `Signer` picks RSA-PSS or Ed25519
  from the loaded key and reports it through `key_type()`.
- `HttpClient(ClientConfig)` sends unauthenticated requests for public market
  data, so no API key is needed to read markets.
- `Environment::{Production, Demo}` with `rest_base_url()`, `websocket_url()`,
  `ClientConfig::for_environment()`, and `WsConfig::for_environment()`.
- `RetryingTransport`, a transport decorator that retries network errors, 429s,
  and 5xx responses with backoff. Writes (POST, PUT, DELETE) retry only on 429
  unless `RetryPolicy::retry_writes` is set, so an order is never placed twice
  and a canceled order never reports a spurious failure. `Retry-After` is
  honored up to `max_delay`.
- `TokenBucket` and `RateLimitedTransport`, which pace requests to Kalshi's
  Read and Write token budgets. Waiters reserve tokens, so large batches are
  served in order instead of being starved. Defaults match the Basic tier, and
  `rate_limit_config()` builds the account's real budgets from
  `get_account_api_limits()` and `get_account_endpoint_costs()`.
- `HttpResponse::header()` for case-insensitive header lookup.

### Changed

- libwebsockets is found through its own CMake package when one is installed
  (vcpkg, Homebrew, and Ubuntu ship one), with pkg-config as the fallback on
  every platform. The installed `kalshiConfig.cmake` finds it the same way and
  reports kalshi-cpp as not found, instead of stopping, when it is missing.
- CMake 3.31 or newer is required when Glaze is fetched (Glaze's own
  minimum), or 3.21 with `KALSHI_USE_SYSTEM_GLAZE=ON`. Glaze 8.3 or newer is
  enforced at compile time.
- Release builds no longer force `-march=x86-64-v3` or LTO. Both are opt-in
  through `KALSHI_NATIVE_ARCH` and `KALSHI_ENABLE_LTO` and apply only to
  kalshi-cpp's own targets.
- Tests and examples build by default only when kalshi-cpp is the top-level
  project, so FetchContent consumers no longer need to turn them off.
- The installed package version now uses `SameMinorVersion` compatibility,
  because 0.x minor releases may break the API.
- Glaze moved to v9.0.0. Set `KALSHI_USE_SYSTEM_GLAZE=ON` to build against an
  installed Glaze 8.3 or newer.
- `make bench` runs a Google Benchmark suite (`KALSHI_BUILD_BENCHMARKS`) in
  place of `tools/bench.sh`, which timed examples that exit immediately
  without credentials.
- The examples are now `market_data`, `portfolio`, `place_and_cancel_order`
  (demo only), and `stream_orderbook`, built as `example_NAME`. `make run-NAME`
  loads `.env` but no longer decodes `KALSHI_API_PRIVATE_KEY`; point
  `KALSHI_API_KEY_FILE` at a PEM file instead.
- `make configure-debug` and `make bench-compare` are gone. Use `make debug`,
  and compare `make bench` runs with Google Benchmark's `compare.py`.
- Tags with a pre-release suffix no longer trigger the release workflow. They
  never matched the CMake version check and could not publish.

### Removed

- The hand-written WebSocket frame scanners (`kalshi/detail/ws_json.hpp`),
  `classify_lifecycle_event()`, and the integer cent and contract fields on
  WebSocket messages; use `to_cents()` and `to_contracts()`.
- The hand-written REST parsers, the 0.5 model headers (`kalshi/models/`), and
  the deprecated methods for routes Kalshi removed (announcements, search, live
  data by ticker, bundle lookup, generic communications).
- `RateLimiter` and `ScopedRateLimit`. They counted one token per
  millisecond-resolution interval and could not express Kalshi's budgets; use
  `TokenBucket`.
- `RetryingClient`, `with_retry()`, `calculate_retry_delay()`, and
  `RetryResult`. Use `RetryingTransport` and `retry_delay()`.
  `should_retry()` now takes the HTTP method.
- `build_paginated_query()`, which did not percent-encode the cursor.

### Migrating from 0.5

- WebSocket: `subscribe(ws::Channel, ws::SubscribeParams)` replaces
  `subscribe_orderbook()` and the other per-channel methods and returns a
  `ws::Subscription`. Messages arrive as `ws::Update<T>`, such as
  `ws::Update<ws::OrderbookDelta>`, with the payload in `msg` and field names
  from the spec. `on_state_change` receives a `WsState`, and
  `max_reconnect_attempts` now defaults to 0 (keep trying).
- Subscriptions can be made before `connect()`; they are sent once connected.
  `disconnect()` forgets them.
- Models, parameters, and responses now use the spec's names and types from
  `kalshi/models.hpp`. For example, `get_markets()` returns
  `GetMarketsResponse{markets, cursor}`, orders use `CreateOrderV2Request`, and
  `Order::ticker` replaces `Order::market_ticker`. Responses with one field
  return that field directly (`get_market()` returns `Market`).
- Timestamps stay RFC 3339 strings; `parse_timestamp()` converts them. The
  integer cent and contract views are gone; `to_cents()` and `to_contracts()`
  convert exactly or fail.
- Methods drop Kalshi's "V2" suffix (`create_order`, `cancel_order`,
  `batch_create_orders`). Methods for routes Kalshi removed are gone.
- Path parameters are percent-encoded, and an empty one fails with
  `InvalidRequest` instead of silently calling a different route.
- `ErrorCode::Ok`, `Error::ok()`, and `Error::is_ok()` are gone; a `Result`
  holds either a value or an error. `ErrorCode::NotFound` is new, so the
  enumerators' numeric values changed. Any other 4xx is `InvalidRequest`, and
  408 is `NetworkError`.
- `KalshiClient` takes a `std::shared_ptr<const HttpTransport>`, and
  `http_client()` and the non-const `transport()` are gone.
- `collect_pages()` replaces `PaginatedIterator`, `Cursor`,
  `PaginationParams`, and `PaginatedResponse`.
- `derive_outcome_side()` and `derive_book_side()` are now `outcome_side()`
  and `book_side()`, in `kalshi/helpers.hpp`. They return `Unknown` when the
  side or action is `Unknown`.
- `Signer` is copyable, and `WebSocketClient` stores its own copy, so the
  signer no longer has to outlive the client.
- `HttpResponse::status_code` is an `int`. `ClientConfig::timeout` is in
  milliseconds (assigning `std::chrono::seconds` still works), and
  `ClientConfig::connect_timeout` is new.
- `HttpClient`'s constructors are `explicit`.
- OpenSSL 3.0 or newer is required.
- Key-loading failures (unreadable file, malformed or encrypted PEM,
  unsupported algorithm) return `ErrorCode::InvalidKey`.

### Fixed

- WebSocket error frames keep the server's message; the client read a
  `message` key Kalshi does not send and always fell back to a generic name.
- `update_subscription` no longer sends an undocumented `channel` parameter,
  and fill `action` values such as `sell_to_close` no longer read as `buy`.
- `connect()` returns the actual failure at once instead of waiting 10
  seconds and reporting a timeout.
- Sends from other threads no longer call libwebsockets directly, which it
  does not allow; they wake the network thread instead.
- Destroying a `WebSocketClient` inside one of its own callbacks is safe.
- With libwebsockets 4.4 or newer, ending a WebSocket session no longer shuts
  down OpenSSL for the whole process. Every later TLS connection failed after
  that, REST calls included.
- A POST with an empty body (for example `create_subaccount()`) no longer makes
  libcurl read the request body from standard input.
- Timeouts pass `long` values to libcurl; the `int64` passed before was
  undefined behavior on Windows.
- Requests set `CURLOPT_NOSIGNAL`, a connect timeout, TCP keepalive, gzip, and
  a `kalshi-cpp/<version>` User-Agent.
- Encrypted private keys fail with an error instead of prompting for a
  passphrase on the terminal. Unsupported key types fail when loaded rather
  than on the first request, and file errors name the path.
- OpenSSL, libcurl, and libwebsockets are private link dependencies. The
  unused build-tree `export()` file is gone; use `cmake --install` or
  FetchContent.
- `make` uses every CPU on macOS, and `make install-hooks` works in worktrees.

## [0.5.2] - 2026-09-04

### Fixed

- Validate WebSocket schemes, hosts, ports, IPv6 literals, and fragments before
  opening a connection. Invalid configuration now returns `InvalidRequest`
  instead of throwing from `std::stoi` or reaching the network.
- Guard the libwebsockets connection handle with the send-queue mutex, and
  retire it before the context that owns it is destroyed. Calling `connect()`
  or `disconnect()` while another thread queued a subscription was a data race,
  and could hand libwebsockets a handle from a destroyed context.
- Sign WebSocket paths without query parameters, matching Kalshi's current
  authentication contract while preserving the query in the upgrade request.
- Keep moved-from `Signer` and `HttpClient` objects safe to inspect and reject
  work through them with typed errors.
- Stop allocating inside the `noexcept` `HttpClient::config()` and
  `WebSocketClient::config()` accessors. Their moved-from sentinels were
  function-local statics whose construction could throw, which would call
  `std::terminate` rather than return.
- Give public error, HTTP response, order-book entry, and retry-result
  aggregates deterministic scalar defaults.
- Preserve library-size totals in `tools/bench.sh`; piping the prior loop into
  `sort` discarded the totals in a subshell.
- Correct the candlestick example to use the current `series_ticker` route.
- Replace stale directory guides that described a removed test framework,
  missing Makefiles, and an incomplete source layout.

### Performance

- Parse WebSocket frames from `std::string_view` without copying the full frame
  or allocating a quoted search string for each field. The receive benchmark
  now guards this path alongside request serialization.

### Security

- Generate test-only RSA keys at runtime instead of storing a private-key-shaped
  fixture in two test files. A clean tracked-tree secret scan now reports no
  findings.

## [0.5.1] - 2026-09-03

### Fixed

- Made the documented `kalshi::kalshi` target available to FetchContent
  consumers, matching the installed package interface.

## [0.5.0] - 2026-09-03

### Changed

- Corrected request signing to include the full API path and exclude the query
  string, matching Kalshi's current authentication contract.
- Preserved existing aggregate member prefixes while appending v0.5 fields.
- Added current RFQ-scoped quote routes alongside the generic quote routes.
- Updated supported WebSocket frames with current exact fields and canonical
  direction models. User callbacks now run outside internal locks, and a
  callback-triggered disconnect never joins its own service thread.
- Migrated event-market create, amend, decrease, cancel, batch, and cancel-all
  operations to the current single-book V2 contracts. Ambiguous legacy order
  bodies now fail before transport.
- Preserved REST and WebSocket fixed-point values as exact strings. Legacy
  integer views are populated only when conversion is lossless and in range.
- Added exchange-shard fields and filters across markets, orders, fills,
  positions, settlements, and lifecycle events.
- Updated Predictions routes and filters for trades, series, events,
  orderbooks, queue positions, communications, API keys, and user timestamps.
- Added current filters for nested event markets, Series volume, structured
  targets, incentives, milestones, and block trades. Array query parameters
  now use the repeated-key encoding required by the published contract.
- Added `get_events_response()` for event-list milestone expansions and
  preserved arbitrary Series product metadata as exact JSON.
- Preserved API-key scopes and location-attestation expiry, Series tags and
  prohibitions, milestone ticker lists, and order-group order IDs.
- Preserved compact order-mutation fields, including average fill price and
  average fee paid. Create, amend, and batch-create results recover canonical
  direction from their requests; decrease results report when direction was
  absent instead of presenting a guessed direction as authoritative.
- Matched exact success statuses for order batches and subaccount creation,
  and separated successful batch items from per-item errors.
- Rejected removed filters and conflicting legacy request fields before
  transport so migrations cannot silently broaden queries or change orders.
- Canonical ask orders now require `discard_legacy_direction=true` when they
  intentionally replace the default legacy Yes/Buy direction.
- RFQ creation now requires `discard_legacy_direction=true` to acknowledge
  that the current RFQ contract has no direction fields.
- Kept the legacy subaccount-transfer amount as an exact cents alias and
  rejected conflicting dual values.
- Removed network calls to deleted announcement and generic search operations.
  Legacy generic communications, collection lookup, and ticker-based live-data
  methods now return `InvalidRequest` instead of calling stale routes.
- Added injectable HTTP transport support. libcurl initialization is
  process-safe, requests on one client are serialized, and TLS peer and host
  verification are controlled together.
- Updated Glaze to 8.3.0 and GoogleTest to 1.18.0. CI now checks project
  warnings, sanitizers, clang-tidy, installed-package consumption, and
  FetchContent consumption.

### Added

- `FixedPoint` for checked, exact decimal conversion.
- Operation-contract tests that assert routes, verbs, encoded filters, exact
  V2 bodies, and representative current response schemas without credentials.

### Migration

- Set `CreateOrderParams::book_side`, `count_fp`, `price_dollars`,
  `time_in_force`, and `self_trade_prevention_type` for V2 order creation.
- Use `series_ticker`, `start_ts`, and `end_ts` for candlesticks.
- Read exact `*_dollars` and `*_fp` fields instead of assuming whole cents or
  contracts.
- Margin and Perpetuals remain out of scope because Kalshi publishes them as a
  separate API contract.

## [0.4.9] - 2026-09-02

### Added

- **REST**: `PublicTrade::is_block_trade` — parsed from `GET /markets/trades`
  (Kalshi changelog 2026-05-29: public trade responses now flag block
  trades and support filtering by block status). Block trades are large
  negotiated prints routed off the central order book; exposing the flag
  lets trade-flow / microstructure consumers exclude them. The field is
  absent on older payloads and defaults to `false` (forward/backward
  compatible — no behavioural change for existing consumers).

### Changed

- **Internal**: extracted the inline `GET /markets/trades` body parser out
  of `KalshiClient::get_trades` into a testable
  `api_detail::parse_trades_response`, matching the existing
  `parse_deposits_response` / `parse_withdrawals_response` convention. Adds
  unit coverage for trade parsing (incl. the new `is_block_trade` flag).

### Fixed

- **WebSocket**: scalar integer fields now clamp below `INT32_MIN` or above
  `INT32_MAX`, and oversized non-negative order-book price and quantity entries
  clamp at `INT32_MAX`. Both scanners previously accumulated directly into
  `int32_t`, so malformed or hostile values could trigger signed-overflow
  undefined behaviour; all in-range values continue to parse unchanged.

## [0.4.8] - 2026-05-19

### Fixed

- **Market**: `Market::status` now preserves unknown / future Kalshi
  status strings in the parsed model instead of silently mapping them
  to a default enum. Consumers that introspect `status_raw` can keep
  trading against new states the SDK hasn't yet enumerated; the
  bracket vs tail routing on the trader side is unaffected.

## [0.4.7] - 2026-05-19

### Added

- **REST**: Added `get_account_api_limits()` and `get_endpoint_costs()`
  for Kalshi's authenticated account API metadata endpoints. These expose
  account usage tier, read/write token-bucket budgets, default endpoint
  token cost, and non-default endpoint cost overrides.
- **Market**: Parsed the new `current` lifecycle fields on `Market`
  (`current_open_ts`, `current_close_ts`, `current_settle_ts`,
  `current_expire_ts`) so consumers can read the in-flight contract's
  effective lifecycle timestamps without re-deriving them.

## [0.4.6] - 2026-05-19

### Fixed

- **WebSocket**: `unsubscribe`, `add_markets`, and `remove_markets` now
  translate the SDK's client command id to Kalshi's server-assigned
  subscription id after a `subscribed` acknowledgement. This prevents
  hourly resubscribe flows from sending stale client ids and receiving
  `Unknown subscription ID` errors from the live WebSocket API.

## [0.4.5] - 2026-05-19

### Added

- **REST**: Added `get_market_orderbooks(tickers)` for Kalshi's documented
  `GET /markets/orderbooks` endpoint. The SDK sends repeated `tickers`
  query params, matching the live API shape, and enforces the documented
  1-100 ticker request size.

### Fixed

- **REST**: Orderbook parsing now accepts the current `orderbook_fp`
  fixed-point-dollar response shape (`yes_dollars` / `no_dollars`) while
  preserving the legacy integer-cent `yes` / `no` arrays. This also fixes
  a single-orderbook parser bug that skipped the first nested `[price, qty]`
  pair in legacy payloads.

## [0.4.4] - 2026-05-18

### Added

- **REST**: Added typed event-market order-cancel V2 support:
  `CancelOrderV2Params`, `OrderCancelResult`, `cancel_order_v2(params)`,
  and `batch_cancel_orders_v2(request)`. These call Kalshi's
  `/portfolio/events/orders/{order_id}` and
  `/portfolio/events/orders/batched` endpoints and preserve V2 response
  fields including `reduced_by`, `ts_ms`, `client_order_id`, and
  per-order error payloads.

## [0.4.3] - 2026-05-18

### Fixed

- **REST**: `batch_cancel_orders` now sends the JSON body required by
  Kalshi's `DELETE /portfolio/orders/batched` endpoint instead of
  dropping the serialized body. Existing `BatchCancelRequest::order_ids`
  callers are preserved and emitted as the current `orders` selector
  shape; callers that need subaccount-scoped cancellation can populate
  `BatchCancelRequest::orders` directly.

## [0.4.2] - 2026-05-18

### Added

- **API**: `CreateOrderParams` now exposes the current optional
  create-order request fields documented by Kalshi:
  `count_fp`, fixed-point dollar prices, `time_in_force`, `post_only`,
  `reduce_only`, `self_trade_prevention_type`, `order_group_id`,
  `cancel_order_on_pause`, `subaccount`, and `exchange_index`. Existing
  integer-count / cent-price callers are unchanged.

### Changed

- Default REST and WebSocket hosts now use Kalshi's dedicated external
  Trade API endpoints:
  `https://external-api.kalshi.com/trade-api/v2` and
  `wss://external-api-ws.kalshi.com/trade-api/ws/v2`. The older
  `api.elections.kalshi.com` hosts remain supported by Kalshi and can
  still be supplied explicitly in `ClientConfig` / `WsConfig`.

- `get_balance()` now parses `balance` / `available_balance` via
  `extract_cents_or_dollars` instead of `extract_int`. Kalshi's
  2026-05-21 changelog adds `balance_dollars` (fixed-point dollar
  string) to `GET /portfolio/balance` alongside the integer-cent
  field; this picks up the `_dollars` shape when present and falls
  back to raw cents otherwise — same v2 wire-format handling already
  used across the other REST response parsers (CHANGELOG v0.0.8). No
  public API change; `Balance` struct layout is unchanged (still
  int64 cents).

## [0.4.1] - 2026-05-15

### Added

- `.editorconfig` (fleet-standard: tabs, 4-width, LF, UTF-8, 100-col
  max for C++; spaces, 2-width for YAML/JSON). Sibling to
  `.clang-format`. Covers editors that don't read `.clang-format`
  (Vim, VS Code without the extension). Matches the file already
  shipped in `infra-cpp` (#41).

### Fixed

- **WS error frame parser**: `WsError.message` was returning the
  literal string `"code"` for error frames that lacked an explicit
  `message` field (e.g. code 7 = "Unknown subscription ID"). The
  previous fallback `extract_string("msg")` returned the first quoted
  token inside the `msg` object — the `"code"` key name — because the
  hand-rolled scanner doesn't distinguish object-value vs nested-key
  occurrences. Now falls back to the documented `ws_error_code_name(err.code)`
  when no `message` field is present, so consumers see
  `WS error: code=7 message="Unknown subscription ID"` instead of
  `message="code"`. Caught in 2026-05-15 production logs against
  kalshi-websocket (#45).

## [0.4.0] - 2026-05-14

### Added

- **API**: `kalshi::Deposit` + `kalshi::Withdrawal` structs (same wire shape,
  distinct types for call-site clarity), `kalshi::GetPortfolioMovementParams`
  (limit + cursor), and two cursor-paginated client methods:
  `KalshiClient::get_deposits(...)` and `KalshiClient::get_withdrawals(...)`.
  Kalshi added the `GET /portfolio/deposits` and `GET /portfolio/withdrawals`
  endpoints on 2026-05-05. Schema per
  <https://docs.kalshi.com/api-reference/portfolio>: id, status (pending |
  applied | failed | returned), type (ach | wire | crypto | debit | apm),
  amount_cents, fee_cents, created_ts, finalized_ts (nullable). Parsers
  live in `src/api/response_parsers.hpp` as
  `parse_deposits_response` / `parse_withdrawals_response`; a shared
  `extract_nullable_int` helper handles the nullable `finalized_ts`
  field. Four new tests in `tests/test_response_parsers.cpp` cover the
  finalized + pending shapes for both endpoints.

## [0.3.0] - 2026-05-14

### Added

- **Models**: `kalshi::OutcomeSide` (Yes/No) and `kalshi::BookSide` (Bid/Ask)
  enums, plus `derive_outcome_side(side, action)` and
  `derive_book_side(side, action)` constexpr helpers. Kalshi added
  normalized `outcome_side` / `book_side` directional fields to Order /
  Fill / Trade response objects on 2026-05-06; the upstream spec calls
  these out as the eventual replacement for `(side, action)`. The
  derivation helpers let consumers normalize today without waiting for
  a response-field parse path. See `tests/test_models.cpp` for the truth
  table.
- **API**: `CreateQuoteParams::post_only` (`std::optional<bool>`). Kalshi
  added the `post_only` quote flag on 2026-05-05 — when true the quote
  never takes resting orders or pays taker fees; it auto-cancels at
  execution if it would have matched. Serialized after `expires_at` per
  the `glz::meta<ser::QuoteBody>` field order; omitted from the body
  when nullopt (preserves byte-equivalence with pre-flag calls).
- **API**: `OrderGroup::subaccount_number` field. Kalshi added this to
  the order-group response surface on 2026-05-07 (the subaccount that
  owns the group). Parsers in `create_order_group`, `get_order_group`,
  `get_order_groups`, and `reset_order_group` now populate it. Empty
  string when the server omits the field (back-compat).
- **API**: `GetQuotesParams::rfq_user_filter` (`std::optional<std::string>`).
  Kalshi added the parameter on 2026-05-07 — restricts listed quotes to
  those that responded to RFQs the authenticated user created. Appended
  to the query string by `build_quotes_query` when set; omitted when
  nullopt (preserves byte-equivalence with pre-filter calls).
- **WebSocket**: `MarketLifecycle::yes_sub_title` (`std::optional<std::string>`).
  Kalshi added this field to the v2 `metadata_updated` lifecycle sub-event
  on 2026-05-11 — emitted only when the yes-side subtitle changes. The
  hand-rolled dispatcher in `src/ws/websocket.cpp` extracts it when
  non-empty; nullopt for the open/close/determination/settlement
  sub-events.
- **WebSocket**: `kalshi::ws_error_code_name(code)` constexpr helper —
  maps the Kalshi WS error code (`WsError::code`) to its canonical name
  per the AsyncAPI spec, including code 25 (`Subscription buffer
  overflow`) added 2026-05-12. Falls back to `"Unknown error code"`
  for codes outside the documented 1-22 + 25 range so consumers can
  log unknown codes without branching themselves.
- **API**: `Order::mutation_ts_ms` (`std::optional<std::int64_t>`).
  Kalshi added a top-level `ts_ms` field to V2 order-mutating endpoint
  responses on 2026-05-05 — the matching-engine wall-clock timestamp
  (Unix epoch ms) at which the request was processed. `parse_order`
  extracts it from the response top-level (sibling to the wrapped
  `order` object) and surfaces it on the returned Order. Populated by
  `create_order`, `amend_order`, `decrease_order`, `batch_create_orders`,
  `batch_cancel_orders`; nullopt for `get_order` / `get_orders` reads
  and pre-2026-05-05 servers.
- **WebSocket**: `kalshi::LifecycleEventType` enum and
  `classify_lifecycle_event(const MarketLifecycle&)` constexpr helper.
  Kalshi's `market_lifecycle_v2` channel flat-encodes 9+ sub-events
  (created/activated/deactivated/determined/settled/metadata_updated/
  fractional_trading_updated/price_level_structure_updated/
  close_date_updated) onto one frame shape with no explicit `event_type`
  field. The helper inspects which fields are populated and returns the
  best-fit `LifecycleEventType` (Settled > Determined > Deactivated >
  MetadataUpdated > OpenOrCreated > Unknown). Consumers needing the
  finer 9-way distinction can branch on the underlying fields directly.

## [0.2.1] - 2026-05-13

### Fixed

- **WebSocket**: subscribe + dispatch paths now use the `market_lifecycle_v2`
  channel (Kalshi deprecated `market_lifecycle`). The dispatcher still
  accepts v1 frames for the transition window so older subscriptions don't
  break.
- **WebSocket**: handshake headers (`KALSHI-ACCESS-KEY`,
  `KALSHI-ACCESS-SIGNATURE`, `KALSHI-ACCESS-TIMESTAMP`) now include the
  trailing `:` required by `lws_add_http_header_by_name`. Previously the
  authenticated upgrade silently sent malformed header lines.
- **WebSocket**: omit the `Origin` header on Kalshi upgrades. Kalshi
  rejects upgrades that include one with HTTP 403; the documented Python
  client sends no Origin and succeeds.
- **REST**: query parameters are percent-encoded via the new
  `percent_encode_query_value` helper. Cursor + category values containing
  `,`/spaces/`=` now survive intact through `append_query_param`.
- **REST**: the `GET /markets/.../candlesticks` response parser now
  handles Kalshi's current `price.*_dollars` / `volume_fp` string-decimal
  schema alongside the legacy raw-cent ints. Adds a small
  `extract_fixed_point_int` helper.

### Tests

- Direct candlestick response parser coverage for Kalshi's current
  `price.*_dollars` / `volume_fp` schema, the legacy raw-cent schema, and
  the alternate `candlesticks` array key. Pins the parser behavior that
  downstream market-data ingestion depends on for nonzero OHLC backtest rows.
- Query-builder coverage for the `GET /series` percent-encoding through a
  new pure free function (`kalshi::api_detail::build_series_query_string`).
  The test routes through the free function instead of poking the private
  member method via `#define private public`; MSVC encodes access modifiers
  in mangled symbol names, so the hack broke `build-windows` on PR #20
  until this refactor.

### Build

- `Makefile`: new `pre-commit` and `install-hooks` targets. `make
  pre-commit` runs `format` then `lint` in one shot. `make install-hooks`
  drops a `.git/hooks/pre-commit` shim that fires `make pre-commit` on
  every `git commit` (idempotent). Mirrors the pattern adopted across the
  C++ SDK family.

## [0.2.0] - 2026-05-12

### Build

- Migrate outgoing-JSON serialization from `nlohmann/json` to
  [Glaze](https://github.com/stephenberry/glaze) v7.6.0. Affects the
  WS subscribe / unsubscribe / update_subscription frame builders and
  the dozen `KalshiClient::serialize_*` REST request body methods.
  Public API and ABI unchanged; downstream consumers (kalshi-trader)
  link without modification. Glaze is FetchContent-only and never
  appears in the install / export sets — it stays a TU-private
  implementation detail.

  Recorded benchmark (x86_64-v3, GCC 13.3, -O3 -DNDEBUG, 50-order
  batch-create payload, 1000 iters):

      nlohmann::ordered_json v3.11.3 : ~162 us/op  (pre-migration)
      glaze v7.6.0                   :   ~3 us/op  (post-migration)
      speedup                        :  ~55-60x

  See `tests/parse_benchmark.cpp` for the regression guard
  (cap = 500 us/op, ctest --timeout = 30s).

- WS *receive* hot path (`handle_message` + the `kalshi/detail/ws_json.hpp`
  scanners) is **deliberately untouched** — it was stripped of
  nlohmann in v0.0.7 / v0.0.8 for perf and v2-schema correctness. See
  `feedback_find_first_json_scanner` memory note for rationale. The
  REST response parsers (still hand-rolled `extract_*` in
  `src/api/client.cpp`) are likewise unchanged.

### Tests

- `tests/test_json_serialize.cpp` (25 cases) — byte-equivalence
  regression gate for every migrated `glz::meta`-driven serializer
  against the pre-migration `nlohmann::ordered_json::dump()` output.
  Kalshi's API rejects unordered payloads on the order-management
  routes and the WS server rejects unordered subscribe frames; any
  key-reorder or whitespace change in the emitted bytes is a
  production breakage.
- `tests/parse_benchmark.cpp` — serialize-throughput regression
  guard wired via `add_test` + `set_tests_properties(... TIMEOUT 30)`.

## [0.1.1] - 2026-05-10

### Fixed

- FetchContent consumers fail to find `kalshi/version.hpp` (introduced in
  v0.1.0). The configure-time generated header lives at
  `${PROJECT_BINARY_DIR}/include/kalshi/version.hpp` but the
  `target_include_directories(kalshi_core PUBLIC ...)` was pointing at
  `${CMAKE_BINARY_DIR}/include` — under FetchContent that resolves to the
  consumer's top-level build dir (where the header is NOT), not the
  kalshi-cpp subproject dir (where it IS). Using `PROJECT_BINARY_DIR`
  pins to the kalshi-cpp project's own build dir under either standalone
  or FetchContent layouts.

## [0.1.0] - 2026-05-10

### Added

- **`pm::api::Subaccount`** — Kalshi subaccount endpoint suite (create,
  list, get, update, disable). Returns `std::expected<Subaccount, Error>`
  on all operations; mirrors the `Account` surface for primary-account
  callers. Unblocks the multi-account separation Kalshi recommends for
  capital partitioning across strategies. (PR #12)

### Fixed

- `WebSocketClient` move-from null-guard — null-check all pimpl
  accessors (`is_connected()`, `last_error()`, etc.) so a moved-from
  instance is safe to destroy without UB. Caught by the same crash
  mode (`terminate called without an active exception`) v0.0.9 fixed
  in the reconnect path; this closes the move-destruction sibling
  case. (PR #13)
- Test signer key — `Signer.SignProducesHeaders` previously embedded
  an invalid `TEST_RSA_KEY` placeholder string; the test silently
  skipped its assertions. Replaced with a real PKCS#8-encoded private
  key so the test actually runs and pins the signer's header output
  shape. (PR #14)

### CI

- `build-windows` job added via vcpkg — parity with the rest of the
  SDK family (alpaca-markets-cpp, ncei-cpp, nws-cpp, open-meteo-cpp,
  polymarket-cpp all now have Linux + macOS + Windows). Zero source
  changes needed; the codebase was already POSIX-isms-free. (PR #11)
- `actions/checkout@v6` for Node 24 runtime parity with sibling SDKs.
- `cpp_auto_audit.py` walks `--cached` + `--others` so new test
  files in a feature branch trigger the audit during local lint
  (previously only `--cached` was checked).

### Docs

- `SECURITY.md` — canonical contact path for reporting vulnerabilities
  in the auth / signer / WebSocket paths. (PR #15)

## [0.0.9] — 2026-05-04

### Fixed

- `WebSocketClient::connect()` reaps the previous service thread + libwebsockets
  context before starting a new connection. After a
  `LWS_CALLBACK_CLIENT_CONNECTION_ERROR` the thread stays joinable
  (the callback only sets `connected = false`), and the caller's typical
  reconnect-on-error loop then move-assigned a new `std::thread` onto the
  still-joinable handle, hitting `std::terminate` with
  `terminate called without an active exception` and exiting 139 (SIGSEGV).
  Production observed ~5 crashes/day on `kalshi-websocket`; supervisor
  auto-restart masked it but each crash dropped ~10s of WS data.

### Build

- Drive `kalshi::VERSION` from CMake `PROJECT_VERSION` via `configure_file()`
  so the C++ constexpr can no longer drift from the FetchContent tag.
  Previously `kalshi.hpp` hardcoded `"0.1.0"` while `CMakeLists.txt` said
  `0.0.8`. The new `include/kalshi/version.hpp` is generated; do not edit
  by hand.

### CI

- Add `.markdownlint-cli2.yaml` mirroring the open-meteo-cpp config —
  disables `MD013` (line-length) and other style-noise rules but keeps
  `MD022`/`MD031`/`MD032` formatting hygiene enforced.
- Drop the macOS lint step. brew tracks the latest LLVM, so brew's
  clang-format output drifts from Ubuntu apt's pinned version. macOS
  still runs Build + Test for portability; lint runs once on Linux as
  format-of-record.

### Tests

- New `tests/test_version.cpp` pinning `kalshi::VERSION` to semver and
  round-tripping through `VERSION_MAJOR`/`MINOR`/`PATCH`.

## [0.0.8] — 2026-04-20

### Fixed

- REST parser accepts Kalshi v2 wire format: `_dollars` and quoted-int
  schema fields. ([`48eaff1`](https://github.com/Reddimus/kalshi-cpp/commit/48eaff1))

## [0.0.7] — 2026-04-19

### Fixed

- WebSocket parser handles the v2 schema: `yes_price_dollars` /
  `no_price_dollars` (string decimal dollars), `count_fp` / `delta_fp`
  (string floats), and ISO-8601 `orderbook_delta.ts` instead of unix
  ints. ([`2a3a8e0`](https://github.com/Reddimus/kalshi-cpp/commit/2a3a8e0))

## [0.0.6]

### Fixed

- WebSocket trade and orderbook frames parse quoted numeric fields
  correctly. ([`09c5dc1`](https://github.com/Reddimus/kalshi-cpp/commit/09c5dc1))

### Refactor

- API client builds JSON bodies via `nlohmann::json` instead of
  hand-rolled string concatenation. ([`e9c6f03`](https://github.com/Reddimus/kalshi-cpp/commit/e9c6f03))

## [0.0.5]

### Added

- Migrate test suite to GoogleTest; add sanitizer and coverage CMake
  options (`KALSHI_ENABLE_SANITIZERS`, `KALSHI_ENABLE_COVERAGE`).
  ([`452b3d4`](https://github.com/Reddimus/kalshi-cpp/commit/452b3d4))

### Performance

- Default `-march=x86-64-v3` (2017+ baseline: AVX2, BMI2, FMA) when
  `KALSHI_NATIVE_ARCH=OFF` so FetchContent-consumed builds produce consistent
  codegen. ([`7956824`](https://github.com/Reddimus/kalshi-cpp/commit/7956824))

## [0.0.4] — 2026-04-15

### Fixed

- Parse ISO-8601 datetime strings for market timestamps.
  ([`2bd34d6`](https://github.com/Reddimus/kalshi-cpp/commit/2bd34d6))

## [0.0.3] — 2026-01-20

### Added

- A daily temperature example covering high and low markets, and a live
  market view built on the WebSocket client.
  ([`92945ab`](https://github.com/Reddimus/kalshi-cpp/commit/92945ab), [`371e7ed`](https://github.com/Reddimus/kalshi-cpp/commit/371e7ed), [`a3bd387`](https://github.com/Reddimus/kalshi-cpp/commit/a3bd387))

### Changed

- Candlestick requests take the event ticker as well as the market ticker,
  and `period` became `period_interval` in minutes.
  ([`dc45c81`](https://github.com/Reddimus/kalshi-cpp/commit/dc45c81))
- `WsConfig::max_reconnect_attempts` and the rate limiter's token counts are
  `std::uint16_t`, and refilling tokens no longer overflows.
  ([`9419480`](https://github.com/Reddimus/kalshi-cpp/commit/9419480))

## [0.0.2] — initial public release

[Unreleased]: https://github.com/Reddimus/kalshi-cpp/compare/v0.14.2...HEAD
[0.14.2]: https://github.com/Reddimus/kalshi-cpp/compare/v0.14.1...v0.14.2
[0.14.1]: https://github.com/Reddimus/kalshi-cpp/compare/v0.14.0...v0.14.1
[0.14.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.13.0...v0.14.0
[0.13.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.12.1...v0.13.0
[0.12.1]: https://github.com/Reddimus/kalshi-cpp/compare/v0.12.0...v0.12.1
[0.12.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.11.0...v0.12.0
[0.11.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.10.0...v0.11.0
[0.10.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.12...v0.10.0
[0.9.12]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.11...v0.9.12
[0.9.11]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.10...v0.9.11
[0.9.10]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.9...v0.9.10
[0.9.9]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.8...v0.9.9
[0.9.8]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.7...v0.9.8
[0.9.7]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.6...v0.9.7
[0.9.6]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.5...v0.9.6
[0.9.5]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.4...v0.9.5
[0.9.4]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.3...v0.9.4
[0.9.3]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.2...v0.9.3
[0.9.2]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.1...v0.9.2
[0.9.1]: https://github.com/Reddimus/kalshi-cpp/compare/v0.9.0...v0.9.1
[0.9.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.8.0...v0.9.0
[0.8.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.7.1...v0.8.0
[0.7.1]: https://github.com/Reddimus/kalshi-cpp/compare/v0.7.0...v0.7.1
[0.7.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.6.2...v0.7.0
[0.6.2]: https://github.com/Reddimus/kalshi-cpp/compare/v0.6.1...v0.6.2
[0.6.1]: https://github.com/Reddimus/kalshi-cpp/compare/v0.6.0...v0.6.1
[0.6.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.5.2...v0.6.0
[0.5.2]: https://github.com/Reddimus/kalshi-cpp/compare/v0.5.1...v0.5.2
[0.5.1]: https://github.com/Reddimus/kalshi-cpp/compare/v0.5.0...v0.5.1
[0.5.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.4.9...v0.5.0
[0.4.9]: https://github.com/Reddimus/kalshi-cpp/compare/v0.4.8...v0.4.9
[0.4.8]: https://github.com/Reddimus/kalshi-cpp/compare/v0.4.7...v0.4.8
[0.4.7]: https://github.com/Reddimus/kalshi-cpp/compare/v0.4.6...v0.4.7
[0.4.6]: https://github.com/Reddimus/kalshi-cpp/compare/v0.4.5...v0.4.6
[0.4.5]: https://github.com/Reddimus/kalshi-cpp/compare/v0.4.4...v0.4.5
[0.4.4]: https://github.com/Reddimus/kalshi-cpp/compare/v0.4.3...v0.4.4
[0.4.3]: https://github.com/Reddimus/kalshi-cpp/compare/v0.4.2...v0.4.3
[0.4.2]: https://github.com/Reddimus/kalshi-cpp/compare/v0.4.1...v0.4.2
[0.4.1]: https://github.com/Reddimus/kalshi-cpp/compare/v0.4.0...v0.4.1
[0.4.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.3.0...v0.4.0
[0.3.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.2.1...v0.3.0
[0.2.1]: https://github.com/Reddimus/kalshi-cpp/compare/v0.2.0...v0.2.1
[0.2.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.1.1...v0.2.0
[0.1.1]: https://github.com/Reddimus/kalshi-cpp/compare/v0.1.0...v0.1.1
[0.1.0]: https://github.com/Reddimus/kalshi-cpp/compare/v0.0.9...v0.1.0
[0.0.9]: https://github.com/Reddimus/kalshi-cpp/compare/v0.0.8...v0.0.9
[0.0.8]: https://github.com/Reddimus/kalshi-cpp/compare/v0.0.7...v0.0.8
[0.0.7]: https://github.com/Reddimus/kalshi-cpp/compare/v0.0.6...v0.0.7
[0.0.6]: https://github.com/Reddimus/kalshi-cpp/compare/v0.0.5...v0.0.6
[0.0.5]: https://github.com/Reddimus/kalshi-cpp/compare/v0.0.4...v0.0.5
[0.0.4]: https://github.com/Reddimus/kalshi-cpp/compare/v0.0.3...v0.0.4
[0.0.3]: https://github.com/Reddimus/kalshi-cpp/compare/v0.0.2...v0.0.3
[0.0.2]: https://github.com/Reddimus/kalshi-cpp/releases/tag/v0.0.2
