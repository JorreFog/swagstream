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
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/video/CMakeLists.txt")
    add_subdirectory(video)
endif()

find_package(oboe REQUIRED CONFIG)

file(GLOB SWAG_JNI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/jni/*.cpp")
add_library(swagclient SHARED ${SWAG_JNI_SOURCES})
target_include_directories(swagclient PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/jni")
target_compile_options(swagclient PRIVATE -Wall -Wextra -O2)
target_link_libraries(swagclient PRIVATE android log oboe::oboe)

if(TARGET ${SWAG_COMMON_TARGET})
    target_link_libraries(swagclient PRIVATE ${SWAG_COMMON_TARGET})
    target_compile_definitions(swagclient PRIVATE SWAG_HAVE_COMMON=1)
endif()
if(TARGET swagvideo)
    target_link_libraries(swagclient PRIVATE swagvideo)
    target_compile_definitions(swagclient PRIVATE SWAG_HAVE_VIDEO=1)
endif()
