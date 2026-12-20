cmake_minimum_required(VERSION 3.30)

project(taipan
    VERSION 0.1.0
    DESCRIPTION "Zero-copy streaming web microframework (taipan) built on C++20 coroutines and C++26 reflection"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(TAIPAN_BUILD_TESTS "Build unit and integration tests" ON)
option(TAIPAN_BUILD_EXAMPLES "Build RealWorld example application" ON)

# Санитайзеры в режиме Debug
set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all")
set(CMAKE_EXE_LINKER_FLAGS_DEBUG "${CMAKE_EXE_LINKER_FLAGS_DEBUG} -fsanitize=address,undefined -fno-omit-frame-pointer")

if(TAIPAN_BUILD_TESTS)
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

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libs/io/epoll/CMakeLists.txt")
    add_subdirectory(libs/io/epoll)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libs/transports/http1/CMakeLists.txt")
    add_subdirectory(libs/transports/http1)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libs/transports/http2_raw/CMakeLists.txt")
    add_subdirectory(libs/transports/http2_raw)
endif()

if(TAIPAN_BUILD_EXAMPLES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/realworld/CMakeLists.txt")
    add_subdirectory(examples/realworld)
endif()

if(TAIPAN_BUILD_EXAMPLES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/quickstart/CMakeLists.txt")
    add_subdirectory(examples/quickstart)
endif()

if(TAIPAN_BUILD_EXAMPLES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/techempower/CMakeLists.txt")
    add_subdirectory(examples/techempower)
endif()

if(TAIPAN_BUILD_EXAMPLES AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/examples/scalable_app/CMakeLists.txt")
    add_subdirectory(examples/scalable_app)
endif()

# Правила установки/экспорта целей для подключения через FetchContent:
# потребители делают find_package(taipan) или include() построенного
# taipan-targets.cmake и линкуют taipan::codec / taipan::core /
# taipan::http1 / taipan::http2_nghttp2 (ALIAS-таргеты, готовы к выносу
# в отдельные репозитории — AGENTS.md).
install(TARGETS codec core http1 http2_raw taipan_io_epoll
    EXPORT taipan-targets
)
install(EXPORT taipan-targets
    FILE taipan-targets.cmake
    NAMESPACE taipan::
    DESTINATION lib/cmake/taipan
)
install(DIRECTORY
    libs/stream_codec/include/taipan
    libs/web_core/include/taipan
    libs/io/epoll/include/taipan
    libs/transports/http1/include/taipan
    libs/transports/http2_raw/include/taipan
    DESTINATION include
)
