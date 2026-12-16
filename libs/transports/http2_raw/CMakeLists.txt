# libs/transports/http2_raw — zero-dependency h2c transport (Wave 5.2).
#
# Concrete inbound adapter for taipan::core on top of taipan::io::epoll
# (EpollEngine reactor + coroutine I/O). The POSIX networking headers live ONLY
# in src/server.cpp — the public headers are sterile (INTENTS.md §2). No
# libnghttp2, no deps/ — pure core + epoll + std.

cmake_minimum_required(VERSION 3.30)

add_library(http2_raw STATIC
    src/server.cpp
)
add_library(taipan::http2 ALIAS http2_raw)

target_include_directories(http2_raw PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(http2_raw PUBLIC taipan::core taipan::io::epoll)
target_compile_features(http2_raw PUBLIC cxx_std_26)
set_target_properties(http2_raw PROPERTIES CXX_EXTENSIONS OFF)

if(TAIPAN_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()