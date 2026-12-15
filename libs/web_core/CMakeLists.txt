# libs/web_core — Generic Subdomain (INTENTS.md §2).
#
# INTERFACE library (header-only): depends only on cpp26_stream::codec. It
# propagates codec's INTERFACE -freflection to consumers, so the DTO reflection
# rungs (parse_into/to_json in route registration, OpenAPI schema snippets)
# come alive exactly in the TUs that register concrete types — the pattern
# AGENTS.md pins down. No networking headers anywhere in this target.

cmake_minimum_required(VERSION 3.30)

add_library(web_core INTERFACE)
add_library(cpp26_stream::web_core ALIAS web_core)

target_include_directories(web_core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(web_core INTERFACE cpp26_stream::codec)
target_compile_features(web_core INTERFACE cxx_std_26)
set_target_properties(web_core PROPERTIES INTERFACE_CXX_EXTENSIONS OFF)

if(CPP26_STREAM_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()