cmake_minimum_required(VERSION 3.30)

project(cpp26_stream_framework
    VERSION 0.1.0
    DESCRIPTION "Zero-copy streaming web microframework built on C++20 coroutines and C++26 reflection"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(CPP26_STREAM_BUILD_TESTS "Build unit and integration tests" ON)
option(CPP26_STREAM_BUILD_EXAMPLES "Build RealWorld example application" ON)
option(CPP26_STREAM_ENABLE_HTTP2_NGHTTP2 "Build HTTP/2 transport adapter via libnghttp2" OFF)

# Санитайзеры в режиме Debug
set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all")
set(CMAKE_EXE_LINKER_FLAGS_DEBUG "${CMAKE_EXE_LINKER_FLAGS_DEBUG} -fsanitize=address,undefined -fno-omit-frame-pointer")

if(CPP26_STREAM_BUILD_TESTS)
    enable_testing()
    find_package(GTest REQUIRED)
    include(GoogleTest)
endif()

# Подключение библиотек ядра по мере выполнения волн разработки
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libs/stream_codec/CMakeLists.txt")
    add_subdirectory(libs/stream_codec)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libs/web_core/CMakeLists.txt")
    add_subdirectory(libs/web_core)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libs/transports/http1/CMakeLists.txt")
    add_subdirectory(libs/transports/http1)
endif()

if(CPP26_STREAM_ENABLE_HTTP2_NGHTTP2 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libs/transports/http2_nghttp2/CMakeLists.txt")
    add_subdirectory(libs/transports/http2_nghttp2)
endif()

if(CPP26_STREAM_BUILD_EXAMPLES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/realworld/CMakeLists.txt")
    add_subdirectory(examples/realworld)
endif()
