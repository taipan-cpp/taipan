# examples/quickstart — compact Open Source quickstart (Wave 5 / Branch B).
#
# Builds the quickstart_http1_server executable and the test_quickstart
# integration test: a live Http1Server on a kernel-assigned port (port 0),
# driven by a raw POSIX HTTP/1.1 client — the same route/DTO surface as
# main.cpp. Valid 200 OK, Fail-Fast 422 (min_length/max_length) and the
# auto-generated GET /openapi.json are asserted end-to-end.

cmake_minimum_required(VERSION 3.30)

add_executable(quickstart_http1_server main.cpp)
target_link_libraries(quickstart_http1_server PRIVATE taipan::http1)
target_compile_features(quickstart_http1_server PRIVATE cxx_std_26)
set_target_properties(quickstart_http1_server PROPERTIES CXX_EXTENSIONS OFF)

if(TAIPAN_BUILD_TESTS)
    add_executable(test_quickstart tests/test_quickstart.cpp)
    target_link_libraries(test_quickstart PRIVATE taipan::http1 GTest::gtest_main)
    target_compile_features(test_quickstart PRIVATE cxx_std_26)
    set_target_properties(test_quickstart PROPERTIES CXX_EXTENSIONS OFF)
    gtest_discover_tests(test_quickstart)
endif()
