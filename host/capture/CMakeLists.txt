# swag_capture: KMS scan-out capture (unprivileged part) + swag-kms-helper (the one privileged binary).
add_library(swag_kms_common STATIC kms_common.c)
target_include_directories(swag_kms_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(swag_kms_common PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 11)
target_link_libraries(swag_kms_common PUBLIC m)

add_library(swag_capture STATIC kms_capture.cpp)
target_include_directories(swag_capture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(swag_capture PRIVATE swag_kms_common)
target_compile_features(swag_capture PUBLIC cxx_std_20)

# Privileged helper: statically linked libc-only C, no libdrm, so it is tiny and safe under AT_SECURE.
add_executable(swag-kms-helper swag_kms_helper.c)
target_link_libraries(swag-kms-helper PRIVATE swag_kms_common)
target_compile_options(swag-kms-helper PRIVATE -O2 -Wall -Wextra -fstack-protector-strong -D_FORTIFY_SOURCE=2)
target_link_options(swag-kms-helper PRIVATE -Wl,-z,relro,-z,now -pie)

add_executable(swag-kmsprobe swag_kmsprobe.c)
target_link_libraries(swag-kmsprobe PRIVATE swag_kms_common)

add_executable(swag-vblankprobe swag_vblankprobe.c)
target_link_libraries(swag-vblankprobe PRIVATE swag_kms_common pthread)
