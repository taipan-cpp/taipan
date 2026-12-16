# examples/realworld — Sample Application Domain (INTENTS.md §2.4).
#
# Two library targets enforce the dependency rule:
#   realworld_core — Domain/Application, depends ONLY on cpp26_stream::codec
#                    (no web_core, no networking headers — DDD layering).
#   realworld_api  — route binding to cpp26_stream::web_core (Inbound Adapter
#                    side), depends on realworld_core + web_core.
# Tests live next to their layer: core tests never include web_core headers;
# api tests drive Router::dispatch(...) purely in memory (Wave 2, no sockets).

cmake_minimum_required(VERSION 3.30)

add_library(realworld_core INTERFACE)
add_library(cpp26_stream_examples::realworld_core ALIAS realworld_core)

target_include_directories(realworld_core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/core/include)
target_link_libraries(realworld_core INTERFACE cpp26_stream::codec)
target_compile_features(realworld_core INTERFACE cxx_std_26)
set_target_properties(realworld_core PROPERTIES INTERFACE_CXX_EXTENSIONS OFF)

add_library(realworld_api INTERFACE)
add_library(cpp26_stream_examples::realworld_api ALIAS realworld_api)

target_include_directories(realworld_api INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
    ${CMAKE_CURRENT_SOURCE_DIR}/api/include
)
target_link_libraries(realworld_api INTERFACE cpp26_stream::web_core realworld_core)
target_compile_features(realworld_api INTERFACE cxx_std_26)
set_target_properties(realworld_api PROPERTIES INTERFACE_CXX_EXTENSIONS OFF)

if(CPP26_STREAM_BUILD_TESTS)
    add_executable(test_realworld_core tests/test_realworld_core.cpp)
    target_link_libraries(test_realworld_core PRIVATE realworld_core GTest::gtest_main)
    target_compile_features(test_realworld_core PRIVATE cxx_std_26)
    set_target_properties(test_realworld_core PROPERTIES CXX_EXTENSIONS OFF)
    gtest_discover_tests(test_realworld_core)

    add_executable(test_realworld_api tests/test_realworld_api.cpp)
    target_link_libraries(test_realworld_api PRIVATE realworld_api GTest::gtest_main)
    target_compile_features(test_realworld_api PRIVATE cxx_std_26)
    set_target_properties(test_realworld_api PROPERTIES CXX_EXTENSIONS OFF)
    gtest_discover_tests(test_realworld_api)
endif()

# Wave 3: executable HTTP/1.1 RealWorld server — ties the InMemory repository
# adapters + api route bindings to the cpp26_stream::http1 transport adapter.
# `--port` (default 8080); SIGINT/SIGTERM handled inside Http1Server.
add_executable(realworld_http1_server src/main_http1.cpp)
target_link_libraries(realworld_http1_server PRIVATE cpp26_stream::http1 realworld_api)
target_compile_features(realworld_http1_server PRIVATE cxx_std_26)
set_target_properties(realworld_http1_server PROPERTIES CXX_EXTENSIONS OFF)

# Wave 4: executable HTTP/2 (h2c) RealWorld server — wires the same
# InMemory repository adapters + api route bindings to the
# cpp26_stream::http2_nghttp2 transport adapter (libnghttp2, prior-knowledge
# h2c). `--port` (default 8080); SIGINT/SIGTERM handled inside Http2Server.
if(CPP26_STREAM_ENABLE_HTTP2_NGHTTP2)
    add_executable(realworld_http2_server src/main_http2.cpp)
    target_link_libraries(realworld_http2_server PRIVATE cpp26_stream::http2_nghttp2 realworld_api)
    target_compile_features(realworld_http2_server PRIVATE cxx_std_26)
    set_target_properties(realworld_http2_server PROPERTIES CXX_EXTENSIONS OFF)
endif()