# swag_gpu: Vulkan device + CUDA interop, dma-buf import cache, RGB->NV12/P010 compute pass, test pattern.
find_package(Vulkan REQUIRED)
find_program(GLSLC glslc REQUIRED)

set(SWAG_SPV_DIR ${CMAKE_CURRENT_BINARY_DIR}/spv)
file(MAKE_DIRECTORY ${SWAG_SPV_DIR})
function(swag_shader out src)
  add_custom_command(OUTPUT ${SWAG_SPV_DIR}/${out}.spv.inc
    COMMAND ${GLSLC} --target-env=vulkan1.2 -O -mfmt=num ${ARGN} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${src}
            -o ${SWAG_SPV_DIR}/${out}.spv.inc
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${src} VERBATIM)
endfunction()
swag_shader(csc csc.comp)
swag_shader(pattern8 pattern.comp)
swag_shader(pattern10 pattern.comp -DTEN_BIT)
swag_shader(burn burn.comp)

add_library(swag_gpu STATIC gpu_context.cpp gpu_pipeline.cpp cuda_api.cpp
  ${SWAG_SPV_DIR}/csc.spv.inc ${SWAG_SPV_DIR}/pattern8.spv.inc ${SWAG_SPV_DIR}/pattern10.spv.inc)
target_include_directories(swag_gpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/nv-codec-headers/include PRIVATE ${SWAG_SPV_DIR})
target_link_libraries(swag_gpu PUBLIC Vulkan::Vulkan swag_capture ${CMAKE_DL_LIBS})
target_compile_features(swag_gpu PUBLIC cxx_std_20)

add_executable(swag-gpuburn swag_gpuburn.cpp ${SWAG_SPV_DIR}/burn.spv.inc)
target_include_directories(swag-gpuburn PRIVATE ${SWAG_SPV_DIR})
target_link_libraries(swag-gpuburn PRIVATE Vulkan::Vulkan)
