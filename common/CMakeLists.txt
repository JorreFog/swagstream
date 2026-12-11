# swagcommon: shared C++20 core (protocol, crypto, FEC, packetiser, clock sync, congestion control, input).
# Built by the host (top-level CMake) and by the Android NDK build (android/app/src/main/cpp/CMakeLists.txt).
cmake_minimum_required(VERSION 3.22)
project(swagcommon C CXX)

if(NOT CMAKE_CXX_STANDARD)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()

option(SWAG_BUILD_TESTS "Build swagcommon unit tests" ON)

include(${CMAKE_CURRENT_LIST_DIR}/cmake/sodium.cmake)

add_library(swag_cm256 STATIC third_party/cm256/cm256.cpp third_party/cm256/gf256.cpp)
target_include_directories(swag_cm256 PUBLIC third_party/cm256)
set_target_properties(swag_cm256 PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(swag_cm256 PRIVATE -O3 -w)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    # gf256 picks SSSE3/AVX2 code paths at compile time; the host is a Zen 4 / any x86-64-v3 CPU.
    target_compile_options(swag_cm256 PRIVATE -mssse3 -mavx2)
endif()

add_library(swagcommon STATIC
    src/protocol.cpp
    src/crypto.cpp
    src/fec.cpp
    src/video.cpp
    src/clock.cpp
    src/congestion.cpp
    src/input.cpp
    src/control.cpp
    src/client_session.cpp
    src/platform/posix_udp.cpp)
target_include_directories(swagcommon PUBLIC include)
target_link_libraries(swagcommon PUBLIC swag_sodium PRIVATE swag_cm256)
set_target_properties(swagcommon PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(swagcommon PRIVATE -Wall -Wextra -O2)
find_package(Threads REQUIRED)
target_link_libraries(swagcommon PUBLIC Threads::Threads)

if(SWAG_BUILD_TESTS)
    enable_testing()
    add_executable(swagcommon_tests tests/test_main.cpp tests/test_protocol.cpp tests/test_crypto.cpp
        tests/test_video.cpp tests/test_clock_cc.cpp tests/test_input.cpp tests/test_loopback.cpp)
    target_link_libraries(swagcommon_tests PRIVATE swagcommon)
    add_test(NAME swagcommon_tests COMMAND swagcommon_tests)
endif()
