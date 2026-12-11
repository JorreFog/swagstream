# swagstream Android native build (owner: android-app).
# Builds libswagclient.so = JNI glue (jni/) + shared core (../../../../../common, owner host-session-net)
# + video path (video/, owner android-video). common/ and video/ are optional so the skeleton builds
# before they exist; each one is picked up automatically when its CMakeLists.txt appears.
cmake_minimum_required(VERSION 3.22.1)
project(swagclient C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

get_filename_component(SWAG_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)

# ---- shared core library (common/) ----
set(SWAG_COMMON_TARGET "swagcommon" CACHE STRING "CMake target name of the common/ library")
if(EXISTS "${SWAG_ROOT}/common/CMakeLists.txt")
    set(SWAG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${SWAG_ROOT}/common" "${CMAKE_BINARY_DIR}/common")
endif()

# ---- video path (android-video) ----
# Contract (BOARD 2026-12-11): public header video/swag_video.h; sources = every *.c/*.cpp under video/
# except video/testapp/. If android-video adds its own video/CMakeLists.txt defining `swagvideo`, that wins.
set(SWAG_VIDEO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/video")
if(EXISTS "${SWAG_VIDEO_DIR}/CMakeLists.txt")
    add_subdirectory(video)
elseif(EXISTS "${SWAG_VIDEO_DIR}/swag_video.h")
    file(GLOB_RECURSE SWAG_VIDEO_SOURCES CONFIGURE_DEPENDS "${SWAG_VIDEO_DIR}/*.c" "${SWAG_VIDEO_DIR}/*.cpp")
    list(FILTER SWAG_VIDEO_SOURCES EXCLUDE REGEX "/video/testapp/")
    if(SWAG_VIDEO_SOURCES)
        add_library(swagvideo STATIC ${SWAG_VIDEO_SOURCES})
    else()
        add_library(swagvideo INTERFACE)
    endif()
    if(SWAG_VIDEO_SOURCES)
        target_include_directories(swagvideo PUBLIC "${SWAG_VIDEO_DIR}")
        target_link_libraries(swagvideo PUBLIC mediandk android log EGL GLESv3)
    else()
        target_include_directories(swagvideo INTERFACE "${SWAG_VIDEO_DIR}")
    endif()
endif()

find_package(oboe REQUIRED CONFIG)

# ---- Opus (git submodule android/third_party/opus, BSD) ----
set(SWAG_OPUS_DIR "${SWAG_ROOT}/android/third_party/opus")
if(EXISTS "${SWAG_OPUS_DIR}/CMakeLists.txt")
    set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
    set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
    set(OPUS_DRED OFF CACHE BOOL "" FORCE)
    set(OPUS_OSCE OFF CACHE BOOL "" FORCE)
    add_subdirectory("${SWAG_OPUS_DIR}" "${CMAKE_BINARY_DIR}/opus" EXCLUDE_FROM_ALL)
endif()

file(GLOB SWAG_JNI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/jni/*.cpp")
if(NOT TARGET opus)
    list(FILTER SWAG_JNI_SOURCES EXCLUDE REGEX "/audio_out.cpp$")
endif()
add_library(swagclient SHARED ${SWAG_JNI_SOURCES})
target_include_directories(swagclient PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/jni")
target_compile_options(swagclient PRIVATE -Wall -Wextra -O2)
target_link_libraries(swagclient PRIVATE android log oboe::oboe)

if(TARGET opus)
    target_link_libraries(swagclient PRIVATE opus)
    target_compile_definitions(swagclient PRIVATE SWAG_HAVE_OPUS=1)
endif()
if(TARGET ${SWAG_COMMON_TARGET})
    target_link_libraries(swagclient PRIVATE ${SWAG_COMMON_TARGET})
    target_compile_definitions(swagclient PRIVATE SWAG_HAVE_COMMON=1)
endif()
if(TARGET swagvideo)
    target_link_libraries(swagclient PRIVATE swagvideo)
    target_compile_definitions(swagclient PRIVATE SWAG_HAVE_VIDEO=1)
endif()
