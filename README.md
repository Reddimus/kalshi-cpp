# kalshi-cpp

[![CI](https://github.com/Reddimus/kalshi-cpp/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/Reddimus/kalshi-cpp/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/Reddimus/kalshi-cpp)](https://github.com/Reddimus/kalshi-cpp/releases)
[![Sponsor](https://img.shields.io/badge/Sponsor-GitHub%20Sponsors-ea4aaa?logo=githubsponsors&logoColor=white)](https://github.com/sponsors/Reddimus)

A C++23 client for Kalshi's Predictions API covering every
[REST operation](docs/operations.md) and [WebSocket channel](docs/channels.md).
It lets applications read live prediction markets, stream real-time order books,
and place or cancel orders with built-in request signing, rate limiting, and
retry handling. Types and method names come directly from Kalshi's OpenAPI and
AsyncAPI contracts in [`spec/`](https://github.com/Reddimus/kalshi-cpp/tree/main/spec)
and match [Kalshi's API docs](https://docs.kalshi.com) (Kalshi's Margin and
Perpetuals API is out of scope).

**Quick links:** [API reference](https://reddimus.github.io/kalshi-cpp/) ·
[Try it without writing code](https://github.com/Reddimus/kalshi-cpp#try-it-without-writing-code) ·
[Live order book demo](https://github.com/Reddimus/kalshi-cpp#stream-updates) ·
[Architecture](ARCHITECTURE.md) ·
[Examples](https://github.com/Reddimus/kalshi-cpp/tree/main/examples)

## Overview

```mermaid
flowchart LR
    app["Application"] --> rest["KalshiClient (149 REST ops)"]
    app --> ws["WebSocketClient (15 channels)"]
    rest --> retry["RetryingTransport (optional)"]
    retry --> rate["RateLimitedTransport (optional)"]
    rate --> http["HttpClient + Signer"]
    http --> api["Kalshi REST API"]
    ws --> reg["SubscriptionRegistry + Signer"]
    reg --> wss["Kalshi WebSocket API"]
```

See [ARCHITECTURE.md](https://github.com/Reddimus/kalshi-cpp/blob/main/ARCHITECTURE.md)
for layer boundaries, request sequences, WebSocket connection states, and code generation.

## Install

[Build and test from source on Windows 11 or Ubuntu under WSL 2](https://github.com/Reddimus/kalshi-cpp/blob/main/CONTRIBUTING.md#windows-11-and-ubuntu-on-wsl).

Requires a C++23 compiler, CMake 3.31+, OpenSSL 3+, libcurl 7.65+, and
libwebsockets. When libwebsockets uses OpenSSL, `kalshi-cpp` must link against
that same OpenSSL build; CMake warns when it can tell they differ. CI tests Ubuntu 24.04
(GCC 13), macOS Apple silicon (Apple Clang, deployment target 13.3+), and
Windows (MSVC 19.44+ with [`vcpkg.json`](https://github.com/Reddimus/kalshi-cpp/blob/main/vcpkg.json)).

```bash
# macOS: build against the OpenSSL that Homebrew's libwebsockets links
brew install cmake libwebsockets pkg-config
export CMAKE_PREFIX_PATH="$(brew --prefix "$(brew deps libwebsockets | grep -E '^openssl@[0-9]+$' | head -n 1)")"

# Ubuntu 24.04 (apt CMake is older than 3.31)
sudo apt install build-essential pkg-config pipx libssl-dev libcurl4-openssl-dev libwebsockets-dev
pipx install cmake && pipx ensurepath   # then open a new shell
```

### Try it without writing code

After installing the dependencies for your platform, run this on macOS or Ubuntu:

```bash
git clone https://github.com/Reddimus/kalshi-cpp.git && cd kalshi-cpp
make run-market_data
```

No account or key is needed. The example prints the exchange status, then bids and asks for
New York City temperature markets. `No open markets` is a valid result. It never places orders.

<details>
<summary>Troubleshooting common setup issues</summary>

- **macOS OpenSSL mismatch warning or TLS failure:** export `CMAKE_PREFIX_PATH` to the OpenSSL
  formula linked by Homebrew's `libwebsockets` (command above) and reconfigure.
- **Ubuntu `CMake 3.31` error:** install a current CMake via `pipx`, or build against an
  installed Glaze 8.3+ with `-DKALSHI_USE_SYSTEM_GLAZE=ON` (requires CMake 3.21+).
- **HTTP 401 on authenticated examples:** Kalshi's production and demo exchanges use separate
  keys; set `KALSHI_ENV=demo` in `.env` when using a demo key.

</details>

### Add to a CMake project

Use `FetchContent` to pin a specific version:

```cmake
include(FetchContent)
FetchContent_Declare(kalshi
  GIT_REPOSITORY https://github.com/Reddimus/kalshi-cpp.git
  GIT_TAG v0.14.2)
FetchContent_MakeAvailable(kalshi)
target_link_libraries(myapp PRIVATE kalshi::kalshi)
```

Or add `kalshi-cpp` to `vcpkg.json` with [vcpkg](https://vcpkg.io) to install
OpenSSL, libcurl, and libwebsockets automatically; both vcpkg and
`cmake --install` expose `find_package(kalshi CONFIG REQUIRED)` and
`kalshi::kalshi`. Until 1.0, minor releases may break the API; see
[CHANGELOG.md](CHANGELOG.md) for migration notes.

## Read market data

Public endpoints need no API key.

```cpp
#include <kalshi/kalshi.hpp>
#include <iostream>

int main() {
    kalshi::KalshiClient client{kalshi::HttpClient{}};

    kalshi::GetMarketsParams params;
    params.series_ticker = "KXHIGHNY";   // New York City's daily high temperature
    params.status = kalshi::GetMarketsStatus::Open;

    kalshi::Result<kalshi::GetMarketsResponse> page = client.get_markets(params);
    if (!page) {
        std::cerr << page.error().message << '\n';
        return 1;
    }
    for (const kalshi::Market& market : page->markets) {
        std::cout << market.ticker << ' ' << market.yes_bid_dollars << '\n';
    }
}
```

Use `kalshi::collect_pages` to paginate across cursors automatically.

## Errors

Failing calls return `kalshi::Result<T>` (`std::expected<T, kalshi::Error>`)
instead of throwing exceptions. Check `Error::code` (for example `RateLimited`
or `NetworkError`), `Error::http_status`, and `Error::api_code` for exchange
rejections. `Error::retry_after` holds the wait Kalshi asked for, when it sent
one.

## Authenticate

Create an API key at <https://kalshi.com/account/profile>, save the private key,
and note the key ID. `Signer` loads unencrypted RSA and Ed25519 PEM keys:

```cpp
kalshi::Result<kalshi::Signer> signer = kalshi::Signer::from_pem_file("your-key-id", "kalshi.key");
if (!signer) {
    std::cerr << signer.error().message << '\n';
    return 1;
}
kalshi::KalshiClient client{kalshi::HttpClient{*signer}};   // Signer is cheap to copy
kalshi::Result<kalshi::GetBalanceResponse> balance = client.get_balance();
```

Kalshi's demo exchange uses play money and separate keys. Pass
`kalshi::ClientConfig::for_environment(kalshi::Environment::Demo)` to
`HttpClient`, or `kalshi::WsConfig::for_environment(kalshi::Environment::Demo)`
to `WebSocketClient`.

## Place an order

This places a live order unless configured for `Environment::Demo`.

```cpp
kalshi::CreateOrderV2Request order;
order.ticker = "KXHIGHNY-26SEP25-T70";
order.side = kalshi::BookSide::Bid;   // Bid buys Yes, Ask sells Yes
order.count = "10.00";                // contracts
order.price = "0.5600";               // dollars
order.time_in_force = kalshi::TimeInForce::GoodTillCanceled;
order.self_trade_prevention_type = kalshi::SelfTradePreventionType::TakerAtCross;

kalshi::Result<kalshi::CreateOrderV2Response> placed = client.create_order(order);
```

Counts and prices are fixed-point decimal strings. A malformed value such as
`"56c"`, or a missing required field, fails locally with `InvalidRequest`.

## Stream updates

```cpp
kalshi::WebSocketClient ws(*signer);
ws.on_message([](const kalshi::WsMessage& message) {
    using Delta = kalshi::ws::Update<kalshi::ws::OrderbookDelta>;
    if (const Delta* delta = std::get_if<Delta>(&message)) {
        std::cout << delta->msg.market_ticker << ' ' << delta->msg.delta_fp << '\n';
    }
});
kalshi::Result<kalshi::ws::Subscription> book = ws.subscribe(
    kalshi::ws::Channel::OrderbookDelta, {.market_tickers = {"KXHIGHNY-26SEP25-T70"}});
kalshi::Result<void> connected = ws.connect();
```

[`examples/stream_orderbook.cpp`](https://github.com/Reddimus/kalshi-cpp/blob/main/examples/stream_orderbook.cpp) keeps a book per
market and prints the best bids as they change (price in dollars × contracts):

```text
KXETH15M-26DEC100545-45  yes bid 0.7400 x 941.50  |  no bid 0.2500 x 498.68
```

<details>
<summary>Watch two markets update in the terminal (13-second GIF)</summary>

![example_stream_orderbook printing live best bids for two markets](docs/images/stream_orderbook.gif)

</details>

A subscription's messages arrive like this:

```mermaid
sequenceDiagram
    participant App as Application
    participant WS as WebSocketClient
    participant K as Kalshi
    App->>WS: subscribe(), then connect()
    WS->>K: signed handshake, then subscribe
    K-->>WS: subscribed, then orderbook_snapshot
    WS-->>App: on_message(Subscribed), on_message(snapshot)
    loop while connected
        K-->>WS: orderbook_delta, seq + 1
        WS-->>App: on_message(delta)
    end
    Note over WS,K: a seq is skipped
    WS-->>App: on_error(gap)
    WS->>K: get_snapshot for the subscribed markets
    Note over WS,K: the connection drops
    WS->>K: reconnect, then subscribe again with the same markets
```

- `connect()` waits for the handshake and fails inside the same client's
  callback. A callback can connect an idle backup client.
  Callbacks run on the network thread. A failed connection or an explicit
  disconnect can report `Disconnected` on the caller's thread. Disconnecting
  another client from a network callback lets its thread finish the current
  callback before reporting `Disconnected`. Destruction from a network
  callback also returns without waiting for the other thread. Destruction
  cancels pending notifications. To wait for them, call `disconnect()` from
  a regular thread before destroying the client.
- On dropped connections, `WebSocketClient` reconnects, resubscribes, and keeps
  existing `ws::Subscription` handles valid.
- Sequence gaps on sequenced channels invoke `on_error` and request fresh
  snapshots on `orderbook_delta`. A data message whose `seq` is not past the
  last one is dropped, and an older one is also reported. See
  [docs/channels.md](docs/channels.md) for each channel's message types.
- libwebsockets 4.3, which Ubuntu 24.04's `libwebsockets-dev` provides, leaks
  one file descriptor per `connect()` call once that session ends, whether by
  `disconnect()`, a failed connect, or destroying the client. Automatic
  reconnects within a session leak nothing, and the 4.5 that vcpkg and Conan
  install does not leak.

## Retries and rate limits

Stack `RateLimitedTransport` and `RetryingTransport` around `HttpClient`:

```cpp
std::shared_ptr<kalshi::HttpClient> http = std::make_shared<kalshi::HttpClient>(*signer);
std::shared_ptr<kalshi::RateLimitedTransport> paced =
    std::make_shared<kalshi::RateLimitedTransport>(http, kalshi::RateLimitConfig{});
kalshi::KalshiClient client{std::make_shared<kalshi::RetryingTransport>(paced)};
```

- **Safe write retries:** By default, `RetryingTransport` retries `POST`, `PUT`,
  and `DELETE` only on HTTP `429` so writes are not duplicated when the outcome
  is unknown.
- **Tier pacing:** `RateLimitConfig{}` matches Kalshi's Basic tier (1 call/s for
  balance requests on Basic and Advanced, 5/s on higher known tiers; write pacing
  is conservative across exchange shards).
- **Account calibration:** Pass `get_account_api_limits()` and
  `get_account_endpoint_costs()` to `kalshi::rate_limit_config()`, and share
  one paced transport per account.
- **Body size limits:** `ClientConfig::max_response_bytes` and
  `WsConfig::max_message_bytes` default to 64 MiB (`0` disables). Larger HTTP
  bodies return `ParseError` after the server has processed the request, so check
  whether writes took effect before retrying.

## Examples

[`examples/`](https://github.com/Reddimus/kalshi-cpp/tree/main/examples) includes
four runnable programs (public market data, portfolio, demo order placement, and
live order book streaming). For the three that need keys, follow
the [examples README](https://github.com/Reddimus/kalshi-cpp/blob/main/examples/README.md)
to configure `.env` for `make run-<name>`.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for building, testing, and spec
updates, [RELEASING.md](RELEASING.md) for the release process and quality bar,
and [SECURITY.md](SECURITY.md) for reporting vulnerabilities.
