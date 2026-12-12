# Releasing

Pushing an annotated `vX.Y.Z` tag triggers `.github/workflows/release.yml`,
which verifies the version, requires a green `ci.yml` run on the tagged commit,
extracts release notes from `CHANGELOG.md`, and publishes the GitHub Release.

## Pre-release competitive quality bar

Right before cutting a new release, benchmark the release candidate against the
strongest real-world C++ client SDKs and prediction-market/trading libraries
(for example, peer exchange SDKs and modern C++20/23 HTTP/WebSocket clients).
The release target is **top 2 in every applicable category**, verified with
reproducible evidence:

- **Features:** API surface completeness, wire-schema accuracy, retry/rate-limit
  semantics, WebSocket lifecycle safety, and edge-case coverage.
- **Testing:** deterministic offline unit, transport, consumer (`FetchContent` /
  installed package), and sanitizer tests that catch real regressions without
  redundant bloat.
- **Documentation:** accurate, scannable `README.md`, `ARCHITECTURE.md`,
  `CONTRIBUTING.md`, Doxygen API comments, and runnable examples.
- **Visual aids:** use diagrams, SVGs, Mermaid flowcharts/sequence diagrams, and
  images or terminal recordings wherever they clarify architecture, message
  flows, or workflows as much as reasonably possible.
- **Time/space complexity and performance:** measured serialization, parsing,
  allocation, and latency characteristics under realistic workloads.
- **UI/UX, animations, and visual fidelity** *(where applicable to generated
  docs, interactive demos, or CLI/example output)*: clear hierarchy, responsive
  layout, and readable presentation.
- **User and contributor friendliness:** low-friction setup for both
  non-technical evaluators (clear overview, install paths, troubleshooting) and
  developers/contributors (one-command build/test/lint/codegen, clear module
  boundaries).
- **System design and architecture:** clean target layering, explicit typed
  error boundaries (`std::expected`), minimal coupling, and clear invariants.
- **Repository leanness and density:** high delivered value per line relative to
  total standing across the other categories—keep documentation, comments, and
  tests as short as reasonably possible without sacrificing clarity or coverage.

Before every release, actively look for **new categories** relevant to the
library and refresh the list of **competitors and reference examples** so blind
spots do not accumulate across releases.

## Release checklist

1. Run local gates on the release candidate:

   ```sh
   make test
   make lint
   make lint-docs
   ./tools/test_consumers.sh
   ```

2. Confirm `CMakeLists.txt` `PROJECT_VERSION` (checked by
   `./tools/project_version.sh`) matches the target `X.Y.Z` version and that
   `CHANGELOG.md` contains a populated `## [X.Y.Z]` section.
3. Merge the release preparation pull request to `main` and confirm `ci.yml`
   passes on the merged commit.
4. Tag and push `vX.Y.Z`:

   ```sh
   git tag -a vX.Y.Z -m "vX.Y.Z"
   git push origin vX.Y.Z
   ```

5. Verify `.github/workflows/release.yml` finishes green and the published GitHub
   Release notes match `CHANGELOG.md`.
