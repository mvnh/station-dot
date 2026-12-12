cmake_minimum_required(VERSION 3.20)
project(dot_station LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(DOT_STATION_BUILD_TESTS "Build host unit tests" ON)

add_library(dot_station_core STATIC
    src/core/secret.cpp
    src/core/logger.cpp
    src/core/config.cpp
)
target_include_directories(dot_station_core PUBLIC src)
target_compile_options(dot_station_core PRIVATE -Wall -Wextra -Wpedantic)

add_executable(dot-station src/main.cpp)
target_link_libraries(dot-station PRIVATE dot_station_core)

if(DOT_STATION_BUILD_TESTS)
    enable_testing()
    add_executable(core_test tests/core_test.cpp)
    target_link_libraries(core_test PRIVATE dot_station_core)
    add_test(NAME core_test COMMAND core_test)
endif()
