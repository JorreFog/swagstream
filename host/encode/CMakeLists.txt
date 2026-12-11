# swag_encode: NVENC (SDK headers vendored, libnvidia-encode loaded at runtime) + VideoPipeline + swag-capbench.
# Standalone build of the capture/encode stack:  cmake -S host/encode -B build/cap && cmake --build build/cap
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  cmake_minimum_required(VERSION 3.20)
  project(swag_capture_encode C CXX)
  if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
  endif()
  add_subdirectory(../capture capture)
  add_subdirectory(../gpu gpu)
endif()
