# Tests

GoogleTest suites run offline. Operation tests talk to an in-memory
`HttpTransport`, `test_http_client.cpp` and `test_ws_client.cpp` run the real
clients against local servers, and signer tests generate throwaway keys in
memory.

| File | Covers |
| --- | --- |
| `test_operation_routes.cpp` | HTTP method and full target for every REST operation, plus invalid-default rejections (generated) |
| `test_operations.cpp` | Request bodies and response parsing for common operations |
| `test_api_support.cpp` | Encoding, error mapping, null handling, validation |
| `test_http_client.cpp` | The libcurl transport on POSIX and Windows |
| `test_transports.cpp` | Retries, token buckets, rate limiting |
| `test_signer.cpp` | Ed25519 and RSA-PSS signing, key files |
| `test_signer_key_file_memory.cpp` | Key bytes wiped before their memory is freed, in the allocation binary |
| `test_helpers.cpp` | Cents, contracts, timestamps, order directions, pagination |
| `test_fixed_point.cpp` | Exact decimal parsing, scaling, and seeded arithmetic invariants |
| `test_fuzz_corpus.cpp` | Deterministic replay and mutation of `fuzz/seeds/` for null stripping, REST decode, and WebSocket frames |
| `test_features.cpp` | Defaults for configs and enums |
| `test_version.cpp` | `kalshi::VERSION` and its components |
| `test_examples.cpp` | Helpers the examples share, such as the local order book |
| `parse_benchmark.cpp` | A coarse throughput guard, run as its own test |
| `test_allocation_counter.cpp` | The `operator new` counter in `support/`, in the allocation binary |
| `test_ws_allocation_failure.cpp` | Sustained allocation failure during disconnect and client reuse, in the allocation binary |
| `test_ws_signing_failure.cpp` | Reconnects after signing failure, in a WebSocket-only binary with its own OpenSSL allocator |
| `test_allocation_budgets.cpp` | Hot paths whose allocations must not grow with item size, in the allocation binary |
| `test_ws_messages.cpp` | Every example frame in the AsyncAPI spec (generated) |
| `test_ws_frames.cpp` | Control frames, discriminated types, nulls, unknown values |
| `test_ws_subscriptions.cpp` | Command frames, held commands, resubscribing, gaps |
| `test_ws_client.cpp` | The WebSocket client against a local server |
| `test_ws_lifecycle.cpp` | URL validation, moved-from clients, concurrent calls |
| `test_ws_tls.cpp` | Which certificate authorities the WebSocket client trusts, against a local TLS server |
| `test_ws_tls_backend.cpp` | Preprocessor check that libwebsockets uses OpenSSL |

Allocation suites replace `operator new` and are excluded from sanitizer and
coverage builds.

Repeat tests with `ctest --repeat until-fail:N`, which starts a process per
test. Repeating in one process (`--gtest_repeat`) fails after a few hundred
WebSocket sessions, because libwebsockets 4.3 leaks file descriptors.

Response fixtures are synthetic and follow the Predictions OpenAPI document in
`spec/`; none come from a real account. Add new files to `tests/CMakeLists.txt`.
