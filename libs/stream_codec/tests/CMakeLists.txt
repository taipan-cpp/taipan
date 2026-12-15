# libs/stream_codec/tests — Wave 1 unit tests for the streaming codec.
#
# GTest + gtest_discover_tests (AGENTS.md TDD pattern). The test TU is where
# the reflection rungs actually come alive: `stream_codec`'s INTERFACE
# -freflection flag is pulled in through target_link_libraries, so this target
# pays the reflection cost exactly once, here, and nowhere else.

cmake_minimum_required(VERSION 3.30)

add_executable(test_stream_codec test_stream_codec.cpp)

target_link_libraries(test_stream_codec PRIVATE
    stream_codec
    GTest::gtest_main
)

target_compile_features(test_stream_codec PRIVATE cxx_std_26)
set_target_properties(test_stream_codec PROPERTIES
    CXX_EXTENSIONS OFF
)

gtest_discover_tests(test_stream_codec)
