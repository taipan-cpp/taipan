# libs/transports/http2_nghttp2/tests — Wave 4 integration tests.
#
# A live Http2Server (port 0, background accept thread) with the FULL RealWorld
# route set is driven end-to-end over real h2c: the client side is a raw
# nghttp2_session_client_new3 on a local TCP socket. Covers the full RealWorld
# scenario (register -> login -> current user -> create article with tagList ->
# read by slug -> /openapi.json), the Fail-Fast invariants (422/400 +
# RST_STREAM(NGHTTP2_CANCEL) on an early DATA frame without tearing the TCP
# connection down) and transport-level behaviour (port 0, stop/join, signals).

cmake_minimum_required(VERSION 3.30)

add_executable(test_http2_transport ${CMAKE_CURRENT_SOURCE_DIR}/test_http2_transport.cpp)

target_link_libraries(test_http2_transport PRIVATE
    cpp26_stream::http2_nghttp2
    cpp26_stream_examples::realworld_api
    GTest::gtest_main
)

target_compile_features(test_http2_transport PRIVATE cxx_std_26)
set_target_properties(test_http2_transport PROPERTIES CXX_EXTENSIONS OFF)

gtest_discover_tests(test_http2_transport)