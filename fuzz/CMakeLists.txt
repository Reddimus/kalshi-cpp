foreach(target fuzz_strip_nulls fuzz_rest_decode fuzz_ws_frames)
    add_executable(${target} ${target}.cpp)
    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(${target} PRIVATE kalshi::kalshi glaze::glaze)
    target_link_options(${target} PRIVATE -fsanitize=fuzzer)
    kalshi_configure_target(${target})
endforeach()
