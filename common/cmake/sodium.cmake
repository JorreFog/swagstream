# libsodium: system package (pkg-config) on desktop Linux, otherwise built from the vendored submodule
# third_party/libsodium (ISC licence, tag 1.0.22). Produces target swag_sodium.
option(SWAG_SYSTEM_SODIUM "Use the system libsodium if available" ON)

if(SWAG_SYSTEM_SODIUM AND NOT ANDROID)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(SODIUM QUIET IMPORTED_TARGET libsodium>=1.0.19)
    endif()
endif()

if(SODIUM_FOUND)
    add_library(swag_sodium INTERFACE)
    target_link_libraries(swag_sodium INTERFACE PkgConfig::SODIUM)
    message(STATUS "swagcommon: system libsodium ${SODIUM_VERSION}")
    return()
endif()

set(_sod ${CMAKE_CURRENT_LIST_DIR}/../third_party/libsodium)
if(NOT EXISTS ${_sod}/src/libsodium/include/sodium.h)
    message(FATAL_ERROR "libsodium submodule missing: run `git submodule update --init common/third_party/libsodium`")
endif()
message(STATUS "swagcommon: building vendored libsodium")
file(GLOB_RECURSE _sod_src CONFIGURE_DEPENDS ${_sod}/src/libsodium/*.c)
set(_gen ${CMAKE_CURRENT_BINARY_DIR}/sodium_gen)
configure_file(${_sod}/builds/msvc/version.h ${_gen}/sodium/version.h COPYONLY)
configure_file(${_sod}/src/libsodium/include/sodium/export.h ${_gen}/sodium/export.h COPYONLY)
add_library(swag_sodium STATIC ${_sod_src})
set_target_properties(swag_sodium PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
target_include_directories(swag_sodium BEFORE PUBLIC ${_gen} ${_sod}/src/libsodium/include)
target_include_directories(swag_sodium PRIVATE ${_gen}/sodium ${_sod}/src/libsodium/include/sodium)
target_compile_definitions(swag_sodium PUBLIC SODIUM_STATIC=1)
target_compile_definitions(swag_sodium PRIVATE
    CONFIGURED=1 _GNU_SOURCE=1 NATIVE_LITTLE_ENDIAN=1
    HAVE_ATOMIC_OPS=1 HAVE_C11_MEMORY_FENCES=1 HAVE_GCC_MEMORY_FENCES=1 HAVE_INLINE_ASM=1
    HAVE_INTTYPES_H=1 HAVE_STDINT_H=1 HAVE_TI_MODE=1
    ASM_HIDE_SYMBOL=.hidden TLS=_Thread_local
    HAVE_CLOCK_GETTIME=1 HAVE_GETPID=1 HAVE_MADVISE=1 HAVE_MLOCK=1 HAVE_MMAP=1 HAVE_MPROTECT=1
    HAVE_NANOSLEEP=1 HAVE_POSIX_MEMALIGN=1 HAVE_PTHREAD=1 HAVE_RAISE=1 HAVE_SYSCONF=1
    HAVE_SYS_AUXV_H=1 HAVE_GETAUXVAL=1 HAVE_SYS_MMAN_H=1 HAVE_SYS_PARAM_H=1 HAVE_SYS_RANDOM_H=1
    HAVE_LINUX_COMPATIBLE_GETRANDOM=1 HAVE_WEAK_SYMBOLS=1)
target_compile_options(swag_sodium PRIVATE -fno-strict-aliasing -fno-strict-overflow -fwrapv
    -flax-vector-conversions -w)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
    target_compile_definitions(swag_sodium PRIVATE HAVE_ARMCRYPTO=1)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    target_compile_definitions(swag_sodium PRIVATE HAVE_CPUID=1 HAVE_MMINTRIN_H=1 HAVE_EMMINTRIN_H=1
        HAVE_PMMINTRIN_H=1 HAVE_TMMINTRIN_H=1 HAVE_SMMINTRIN_H=1 HAVE_AVXINTRIN_H=1 HAVE_AVX2INTRIN_H=1
        HAVE_AVX512FINTRIN_H=1 HAVE_WMMINTRIN_H=1 HAVE_RDRAND=1)
endif()
