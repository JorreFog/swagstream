# swag-fakehost: a minimal protocol host that runs ON the Android device (127.0.0.1) and streams an Annex-B
# HEVC clip through common/ (pairing, handshake, STREAM_CONFIG, packetiser+FEC, AEAD, clock pong, input count).
# For client integration tests without the PC host / network. Build: ./build.sh  (owner: android-app)
cmake_minimum_required(VERSION 3.22)
project(swag_fakehost CXX C)
set(CMAKE_CXX_STANDARD 20)
set(SWAG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../../common ${CMAKE_BINARY_DIR}/common)
add_executable(swag-fakehost fakehost.cpp)
target_link_libraries(swag-fakehost PRIVATE swagcommon)
