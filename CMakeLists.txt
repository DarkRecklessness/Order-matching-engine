cmake_minimum_required(VERSION 3.20)

project(order_matching_engine VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)
FetchContent_Declare(
    asio
    GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
    GIT_TAG asio-1-38-2
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(asio)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)

add_library(ome_core
    src/accounts.cpp
    src/matching_engine.cpp
    src/pipeline.cpp
    src/protocol.cpp
    src/security_log.cpp
    src/wal.cpp
)
target_include_directories(ome_core PUBLIC include)
target_link_libraries(ome_core PUBLIC Threads::Threads PRIVATE OpenSSL::Crypto)

add_library(ome_gateway src/gateway.cpp)
target_include_directories(ome_gateway SYSTEM PUBLIC "${asio_SOURCE_DIR}/include")
target_compile_definitions(ome_gateway PUBLIC ASIO_STANDALONE)
target_link_libraries(ome_gateway PUBLIC ome_core)

add_executable(ome_server src/main.cpp)
target_link_libraries(ome_server PRIVATE ome_gateway)

include(CTest)
if(BUILD_TESTING)
    find_package(GTest CONFIG QUIET)
    if(NOT GTest_FOUND)
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG v1.15.2
            GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(googletest)
    endif()
    add_executable(ome_tests tests/core_tests.cpp tests/matching_tests.cpp)
    target_link_libraries(ome_tests PRIVATE ome_gateway GTest::gtest_main)
    include(GoogleTest)
    gtest_discover_tests(ome_tests PROPERTIES TIMEOUT 20)

    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME ome_tcp_smoke
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp_smoke.py"
                    $<TARGET_FILE:ome_server>)
        add_test(NAME ome_ek3_demo
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/ek3_demo.py"
                    $<TARGET_FILE:ome_server>)
        set_tests_properties(ome_ek3_demo PROPERTIES TIMEOUT 20)
        add_test(NAME ome_sr05_tcp
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/sr05_tcp.py"
                    $<TARGET_FILE:ome_server>)
        add_test(NAME ome_sr09_login_deadline
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/sr09_tcp.py"
                    $<TARGET_FILE:ome_server> login-deadline)
        add_test(NAME ome_sr09_rate_limit
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/sr09_tcp.py"
                    $<TARGET_FILE:ome_server> rate-limit)
        add_test(NAME ome_sr09_slow_subscriber
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/sr09_tcp.py"
                    $<TARGET_FILE:ome_server> slow-subscriber)
        add_executable(ome_wal_replay_evidence tests/wal_replay_evidence.cpp)
        target_link_libraries(ome_wal_replay_evidence PRIVATE ome_core)
        add_executable(ome_server_pause_before_wal src/main.cpp tests/pause_before_wal_append.cpp)
        target_link_libraries(ome_server_pause_before_wal PRIVATE ome_gateway)
        target_link_options(ome_server_pause_before_wal PRIVATE -Wl,--wrap=write)
        add_test(NAME ome_sr07_crash_replay
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/sr07_recovery.py"
                    $<TARGET_FILE:ome_server> $<TARGET_FILE:ome_wal_replay_evidence>
                    $<TARGET_FILE:ome_server_pause_before_wal> 100)
        set_tests_properties(ome_sr07_crash_replay PROPERTIES TIMEOUT 90)

        set_tests_properties(ome_tcp_smoke ome_sr05_tcp ome_sr09_login_deadline
                             ome_sr09_rate_limit ome_sr09_slow_subscriber
                             PROPERTIES TIMEOUT 20 LABELS tcp-security)
    endif()
endif()
