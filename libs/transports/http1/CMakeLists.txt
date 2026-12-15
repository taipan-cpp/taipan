# libs/transports/http1 — HTTP/1.1 inbound transport adapter (Wave 3).
#
# Concrete adapter: binds 127.0.0.1, reads HTTP/1.1 request lines/headers,
# wraps the body as the lazy web::ByteStream coroutine and feeds the shared
# web_core Router (INTENTS.md §2.3). POSIX socket headers live ONLY here.
# Header-only INTERFACE library, namespace-correct ALIAS target ready for an
# eventual out-of-tree move (AGENTS.md).

cmake_minimum_required(VERSION 3.30)

add_library(http1 INTERFACE)
add_library(cpp26_stream::http1 ALIAS http1)

target_include_directories(http1 INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(http1 INTERFACE cpp26_stream::web_core)
target_compile_features(http1 INTERFACE cxx_std_26)
set_target_properties(http1 PROPERTIES INTERFACE_CXX_EXTENSIONS OFF)

if(CPP26_STREAM_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()
