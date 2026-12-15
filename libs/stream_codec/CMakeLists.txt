# libs/stream_codec — header-only streaming codec core (Core Domain, INTENTS.md §2).
#
# Pure INTERFACE library: no sources of its own, no -freflection here — the
# reflection machinery only comes alive in consumer TUs that opt in via
# target_compile_options(... INTERFACE -freflection) (tests / web_core /
# examples). That is exactly the pattern AGENTS.md pins down: the library
# itself stays buildable with any toolchain; only consumers pay the
# -freflection cost, and only on the TUs that actually reflect concrete types.

cmake_minimum_required(VERSION 3.30)

add_library(stream_codec INTERFACE)
add_library(cpp26_stream::codec ALIAS stream_codec)

target_include_directories(stream_codec INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# -freflection is part of the library's PUBLIC contract for the codec headers
# (parse_into/to_json struct rungs need it in the consuming TU). Consumers that
# only stream JsonEvents (json_lexer/event_stream/generator) compile fine
# without it, but the flag is exposed INTERFACE so a plain `target_link_libraries`
# is enough to make the reflected rungs available — one opt-in per target, not
# a global CMAKE_CXX_FLAGS change (AGENTS.md).
target_compile_options(stream_codec INTERFACE -freflection)

# C++26, extensions off — inherited from the root project; restate for clarity.
target_compile_features(stream_codec INTERFACE cxx_std_26)
set_target_properties(stream_codec PROPERTIES
    INTERFACE_CXX_EXTENSIONS OFF
)

# Tests opt in to the reflection flag implicitly via the stream_codec link
# (INTERFACE propagation) and additionally get the sanitizer flags from the
# root project's CMAKE_CXX_FLAGS_DEBUG when built in Debug.
if(CPP26_STREAM_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()
