# Native DS pixel compositor. Target SPIR-V 1.5 to avoid a maintenance4
# dependency for the shader's fixed 64-thread workgroup on Vulkan 1.3.
if (VULKAN_GLSL_COMPILER_NAME STREQUAL "glslc")
    set(VULKAN_2D_FLAGS --target-env=vulkan1.2 -O -Werror)
else()
    set(VULKAN_2D_FLAGS -V --target-env vulkan1.2)
endif()

set(VULKAN_2D_SPIRV "${VULKAN_SHADER_DIR}/Vulkan2D.comp.spv")
set(VULKAN_2D_HEADER "${VULKAN_SHADER_DIR}/Vulkan2D_comp.h")
add_custom_command(
    OUTPUT "${VULKAN_2D_HEADER}"
    BYPRODUCTS "${VULKAN_2D_SPIRV}"
    COMMAND "${VULKAN_GLSL_COMPILER}" ${VULKAN_2D_FLAGS} -o "${VULKAN_2D_SPIRV}"
        "${CMAKE_CURRENT_SOURCE_DIR}/Vulkan2D.comp"
    COMMAND "${CMAKE_COMMAND}" "-DINPUT=${VULKAN_2D_SPIRV}" "-DOUTPUT=${VULKAN_2D_HEADER}"
        "-DNAME=kVulkan2DComp" -P "${CMAKE_CURRENT_SOURCE_DIR}/EmbedSpirv.cmake"
    DEPENDS Vulkan2D.comp Vulkan2DState.h EmbedSpirv.cmake
    COMMENT "Compiling Vulkan shader Vulkan2D.comp"
    VERBATIM)
set_source_files_properties("${VULKAN_2D_HEADER}" PROPERTIES SKIP_AUTOGEN ON)
target_sources(melonDS PRIVATE Vulkan2D.cpp Vulkan2D.h Vulkan2DState.h "${VULKAN_2D_HEADER}")
