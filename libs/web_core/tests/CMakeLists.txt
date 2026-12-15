# libs/web_core/tests — Wave 2 GTest suite for the router pipeline.
#
# Drives Router::dispatch(...) purely in memory: RequestHead + ByteStream
# chunks + a recording AbortSignal, no sockets. Reflection rungs are active in
# THIS TU via the web_core INTERFACE -freflection propagation.

cmake_minimum_required(VERSION 3.30)

add_executable(test_web_core test_web_core.cpp)

target_link_libraries(test_web_core PRIVATE
    web_core
    GTest::gtest_main
)

target_compile_features(test_web_core PRIVATE cxx_std_26)
set_target_properties(test_web_core PROPERTIES
    CXX_EXTENSIONS OFF
)

gtest_discover_tests(test_web_core)