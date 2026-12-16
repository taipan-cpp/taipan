# libs/transports/http2_raw/tests — Wave 5.2 suite.
#
# test_http2_framer       — unit: binary frame header parse/serialize bounds
#                            + HPACK (static table, dynamic table, Huffman).
# test_http2_transport    — acceptance: live Http2Server on a kernel-assigned
#                            port driven by a raw h2c client built on the same
#                            public frame/hpack building blocks (no nghttp2).

cmake_minimum_required(VERSION 3.30)

add_executable(test_http2_framer
    test_http2_framer.cpp
)
target_link_libraries(test_http2_framer PRIVATE taipan::http2 GTest::gtest_main)
target_compile_features(test_http2_framer PRIVATE cxx_std_26)
set_target_properties(test_http2_framer PROPERTIES CXX_EXTENSIONS OFF)
gtest_discover_tests(test_http2_framer)

add_executable(test_http2_transport
    test_http2_transport.cpp
)
target_link_libraries(test_http2_transport PRIVATE
    taipan::http2
    taipan_examples::realworld_api
    GTest::gtest_main
)
target_compile_features(test_http2_transport PRIVATE cxx_std_26)
set_target_properties(test_http2_transport PROPERTIES CXX_EXTENSIONS OFF)
gtest_discover_tests(test_http2_transport)