cmake_minimum_required(VERSION 3.20)

project(order_matching_engine VERSION 0.1.0 LANGUAGES CXX)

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
    src/mock_engine.cpp
    src/pipeline.cpp
    src/protocol.cpp
    src/security_log.cpp
    src/wal.cpp
)
target_include_directories(ome_core PUBLIC include)
target_link_libraries(ome_core PUBLIC Threads::Threads PRIVATE OpenSSL::Crypto)

add_executable(ome_server src/main.cpp src/gateway.cpp)
target_include_directories(ome_server SYSTEM PRIVATE "${asio_SOURCE_DIR}/include")
target_compile_definitions(ome_server PRIVATE ASIO_STANDALONE)
target_link_libraries(ome_server PRIVATE ome_core)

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
    add_executable(ome_tests tests/core_tests.cpp)
    target_link_libraries(ome_tests PRIVATE ome_core GTest::gtest_main)
    include(GoogleTest)
    gtest_discover_tests(ome_tests)

    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME ome_tcp_smoke
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/tcp_smoke.py"
                    $<TARGET_FILE:ome_server>)
        set_tests_properties(ome_tcp_smoke PROPERTIES TIMEOUT 20)
    endif()
endif()
