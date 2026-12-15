# libs/transports/http1/tests — Wave 3 integration tests.
#
# Drive a live Http1Server (port 0, background accept thread) end-to-end over
# real TCP sockets with the full RealWorld route set: register -> login ->
# current user -> create article (tagList) -> read by slug -> /openapi.json,
# plus the Fail-Fast early-abort behaviour (422/400 + Connection: close
# without draining the remainder of a large announced body).

cmake_minimum_required(VERSION 3.30)

add_executable(test_http1_transport ${CMAKE_CURRENT_SOURCE_DIR}/test_http1_transport.cpp)

target_link_libraries(test_http1_transport PRIVATE
    cpp26_stream::http1
    cpp26_stream_examples::realworld_api
    GTest::gtest_main
)

target_compile_features(test_http1_transport PRIVATE cxx_std_26)
set_target_properties(test_http1_transport PROPERTIES CXX_EXTENSIONS OFF)

gtest_discover_tests(test_http1_transport)
