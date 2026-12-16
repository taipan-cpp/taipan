# libs/io/epoll/tests — Wave 5.1 GTest suite (Red → Green → Refactor).
#
# Lives in the epoll adapter layer (this TU includes <sys/epoll.h> and
# <sys/socket.h> — the one place they belong). taipan::core stays sterile.

cmake_minimum_required(VERSION 3.30)

add_executable(test_epoll_engine
    test_epoll_engine.cpp
    sterile_io_engine_header.cpp
)

target_link_libraries(test_epoll_engine PRIVATE
    taipan::io::epoll
    taipan::core
    GTest::gtest_main
)

target_compile_features(test_epoll_engine PRIVATE cxx_std_26)
set_target_properties(test_epoll_engine PROPERTIES
    CXX_EXTENSIONS OFF
)

gtest_discover_tests(test_epoll_engine)