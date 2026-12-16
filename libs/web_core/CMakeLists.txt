# libs/web_core — Generic Subdomain (INTENTS.md §2).
#
# INTERFACE library (header-only): depends only on taipan::codec. It
# propagates codec's INTERFACE -freflection to consumers, so the DTO reflection
# rungs (parse_into/to_json in route registration, OpenAPI schema snippets)
# come alive exactly in the TUs that register concrete types — the pattern
# AGENTS.md pins down. No networking headers anywhere in this target.

cmake_minimum_required(VERSION 3.30)

add_library(core INTERFACE)
add_library(taipan::core ALIAS core)

target_include_directories(core INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(core INTERFACE taipan::codec)
target_compile_features(core INTERFACE cxx_std_26)
set_target_properties(core PROPERTIES INTERFACE_CXX_EXTENSIONS OFF)

if(TAIPAN_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()
