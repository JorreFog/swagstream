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

add_library(swag_encode STATIC nvenc_encoder.cpp video_pipeline.cpp)
target_include_directories(swag_encode PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/nv-codec-headers/include)
find_package(Threads REQUIRED)
target_link_libraries(swag_encode PUBLIC swag_gpu swag_capture Threads::Threads ${CMAKE_DL_LIBS})
target_compile_features(swag_encode PUBLIC cxx_std_20)

add_executable(swag-capbench swag_capbench.cpp)
target_link_libraries(swag-capbench PRIVATE swag_encode)
