# Upstream contract

kalshi-cpp follows Kalshi's published Predictions contracts. The copies in
`spec/` are byte-identical to what Kalshi served on 2026-12-02.

| File | Version | SHA-256 |
| --- | --- | --- |
| `spec/openapi.yaml` from <https://docs.kalshi.com/openapi.yaml> | 3.39.0 | `0355fa56566f2dca29747f27fb01b4df159c20e3751758eaeb41811f0b0b23bf` |
| `spec/asyncapi.yaml` from <https://docs.kalshi.com/asyncapi.yaml> | 2.0.0 | `f8ef24ea7e579726f894bdf4d7d5af42f71ec8decff06306040c9fa001368e87` |

Kalshi's Margin API (<https://docs.kalshi.com/perps_openapi.yaml>) has its own
host, authentication, and risk model, so this client leaves it out.

The AsyncAPI document also describes `kalshi.predictions.sbe.v1`, an optional
WebSocket subprotocol that sends updates as binary SBE messages.
`WebSocketClient` doesn't request it, so Kalshi sends it JSON.

## Authentication

Each request signs `timestamp_ms + METHOD + path` with the account's key. The
path starts at `/trade-api/v2` (REST) or `/trade-api/ws/v2` (WebSocket) and
excludes the query string. The signature goes in `KALSHI-ACCESS-SIGNATURE`,
next to `KALSHI-ACCESS-KEY` and `KALSHI-ACCESS-TIMESTAMP`. RSA keys sign with
RSA-PSS and SHA-256; Ed25519 keys sign the message directly. See Kalshi's
[API keys guide](https://docs.kalshi.com/getting_started/api_keys).

## Contract limits

The upstream files contain inconsistent descriptions and incomplete constraints.
Keep the captured copies unchanged; do not treat their examples as server guarantees.
Client validation covers order-group limits, exit-trigger legs, and subscription identifiers.
Handle partial batch fills according to the operation documentation.

`Timestamp` uses Unix time, which excludes leap seconds. `parse_timestamp` returns
`ParseError` for second 60 rather than moving it to a different instant.

## Updating the contract

```bash
curl -fsS https://docs.kalshi.com/openapi.yaml -o spec/openapi.yaml
curl -fsS https://docs.kalshi.com/asyncapi.yaml -o spec/asyncapi.yaml
shasum -a 256 spec/*.yaml
make codegen test
```

If `make codegen` stops on a spec feature it can't map, extend
`tools/codegen/` to support it before committing the new spec. Review the diff
of the generated files, update the table above, and note user-visible changes
in `CHANGELOG.md`. Kalshi's changelog at
<https://docs.kalshi.com/changelog> explains most changes.
