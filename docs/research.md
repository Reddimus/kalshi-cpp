# Upstream contract

kalshi-cpp follows Kalshi's published Predictions contracts. The copies in
`spec/` are byte-identical to what Kalshi served on 2026-12-09.

| File | Version | SHA-256 |
| --- | --- | --- |
| `spec/openapi.yaml` from <https://docs.kalshi.com/openapi.yaml> | 3.40.0 | `7011299edd5dc6007d23c99374b25d42936d3fa5506111caaf88997759f3c38b` |
| `spec/asyncapi.yaml` from <https://docs.kalshi.com/asyncapi.yaml> | 2.0.0 | `0e23f347fb50a477a6a4efe8eeac8640caa8a02a89bc2a15f677b8c59647ba39` |

Kalshi's Margin API (<https://docs.kalshi.com/perps_openapi.yaml>) has its own
host, authentication, and risk model, so this client leaves it out.

The AsyncAPI document also describes `kalshi.predictions.sbe.v1`, an optional
WebSocket subprotocol that sends updates as binary SBE messages.
`WebSocketClient` doesn't request it, so Kalshi sends it JSON.

## Contract limits

The upstream files contain inconsistent descriptions and incomplete constraints.
Keep the captured copies unchanged; do not treat their examples as server guarantees.
Client validation covers order-group limits, exit-trigger legs, and subscription identifiers.
Handle partial batch fills according to the operation documentation.

The served spec includes operations that Kalshi hides from its published docs
until they launch: ten RFQ-batch, four event-contract exit-trigger, and three
flight-disruption operations. Whether they work depends on the exchange and the
account. Covering an operation's contract does not mean it has been exercised
live.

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
