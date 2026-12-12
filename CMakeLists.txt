cmake_minimum_required(VERSION 3.20)
project(dot_station LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(DOT_STATION_BUILD_TESTS "Build host unit tests" ON)

include(FetchContent)
set(JSON_BuildTests OFF CACHE BOOL "Build nlohmann/json tests" FORCE)
FetchContent_Declare(nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(nlohmann_json)

FetchContent_Declare(mbedtls
    GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
    GIT_TAG v3.6.2
    GIT_SHALLOW TRUE
)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(mbedtls)

add_library(dot_station_core STATIC
    src/core/secret.cpp
    src/core/logger.cpp
    src/core/config.cpp
)
target_include_directories(dot_station_core PUBLIC src)
target_compile_options(dot_station_core PRIVATE -Wall -Wextra -Wpedantic)

add_library(dot_station_bridge STATIC
    src/bridge/text_cleaner.cpp
    src/bridge/response_assembler.cpp
    src/bridge/slack_protocol.cpp
    src/bridge/mbedtls_transport.cpp
    src/bridge/slack_client.cpp
)
target_link_libraries(dot_station_bridge PUBLIC dot_station_core PRIVATE nlohmann_json::nlohmann_json mbedtls)
target_compile_options(dot_station_bridge PRIVATE -Wall -Wextra -Wpedantic)

add_executable(dot-station src/main.cpp)
target_link_libraries(dot-station PRIVATE dot_station_bridge dot_station_core)

if(DOT_STATION_BUILD_TESTS)
    enable_testing()
    add_executable(core_test tests/core_test.cpp)
    target_link_libraries(core_test PRIVATE dot_station_core)
    add_test(NAME core_test COMMAND core_test)
    add_executable(bridge_test tests/bridge_test.cpp)
    target_link_libraries(bridge_test PRIVATE dot_station_bridge nlohmann_json::nlohmann_json)
    add_test(NAME bridge_test COMMAND bridge_test)
endif()
