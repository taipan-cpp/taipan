# libs/transports/http2_nghttp2 — HTTP/2 (h2c prior-knowledge) inbound adapter (Wave 4).
#
# Concrete adapter: binds 127.0.0.1, speaks h2c via libnghttp2, adapts each
# stream to the shared web_core Router (INTENTS.md §2.3). POSIX socket headers
# and <nghttp2/nghttp2.h> live ONLY here — never in stream_codec / web_core /
# examples/realworld/core (INTENTS.md §2).
#
# The system library is resolved through PkgConfig (libnghttp2.pc) and linked
# as the IMPORTED target PkgConfig::NGHTTP2. Header-only INTERFACE library,
# namespace-correct ALIAS target ready for an eventual out-of-tree move
# (AGENTS.md).

cmake_minimum_required(VERSION 3.30)

add_library(http2_nghttp2 INTERFACE)
add_library(taipan::http2_nghttp2 ALIAS http2_nghttp2)

target_include_directories(http2_nghttp2 INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(http2_nghttp2 INTERFACE taipan::core)

find_package(PkgConfig REQUIRED)
pkg_check_modules(NGHTTP2 REQUIRED IMPORTED_TARGET libnghttp2)

# deps/ ships a relocated libnghttp2 tree (its .pc files carry the absolute
# prefix of the directory the tree was built under, e.g. the pre-rename
# checkout). When the baked prefix no longer resolves, retarget the IMPORTED
# target at the deps/merged shipped with THIS checkout. deps/ itself is never
# modified (AGENTS.md).
set(TAIPAN_DEPS_MERGED "${taipan_SOURCE_DIR}/deps/merged")
if(NOT EXISTS "${NGHTTP2_INCLUDE_DIRS}/nghttp2/nghttp2.h")
    set_property(TARGET PkgConfig::NGHTTP2 PROPERTY
        INTERFACE_INCLUDE_DIRECTORIES "${TAIPAN_DEPS_MERGED}/include")
    set_property(TARGET PkgConfig::NGHTTP2 PROPERTY
        INTERFACE_LINK_DIRECTORIES "${TAIPAN_DEPS_MERGED}/lib/x86_64-linux-gnu")
    set_property(TARGET PkgConfig::NGHTTP2 PROPERTY
        INTERFACE_LINK_LIBRARIES "nghttp2")
endif()

target_link_libraries(http2_nghttp2 INTERFACE PkgConfig::NGHTTP2)

target_compile_features(http2_nghttp2 INTERFACE cxx_std_26)
set_target_properties(http2_nghttp2 PROPERTIES INTERFACE_CXX_EXTENSIONS OFF)

if(TAIPAN_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()