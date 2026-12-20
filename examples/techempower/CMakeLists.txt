# examples/techempower — minimal high-performance HTTP/1.1 server for the
# TechEmpower Framework Benchmarks (json + plaintext only, no database).
#
# Architecture (ROADMAP.md Branch A, "Thread-per-core"):
#   * one listening socket with SO_REUSEPORT on 0.0.0.0:<port> (8080 default,
#     overridable via argv `--port` / env PORT);
#   * N = std::thread::hardware_concurrency() (fall back to 1) independent
#     std::jthread workers, each with its OWN taipan::io::epoll::EpollEngine
#     instance accepting on the same port — the kernel distributes the
#     accept()s across the workers (shared-nothing, no cross-thread locks);
#   * per-connection coroutine loop: HTTP/1.1 Keep-Alive + pipelining — every
#     complete request found in the accumulated receive buffer is dispatched
#     and replied to before the next epoll_wait (several requests delivered in
#     one TCP packet are handled in one resume, no extra recv round-trip);
#   * the /json body is serialised DYNAMICALLY through taipan::codec::to_json
#     (TFB spec: a hardcoded JSON response string is forbidden), /plaintext is
#     the literal "Hello, World!" with text/plain;
#   * Server: taipan + Date (RFC 7231 IMF-fixdate) are emitted on every reply;
#     the Date string is cached per worker and refreshed at most once per
#     second (no gmtime/localtime on the request hot path).
#
# POSIX socket headers live ONLY here (adapter layer) — the sterile-core
# invariant (libs/stream_codec/include, libs/web_core/include) is untouched.

cmake_minimum_required(VERSION 3.30)

add_executable(taipan_techempower main.cpp)
target_link_libraries(taipan_techempower PRIVATE taipan::io::epoll taipan::core)
target_compile_features(taipan_techempower PRIVATE cxx_std_26)
set_target_properties(taipan_techempower PROPERTIES CXX_EXTENSIONS OFF)
# Release profile of the benchmark binary: -O3 -march=native -DNDEBUG, no
# sanitizers (AGENTS.md: sanitizers belong to the Debug development build).
target_compile_options(taipan_techempower PRIVATE
    $<$<CONFIG:Release>:-O3;-march=native;-DNDEBUG>
)
target_link_options(taipan_techempower PRIVATE
    $<$<CONFIG:Release>:-O3;-march=native>
)

if(TAIPAN_BUILD_TESTS)
    add_executable(test_techempower tests/test_techempower.cpp)
    target_link_libraries(test_techempower PRIVATE taipan::io::epoll taipan::core GTest::gtest_main)
    target_compile_features(test_techempower PRIVATE cxx_std_26)
    set_target_properties(test_techempower PROPERTIES CXX_EXTENSIONS OFF)
    target_compile_definitions(test_techempower PRIVATE TAIPAN_TECHEMPOWER_BINARY="$<TARGET_FILE:taipan_techempower>")
    gtest_discover_tests(test_techempower)
endif()
