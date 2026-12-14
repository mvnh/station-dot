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

add_library(dot_station_voice STATIC src/voice/http_speech_client.cpp)
target_link_libraries(dot_station_voice PUBLIC dot_station_core PRIVATE nlohmann_json::nlohmann_json)
target_compile_options(dot_station_voice PRIVATE -Wall -Wextra -Wpedantic)

add_library(dot_station_hardware STATIC src/hardware/double_tap_detector.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(dot_station_hardware PRIVATE src/hardware/plum_adapter.cpp)
endif()
target_link_libraries(dot_station_hardware PUBLIC dot_station_core)
target_compile_options(dot_station_hardware PRIVATE -Wall -Wextra -Wpedantic)

add_library(dot_station_conversation STATIC src/conversation/dialog_fsm.cpp)
target_link_libraries(dot_station_conversation PUBLIC dot_station_core dot_station_bridge dot_station_hardware)
target_compile_options(dot_station_conversation PRIVATE -Wall -Wextra -Wpedantic)

add_library(dot_station_router STATIC
    src/router/intent_router.cpp
    src/router/http_route_classifier.cpp
    src/router/hashed_ml_classifier.cpp
    src/router/uniproxy_protocol.cpp
    src/router/uniproxy_proxy.cpp
)
target_link_libraries(dot_station_router PUBLIC dot_station_core PRIVATE nlohmann_json::nlohmann_json mbedtls)
target_compile_options(dot_station_router PRIVATE -Wall -Wextra -Wpedantic)

add_library(dot_station_notification STATIC src/notification/queue.cpp)
target_link_libraries(dot_station_notification PUBLIC dot_station_core PRIVATE nlohmann_json::nlohmann_json)
target_compile_options(dot_station_notification PRIVATE -Wall -Wextra -Wpedantic)

add_executable(dot-station src/main.cpp)
target_link_libraries(dot-station PRIVATE dot_station_conversation dot_station_voice dot_station_router dot_station_notification)

if(DOT_STATION_BUILD_TESTS)
    enable_testing()
    add_executable(core_test tests/core_test.cpp)
    target_link_libraries(core_test PRIVATE dot_station_core)
    add_test(NAME core_test COMMAND core_test)
    add_executable(bridge_test tests/bridge_test.cpp)
    target_link_libraries(bridge_test PRIVATE dot_station_bridge nlohmann_json::nlohmann_json)
    add_test(NAME bridge_test COMMAND bridge_test)
    add_executable(voice_hardware_test tests/voice_hardware_test.cpp)
    target_link_libraries(voice_hardware_test PRIVATE dot_station_voice dot_station_hardware)
    add_test(NAME voice_hardware_test COMMAND voice_hardware_test)
    add_executable(conversation_test tests/conversation_test.cpp)
    target_link_libraries(conversation_test PRIVATE dot_station_conversation)
    add_test(NAME conversation_test COMMAND conversation_test)
    add_executable(notification_test tests/notification_test.cpp)
    target_link_libraries(notification_test PRIVATE dot_station_notification)
    add_test(NAME notification_test COMMAND notification_test)
    add_executable(router_test tests/router_test.cpp)
    target_link_libraries(router_test PRIVATE dot_station_router nlohmann_json::nlohmann_json)
    target_compile_definitions(router_test PRIVATE DOT_STATION_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    add_test(NAME router_test COMMAND router_test)
endif()
