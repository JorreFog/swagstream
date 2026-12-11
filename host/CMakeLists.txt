# Host side. capture/gpu/encode belong to host-capture-encode; net/session/input/audio/main to host-session-net.
option(SWAG_WITH_ENCODE "Build the KMS/NVENC video pipeline (needs Vulkan + glslc)" ON)
find_package(Vulkan QUIET)
find_program(GLSLC glslc)
if(SWAG_WITH_ENCODE AND Vulkan_FOUND AND GLSLC AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/encode/CMakeLists.txt)
    add_subdirectory(capture)
    add_subdirectory(gpu)
    add_subdirectory(encode)
    set(SWAG_HAVE_ENCODE ON)
    message(STATUS "swagstream: video pipeline (KMS + NVENC) enabled")
else()
    set(SWAG_HAVE_ENCODE OFF)
    message(STATUS "swagstream: video pipeline disabled (synthetic source only)")
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(OPUS REQUIRED IMPORTED_TARGET opus)

add_library(swag_hostcore STATIC
    net/udp_linux.cpp
    session/store.cpp
    session/source.cpp
    session/hevc_sei.cpp
    session/session.cpp
    session/server.cpp
    input/uinput.cpp
    audio/audio_capture.cpp)
target_include_directories(swag_hostcore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(swag_hostcore PUBLIC swagcommon PkgConfig::PIPEWIRE PkgConfig::OPUS)
target_compile_options(swag_hostcore PRIVATE -Wall -Wextra -O2)
if(SWAG_HAVE_ENCODE)
    target_link_libraries(swag_hostcore PUBLIC swag_encode)
    target_compile_definitions(swag_hostcore PRIVATE SWAG_HAVE_ENCODE=1)
endif()

add_executable(swagstreamd main/swagstreamd.cpp)
target_link_libraries(swagstreamd PRIVATE swag_hostcore)

add_executable(swag-recv main/swag_recv.cpp)
target_link_libraries(swag-recv PRIVATE swag_hostcore)

add_executable(swag-netem main/swag_netem.cpp)
target_link_libraries(swag-netem PRIVATE swagcommon)
add_executable(test_kwin_json tests/test_kwin_json.cpp)
add_test(NAME kwin_json COMMAND test_kwin_json)
find_package(Threads REQUIRED)
find_package(SDL3 CONFIG QUIET)
find_package(Vulkan QUIET)
if(SDL3_FOUND AND Vulkan_FOUND)
  add_executable(swag-marker tools/marker/swag_marker.cpp)
  target_link_libraries(swag-marker PRIVATE SDL3::SDL3 Vulkan::Vulkan Threads::Threads)
else()
  message(STATUS "swag-marker: needs SDL3 + Vulkan (skipped)")
endif()
add_executable(cc_replay tools/cc_replay.cpp)
target_link_libraries(cc_replay PRIVATE swagcommon)

if(SWAG_BUILD_TESTS)
    add_executable(test_hevc_sei tests/test_hevc_sei.cpp)
    target_link_libraries(test_hevc_sei PRIVATE swag_hostcore)
    add_test(NAME hevc_sei COMMAND test_hevc_sei)
    add_test(NAME e2e_loopback COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e_loopback.sh
             $<TARGET_FILE:swagstreamd> $<TARGET_FILE:swag-recv> $<TARGET_FILE:swag-netem>)
    # CC regression on the recorded Odin Wi-Fi trace (docs/results/data/cc): the 2026-12-11 collapse had p50 ~10.
    add_test(NAME cc_replay_wifi_sdr
             COMMAND sh -c "gzip -dc '${PROJECT_SOURCE_DIR}/docs/results/data/cc/wifi-1211-sdr.csv.gz' | '$<TARGET_FILE:cc_replay>' - --drift-ppm 64 --min-target-p50 80")
    # Recovery after a Wi-Fi pause (closed-loop Odin run with the 2026-12-11 CC: 7.9 s below half rate before the
    # episode floor + fast recovery, 0.5 s after).
    add_test(NAME cc_replay_wifi_gap_recovery
             COMMAND sh -c "gzip -dc '${PROJECT_SOURCE_DIR}/docs/results/data/cc/wifi-1211-closed-phase-on.csv.gz' | '$<TARGET_FILE:cc_replay>' - --drift-ppm 64 --min-target-p50 110 --max-below-half 2")
endif()
