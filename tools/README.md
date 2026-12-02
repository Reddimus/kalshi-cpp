# Development tools

| Tool | Purpose |
| --- | --- |
| `codegen/generate.py` | Generates the REST client and WebSocket types, their tests, and docs from `spec/` |
| `cpp_auto_audit.py` | Enforces the explicit-local-type rule (`make lint` runs it; exceptions live in `cpp_auto_allowlist.txt`) |
| `project_version.sh` | Prints the version declared in `CMakeLists.txt` |
| `test_consumers.sh` | Builds installed and FetchContent consumers (`make consumers`) |
| `codegen/test_codegen.py` | Unit tests for the REST and WebSocket generators (`make lint` runs them) |
| `test_cpp_auto_audit.py` | Unit tests for `cpp_auto_audit.py` (`make lint` runs them) |
| `test_release_gate.py` | Unit tests for the release workflow's CI gate (`make lint` runs them) |
| `test_dependency_pins.py` | Verifies every FetchContent dependency pin has a URL and SHA-256 hash (`make lint` runs it) |
| `test_websockets_cmake.py` | Unit tests for `cmake/KalshiWebsockets.cmake` OpenSSL checks (`make lint` runs them) |

The generator needs PyYAML (`python3-yaml`, or pip in a virtual environment) and clang-format
18. `make codegen` runs it, and `make lint` fails when its output is stale.
`codegen/api.hpp.in` and `codegen/ws_models.hpp.in` hold the hand-written
parts of the generated headers; `codegen/ws.py` maps the AsyncAPI document,
and `codegen/common.py` shares YAML loading, naming, and C++ emission helpers.

Benchmarks live in `benchmarks/`. Run them with `make bench`, and pass Google
Benchmark flags through `BENCH_ARGS`, for example
`make bench BENCH_ARGS=--benchmark_filter=WsParse`. Each reports heap
allocations per iteration as `allocs` and `alloc_bytes`, and on macOS the
`instructions` per iteration, which stay steady on a busy machine.
