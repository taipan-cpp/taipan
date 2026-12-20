# examples/scalable_app — "One codebase, three scales (Local -> Enterprise ->
# Cloud)" demonstration template (ROADMAP.md Branch B).
#
# Three THIN input adapters over the ONE sterile domain
# (include/scalable_app/domain.hpp — no <sys/*>, <netinet/*>, <unistd.h>):
#   * scalable_app_local      — single taipan::http1::Http1Server node (127.0.0.1);
#   * scalable_app_enterprise — --host/--port listener + SIGTERM/SIGINT
#                               sigwait() graceful shutdown (closed contours);
#   * scalable_app_cloud      — thread-per-core: SO_REUSEPORT + one
#                               taipan::io::epoll::EpollEngine per worker.
#
# POSIX headers live ONLY in the adapter TUs (main_*.cpp). The domain header
# is a sterile core consumer exactly like libs/stream_codec's own tests.

cmake_minimum_required(VERSION 3.30)

add_executable(scalable_app_local main_local.cpp)
target_include_directories(scalable_app_local PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(scalable_app_local PRIVATE taipan::http1)
target_compile_features(scalable_app_local PRIVATE cxx_std_26)
set_target_properties(scalable_app_local PROPERTIES CXX_EXTENSIONS OFF)

add_executable(scalable_app_enterprise main_enterprise.cpp)
target_include_directories(scalable_app_enterprise PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(scalable_app_enterprise PRIVATE taipan::http1)
target_compile_features(scalable_app_enterprise PRIVATE cxx_std_26)
set_target_properties(scalable_app_enterprise PROPERTIES CXX_EXTENSIONS OFF)

add_executable(scalable_app_cloud main_cloud.cpp)
target_include_directories(scalable_app_cloud PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(scalable_app_cloud PRIVATE taipan::io::epoll taipan::http1 taipan::core)
target_compile_features(scalable_app_cloud PRIVATE cxx_std_26)
set_target_properties(scalable_app_cloud PROPERTIES CXX_EXTENSIONS OFF)

if(TAIPAN_BUILD_TESTS)
    add_executable(test_scalable_app tests/test_scalable_app.cpp)
    target_include_directories(test_scalable_app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_scalable_app PRIVATE GTest::gtest_main)
    target_compile_features(test_scalable_app PRIVATE cxx_std_26)
    set_target_properties(test_scalable_app PROPERTIES CXX_EXTENSIONS OFF)
    target_compile_definitions(test_scalable_app PRIVATE
        TAIPAN_SCALABLE_APP_LOCAL_BINARY="$<TARGET_FILE:scalable_app_local>"
        TAIPAN_SCALABLE_APP_ENTERPRISE_BINARY="$<TARGET_FILE:scalable_app_enterprise>"
        TAIPAN_SCALABLE_APP_CLOUD_BINARY="$<TARGET_FILE:scalable_app_cloud>"
    )
    gtest_discover_tests(test_scalable_app)
endif()
