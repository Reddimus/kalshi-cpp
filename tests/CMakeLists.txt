include(GoogleTest)
function(kalshi_configure_tests target)
    target_link_libraries(${target} PRIVATE
        GTest::gtest_main OpenSSL::Crypto ${KALSHI_WEBSOCKETS_TARGET})
    if(WIN32)
        # The WebSocket test server includes <libwebsockets.h>, which pulls in <windows.h>.
        target_compile_definitions(${target} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(${target} PRIVATE ws2_32)
    endif()
    kalshi_configure_target(${target})
    # Instrumented binaries can take several seconds to list tests on macOS runners.
    gtest_discover_tests(${target} DISCOVERY_MODE PRE_TEST DISCOVERY_TIMEOUT 30
        PROPERTIES TIMEOUT 30)
endfunction()

add_executable(kalshi_tests
    test_api_support.cpp
    test_examples.cpp
    test_features.cpp
    test_fixed_point.cpp
    test_fuzz_corpus.cpp
    test_helpers.cpp
    test_http_client.cpp
    test_operation_routes.cpp
    test_operations.cpp
    test_signer.cpp
    test_transports.cpp
    test_version.cpp
    test_ws_client.cpp
    test_ws_frames.cpp
    test_ws_lifecycle.cpp
    test_ws_messages.cpp
    test_ws_subscriptions.cpp
    test_ws_tls.cpp
    test_ws_tls_backend.cpp)
# Tests reach implementation headers under src/, which include Glaze.
target_include_directories(kalshi_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/fuzz
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/src/api
    ${PROJECT_SOURCE_DIR}/src/ws)
target_compile_definitions(kalshi_tests PRIVATE
    KALSHI_FUZZ_SEEDS_DIR="${PROJECT_SOURCE_DIR}/fuzz/seeds")
target_link_libraries(kalshi_tests PRIVATE kalshi::kalshi glaze::glaze)
kalshi_configure_tests(kalshi_tests)
# The generated route tests also cover operations Kalshi marks deprecated.
set_source_files_properties(test_operation_routes.cpp PROPERTIES COMPILE_OPTIONS
    "$<IF:$<CXX_COMPILER_ID:MSVC>,/wd4996,-Wno-deprecated-declarations>")

# The OpenSSL allocator must be installed before the first allocation. On Ubuntu,
# linking the HTTP layer pulls in libssh through libcurl, which uses OpenSSL at startup.
add_executable(kalshi_ws_signing_tests test_ws_signing_failure.cpp)
target_link_libraries(kalshi_ws_signing_tests PRIVATE kalshi::kalshi_ws)
kalshi_configure_tests(kalshi_ws_signing_tests)

# Its own binary, because it replaces operator new for the whole process.
if(TARGET kalshi_allocation_counter)
    add_executable(kalshi_allocation_tests test_allocation_counter.cpp
        test_allocation_budgets.cpp test_signer_key_file_memory.cpp
        test_ws_allocation_failure.cpp)
    target_link_libraries(kalshi_allocation_tests PRIVATE kalshi_allocation_counter kalshi::kalshi)
    target_include_directories(kalshi_allocation_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${PROJECT_SOURCE_DIR}/src/ws)
    kalshi_configure_tests(kalshi_allocation_tests)
endif()

# Coarse throughput guard: fails only on order-of-magnitude regressions.
# Instrumented builds run it for correctness only.
add_executable(kalshi_parse_benchmark parse_benchmark.cpp)
target_include_directories(kalshi_parse_benchmark PRIVATE ${PROJECT_SOURCE_DIR}/src/api
    ${PROJECT_SOURCE_DIR}/src/ws)
target_link_libraries(kalshi_parse_benchmark PRIVATE kalshi::kalshi glaze::glaze)
kalshi_configure_target(kalshi_parse_benchmark)
if(KALSHI_ENABLE_SANITIZERS OR KALSHI_ENABLE_THREAD_SANITIZER OR KALSHI_ENABLE_COVERAGE OR KALSHI_BUILD_FUZZERS)
    add_test(NAME kalshi_parse_benchmark COMMAND kalshi_parse_benchmark --no-timing)
else()
    add_test(NAME kalshi_parse_benchmark COMMAND kalshi_parse_benchmark
        $<$<OR:$<CONFIG:Debug>,$<CONFIG:>>:--no-timing>)
endif()
set_tests_properties(kalshi_parse_benchmark PROPERTIES TIMEOUT 30)
