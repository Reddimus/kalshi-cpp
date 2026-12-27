# Shortcuts around CMake for day-to-day work. Run `make help` for the list.

BUILD_DIR ?= build
BUILD_TYPE ?= Release
CMAKE_ARGS ?=
JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
CTEST_FLAGS := --output-on-failure --no-tests=error
# Keep the loopback and sanitizer suites bounded even on large machines.
TEST_JOBS := $(or $(filter 1 2 3,$(JOBS)),4)
PYTHON ?= python3
# Homebrew's llvm@18 is keg-only, so it is not on PATH.
CLANG_FORMAT ?= $(firstword $(shell command -v clang-format-18 2>/dev/null) \
	$(wildcard /opt/homebrew/opt/llvm@18/bin/clang-format /usr/local/opt/llvm@18/bin/clang-format) \
	$(shell command -v clang-format 2>/dev/null))
CLANG_FORMAT_MAJOR := 18
# Tracked and new C++ sources that exist on disk (deleted files are skipped).
# tools/cpp_auto_audit.py audits the same suffixes.
CPP_SOURCES = git ls-files -z --cached --others --exclude-standard \
	'*.cpp' '*.hpp' '*.h' '*.ipp' '*.inl' '*.cc' '*.cxx' '*.hh' '*.hxx' | \
	xargs -0 sh -c 'for f; do [ -e "$$f" ] && printf "%s\0" "$$f" || true; done' _

.PHONY: all configure build debug test sanitize tsan configure-tidy tidy bench consumers codegen docs lint lint-docs \
	format pre-commit install-hooks coverage clean help check-clang-format

.DEFAULT_GOAL := all

all: build

configure:
	cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=$(BUILD_TYPE) $(CMAKE_ARGS)

build: configure
	cmake --build $(BUILD_DIR) --parallel $(JOBS)

debug:
	$(MAKE) build BUILD_DIR=build-debug BUILD_TYPE=Debug

test: build
	ctest --test-dir $(BUILD_DIR) $(CTEST_FLAGS) --parallel $(TEST_JOBS) -E '^kalshi_parse_benchmark$$'
	ctest --test-dir $(BUILD_DIR) $(CTEST_FLAGS) --parallel 1 -R '^kalshi_parse_benchmark$$'

sanitize:
	$(MAKE) test BUILD_DIR=build-asan BUILD_TYPE=Debug \
		CMAKE_ARGS="-DKALSHI_ENABLE_SANITIZERS=ON -DKALSHI_BUILD_EXAMPLES=OFF $(CMAKE_ARGS)"

tsan:
	$(MAKE) test BUILD_DIR=build-tsan BUILD_TYPE=Debug \
		CMAKE_ARGS="-DKALSHI_ENABLE_THREAD_SANITIZER=ON -DKALSHI_BUILD_EXAMPLES=OFF $(CMAKE_ARGS)"

configure-tidy:
	$(MAKE) configure BUILD_DIR=build-tidy BUILD_TYPE=Debug \
		CMAKE_ARGS="-DKALSHI_ENABLE_CLANG_TIDY=ON -DKALSHI_BUILD_TESTS=OFF -DKALSHI_BUILD_EXAMPLES=OFF $(CMAKE_ARGS)"

tidy: configure-tidy
	cmake --build build-tidy --parallel $(JOBS)

bench:
	$(MAKE) build BUILD_DIR=build-bench BUILD_TYPE=Release \
		CMAKE_ARGS="-DKALSHI_BUILD_BENCHMARKS=ON -DKALSHI_BUILD_TESTS=OFF -DKALSHI_BUILD_EXAMPLES=OFF $(CMAKE_ARGS)"
	./build-bench/benchmarks/kalshi_benchmarks $(BENCH_ARGS)

consumers:
	./tools/test_consumers.sh

