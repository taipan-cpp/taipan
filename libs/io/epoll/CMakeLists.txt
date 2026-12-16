# libs/io/epoll — Linux epoll reactor (Wave 5.1).
#
# Concrete adapter for the taipan::core::IoEngine port. The OS headers
# (<sys/epoll.h>, <sys/socket.h>, <unistd.h>) are confined to src/engine.cpp;
# the public header only repeats the port vocabulary (plain int fd).

cmake_minimum_required(VERSION 3.30)

add_library(taipan_io_epoll STATIC
    src/engine.cpp
)
add_library(taipan::io::epoll ALIAS taipan_io_epoll)

target_include_directories(taipan_io_epoll PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(taipan_io_epoll PUBLIC taipan::core)
target_compile_features(taipan_io_epoll PUBLIC cxx_std_26)
set_target_properties(taipan_io_epoll PROPERTIES CXX_EXTENSIONS OFF)

if(TAIPAN_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()