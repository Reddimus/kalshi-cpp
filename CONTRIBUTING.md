# Contributing

Report security issues privately via [SECURITY.md](SECURITY.md), not in a public issue.

## Set up

Install the [README's dependencies](README.md#install), then the development tools:

```bash
git clone https://github.com/Reddimus/kalshi-cpp.git && cd kalshi-cpp
# Ubuntu 24.04
sudo apt install ninja-build clang-format-18 python3-yaml jq
# macOS: make finds Homebrew's keg-only llvm@18, and PyYAML runs from a virtual environment
brew install ninja llvm@18 jq
python3 -m venv .venv && .venv/bin/pip install pyyaml && export PYTHON=.venv/bin/python
make test lint
```

## Windows 11 and Ubuntu on WSL

Run these commands from the repository root. Each platform needs its own build directory.

### Windows 11 or later (x64)

Install Visual Studio 2022 17.14+ with **Desktop development with C++**, Git, Python 3,
Ninja and CMake 3.31+. From Start, open **x64 Native Tools Command Prompt
for VS 2022** and run `powershell -NoProfile`. Check that `$env:VSCMD_ARG_TGT_ARCH`
prints `x64` and `cl` reports version 19.44 or newer for x64.
If `cmake --version` selects an older bundled copy, put the newer CMake
`bin` directory first on `PATH` in that shell. Set `$env:VCPKG_ROOT` to a
[bootstrapped vcpkg checkout](https://learn.microsoft.com/vcpkg/get_started/get-started).
CMake installs dependencies from `vcpkg.json` on the first configure.

```powershell
cmake -S . -B build-windows -G Ninja -DCMAKE_BUILD_TYPE=Release `
  "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows -DKALSHI_USE_SYSTEM_GLAZE=ON
cmake --build build-windows --parallel 4
ctest --test-dir build-windows --output-on-failure
```

### Ubuntu on WSL 2

Use Ubuntu 24.04 or 26.04 with GCC 13+ and CMake 3.31+. Clone with Linux Git
under `~/src` and run the commands in Ubuntu.
Ubuntu 24.04 ships CMake 3.28, so the commands below install a newer copy with pipx.

```bash
sudo apt update
sudo apt install build-essential git cmake ninja-build pkg-config python3 pipx \
  libcurl4-openssl-dev libssl-dev libwebsockets-dev
. /etc/os-release
if [ "$VERSION_ID" = "24.04" ]; then
  pipx install 'cmake>=3.31'
  export PATH="$HOME/.local/bin:$PATH"
fi
cmake -S . -B build-wsl -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-wsl --parallel 4
ctest --test-dir build-wsl --output-on-failure
```

## Everyday commands

```bash
make test        # Release build and tests
make format      # Apply clang-format
make lint        # clang-format 18, explicit-type audit, stale codegen check
make lint-docs   # markdownlint (needs markdownlint-cli2)
```

`make help` lists the rest, such as sanitizer, clang-tidy, coverage, and benchmark builds.
Run `make format lint test` before pushing, plus `make lint-docs` after editing Markdown (`make install-hooks` runs `make lint` on each commit). CI checks Linux, macOS, Windows, sanitizers, `clang-tidy`, and consumers.

`make tidy` needs clang-tidy 18. On Ubuntu, match CI with clang and `libc++`:

```bash
make tidy CMAKE_ARGS="-DCMAKE_CXX_COMPILER=clang++-18 -DCMAKE_CXX_FLAGS=-stdlib=libc++"
```

clang-tidy 18 cannot parse the C++ headers in current Xcode SDKs, so on macOS run it in a Linux
container or VM instead.

`make test` and `make sanitize` replay `fuzz/seeds/` deterministically. For coverage-guided
fuzzing with Clang's `libFuzzer`, build the opt-in targets (`fuzz_strip_nulls`,
`fuzz_rest_decode`, `fuzz_ws_frames`):

```bash
# Ubuntu 24.04 (clang-19 + libclang-rt-19-dev)
cmake -S . -B build-fuzz -DCMAKE_CXX_COMPILER=clang++-19 -DKALSHI_BUILD_FUZZERS=ON -DKALSHI_BUILD_TESTS=OFF -DKALSHI_BUILD_EXAMPLES=OFF
# macOS (Homebrew LLVM)
cmake -S . -B build-fuzz -DCMAKE_CXX_COMPILER="$(brew --prefix llvm)/bin/clang++" -DKALSHI_BUILD_FUZZERS=ON -DKALSHI_BUILD_TESTS=OFF -DKALSHI_BUILD_EXAMPLES=OFF

cmake --build build-fuzz --parallel
mkdir -p build-fuzz/corpus
./build-fuzz/fuzz/fuzz_ws_frames build-fuzz/corpus fuzz/seeds/ws_frames -max_total_time=30
```

## Generated code

`tools/codegen/generate.py` writes the REST client from `spec/openapi.yaml` and the WebSocket types from `spec/asyncapi.yaml`; [ARCHITECTURE.md](ARCHITECTURE.md#from-the-specs-to-c) shows every file it writes.

After editing a spec, generator script, or `tools/codegen/*.in` template, run `make codegen` and commit the result (`make lint` rejects stale output). See [docs/research.md](docs/research.md) for spec refresh steps, and review `REQUIRED_ALTERNATIVES` when updating exit-trigger contracts.

The generator fails fast on unmapped spec features such as `oneOf`, `PATCH`, or header parameters rather than silently dropping them. `tools/codegen/test_codegen.py` covers these checks as part of `make lint`.

## Code style

- Return `kalshi::Result<T>` (`std::expected<T, Error>`) from public APIs; do not throw exceptions.
- Spell out local variable types (`auto` is allowed only for structured bindings, lambdas, iterators, `// auto-ok: reason` annotations, or `tools/cpp_auto_allowlist.txt`; checked by `make lint`).
- Follow `.clang-format` (tabs, 100 columns, project headers before system headers).
- Read/write JSON through Glaze; null-stripping fallback runs only after validating the full payload.
- Keep tests offline using an injected `HttpTransport` or the local servers in `tests/`.

## Pull requests

- Branch from `main` using `feat/`, `fix/`, `perf/`, `docs/`, `ci/`, `refactor/`, `test/`, or `chore/`.
- Title PRs using [Conventional Commits](https://www.conventionalcommits.org/), e.g. `fix(ws): keep subscriptions across reconnects` (PRs are squash-merged).
- Write PRs, comments, commit titles, and documentation for a first-time contributor, reviewer, or user: keep them clear, easy to follow, and as short as reasonably possible without sacrificing quality, omit local-only context unless it is relevant, and include Mermaid diagrams, images, GIFs, or videos when they serve as helpful visual aids.
- Record user-visible changes in `CHANGELOG.md` under `[Unreleased]`.

## Releases

1. Set `VERSION` in `CMakeLists.txt`, move `[Unreleased]` entries to `[X.Y.Z]` with updated compare links in `CHANGELOG.md` (using absolute URLs), and update `GIT_TAG` in `README.md`.
2. Merge that release PR to `main`.
3. Tag and push `git tag -a vX.Y.Z -m "Release X.Y.Z" && git push origin vX.Y.Z` (or `-s` to
   sign). `release.yml` publishes the GitHub release once CI passes, and `docs.yml` deploys the
   API reference.
4. Compute the release archive hashes (`curl -sL https://github.com/Reddimus/kalshi-cpp/archive/refs/tags/vX.Y.Z.tar.gz | shasum -a 512`, or `-a 256` for Conan) and update both downstream registries from your forks:
   - **vcpkg:** update `version` in `ports/kalshi-cpp/vcpkg.json` and `SHA512` in `portfile.cmake`, run `./vcpkg x-add-version kalshi-cpp`, commit, and open a PR against `microsoft/vcpkg`.
   - **ConanCenter** (once [kalshi-cpp#31050](https://github.com/conan-io/conan-center-index/pull/31050) merges): update `recipes/kalshi-cpp/config.yml` and `recipes/kalshi-cpp/all/conandata.yml`, and open a PR against `conan-io/conan-center-index`.

While in `0.x`, minor releases may introduce API changes; patch releases contain only fixes.

## License

Contributions are licensed under the repository's MIT license.
