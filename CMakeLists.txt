# swagstream: host build (common/ + host/). The Android client builds common/ through android/.
#   git submodule update --init common/third_party/libsodium
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build
#   ctest --test-dir build      (common unit tests + loopback)
cmake_minimum_required(VERSION 3.22)
project(swagstream C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
enable_testing()
add_subdirectory(common)
add_subdirectory(host)
