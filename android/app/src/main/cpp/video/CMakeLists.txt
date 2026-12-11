# swagvideo: decode + present + telemetry core for the swagstream Android client (owner: android-video).
# Contract with android-app: STATIC target `swagvideo`, public include dir = include/. Needs API 33.
cmake_minimum_required(VERSION 3.22)
add_library(swagvideo STATIC
    swv_session.cpp
    swv_util.cpp
    swv_marker.cpp
    swv_frontbuffer.cpp
    swv_hdrtarget.cpp
)
target_include_directories(swagvideo PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(swagvideo PRIVATE cxx_std_20)
target_compile_options(swagvideo PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(swagvideo PUBLIC mediandk android nativewindow EGL GLESv3 log)