# Needs Doxygen 1.18 or later, which draws the Mermaid diagrams. Opens at
# build-docs/html/index.html.
docs:
	@ver=$$(./tools/project_version.sh); \
		major=$${ver%%.*}; \
		rest=$${ver#*.}; \
		minor=$${rest%%.*}; \
		patch=$${rest#*.}; \
		mkdir -p build-docs/include/kalshi; \
		sed -e "s/@PROJECT_VERSION@/$$ver/g" \
			-e "s/@PROJECT_VERSION_MAJOR@/$$major/g" \
			-e "s/@PROJECT_VERSION_MINOR@/$$minor/g" \
			-e "s/@PROJECT_VERSION_PATCH@/$$patch/g" \
			include/kalshi/version.hpp.in > build-docs/include/kalshi/version.hpp; \
		KALSHI_VERSION="$$ver" doxygen Doxyfile

# Needs PyYAML and clang-format 18.
codegen:
	CLANG_FORMAT="$(CLANG_FORMAT)" $(PYTHON) tools/codegen/generate.py

check-clang-format:
	@test -n "$(CLANG_FORMAT)" || { echo "clang-format $(CLANG_FORMAT_MAJOR) is required"; exit 1; }
	@major=$$($(CLANG_FORMAT) --version | sed -E 's/.*version ([0-9]+).*/\1/'); \
		test "$$major" = "$(CLANG_FORMAT_MAJOR)" || \
		{ echo "clang-format $(CLANG_FORMAT_MAJOR) is required; found $$major"; exit 1; }

lint: check-clang-format
	$(CPP_SOURCES) | xargs -0 $(CLANG_FORMAT) --dry-run --Werror
	$(PYTHON) tools/cpp_auto_audit.py
	$(PYTHON) tools/test_cpp_auto_audit.py
	CLANG_FORMAT="$(CLANG_FORMAT)" $(PYTHON) tools/codegen/generate.py --check
	$(PYTHON) -m unittest discover -q -s tools/codegen
	$(PYTHON) tools/test_release_gate.py
	$(PYTHON) tools/test_dependency_pins.py
	$(PYTHON) tools/test_websockets_cmake.py

lint-docs:
	markdownlint-cli2

format: check-clang-format
	$(CPP_SOURCES) | xargs -0 $(CLANG_FORMAT) -i

pre-commit: format lint

# Installs a hook that runs `make lint` on every commit, so unformatted code
# fails instead of being formatted after it is staged. Works in worktrees too.
install-hooks:
	@hook="$$(git rev-parse --git-path hooks)/pre-commit"; \
		printf '#!/bin/sh\nexec make lint\n' > "$$hook" && chmod +x "$$hook" && \
		echo "Installed $$hook"

# Needs lcov and genhtml.
coverage:
	$(MAKE) test BUILD_DIR=build-coverage BUILD_TYPE=Debug \
		CMAKE_ARGS="-DKALSHI_ENABLE_COVERAGE=ON -DKALSHI_BUILD_EXAMPLES=OFF $(CMAKE_ARGS)"
	lcov --capture --directory build-coverage --output-file build-coverage/coverage.info \
		--ignore-errors mismatch,inconsistent
	lcov --extract build-coverage/coverage.info "$(CURDIR)/src/*" "$(CURDIR)/include/*" \
		--output-file build-coverage/coverage.info
	genhtml build-coverage/coverage.info --output-directory build-coverage/html
	@echo "Report: build-coverage/html/index.html"

clean:
	rm -rf build build-*

# Runs an example with .env loaded and ARGS as its arguments:
#   make run-market_data ARGS=KXHIGHNY
run-%: build
	@set -a; if [ -f .env ]; then . ./.env; fi; set +a; ./$(BUILD_DIR)/examples/example_$* $(ARGS)

help:
	@echo "make build        Configure and build (BUILD_TYPE=$(BUILD_TYPE), BUILD_DIR=$(BUILD_DIR))"
	@echo "make test         Build and run the test suite"
	@echo "make debug        Debug build in build-debug/"
	@echo "make sanitize     ASan + UBSan tests in build-asan/"
	@echo "make tsan         ThreadSanitizer tests in build-tsan/"
	@echo "make tidy         clang-tidy build in build-tidy/"
	@echo "make bench        Google Benchmark suite in build-bench/ (BENCH_ARGS=...)"
	@echo "make consumers    Check install and FetchContent consumers"
	@echo "make codegen      Regenerate the REST client and WebSocket types from spec/"
	@echo "make docs         Doxygen API reference in build-docs/html"
	@echo "make lint         clang-format, explicit-type audit, generated-code check"
	@echo "make lint-docs    markdownlint"
	@echo "make format       Format C++ sources in place"
	@echo "make pre-commit   format + lint"
	@echo "make install-hooks  Run make lint on every git commit"
	@echo "make coverage     lcov report in build-coverage/html"
	@echo "make run-NAME     Run examples/NAME.cpp with .env loaded (ARGS=...)"
	@echo "make clean        Remove build directories"
