# Compiles the 34 Vulkan 3D compute shaders at build time from src/GPU3D_Compute_shaders.h
# and src/frontend/qt_sdl/Vulkan3DResolve.comp into ${VULKAN_SHADER_DIR}/Vulkan3DShaders.h
# (kVulkan3DShaders[34]).
#
# Expected to be included from Vulkan3D.cmake after VulkanPresenter.cmake has defined
# VULKAN_GLSL_COMPILER, VULKAN_GLSL_COMPILER_NAME and VULKAN_SHADER_DIR.

include_guard(GLOBAL)

if (NOT VULKAN_GLSL_COMPILER)
    message(FATAL_ERROR "Vulkan3DShaders.cmake requires VULKAN_GLSL_COMPILER (include VulkanPresenter.cmake first)")
endif()
if (NOT VULKAN_SHADER_DIR)
    message(FATAL_ERROR "Vulkan3DShaders.cmake requires VULKAN_SHADER_DIR (include VulkanPresenter.cmake first)")
endif()

if (NOT DEFINED VULKAN_GLSL_COMPILER_NAME OR NOT VULKAN_GLSL_COMPILER_NAME)
    get_filename_component(VULKAN_GLSL_COMPILER_NAME "${VULKAN_GLSL_COMPILER}" NAME_WE)
endif()

# Target SPIR-V 1.5 (Vulkan 1.2) so compute modules use LocalSize instead of LocalSizeId
# and stay compatible with Vulkan 1.3 drivers/devices without maintenance4 enabled.
if (VULKAN_GLSL_COMPILER_NAME STREQUAL "glslc")
    set(VULKAN_3D_GLSL_FLAGS --target-env=vulkan1.2 --target-spv=spv1.5 -O -Werror)
else()
    set(VULKAN_3D_GLSL_FLAGS -V --target-env vulkan1.2 --target-env spirv1.5)
endif()

set(_VK3D_HELPER_DIR "${CMAKE_CURRENT_LIST_DIR}")
get_filename_component(_VK3D_SHADERS_SOURCE "${_VK3D_HELPER_DIR}/../../GPU3D_Compute_shaders.h" ABSOLUTE)
set(_VK3D_GEN_SCRIPT "${_VK3D_HELPER_DIR}/GenerateVulkan3DShader.cmake")
set(_VK3D_EMBED_SCRIPT "${_VK3D_HELPER_DIR}/EmbedVulkan3DShaders.cmake")
set(_VK3D_LIST_FILE "${CMAKE_CURRENT_LIST_FILE}")

# Base 1x (256x192) parameters; specialization constant id 0 (uint ScaleFactor,
# valid 1, 2, 4 or 8, default 1) scales ScreenWidth/ScreenHeight by Scale, and
# id 1 (uint MaxWorkTilesOverride, default 0 -> 12288*Scale^2) overrides tile
# work capacity while keeping TileSize=8 and CoarseTileCountY=4 fixed.
set(_VK3D_SCREEN_WIDTH 256)
set(_VK3D_SCREEN_HEIGHT 192)
set(_VK3D_TILE_SIZE 8)
set(_VK3D_COARSE_TILE_COUNT_Y 4)
set(_VK3D_COARSE_TILE_AREA 32)
set(_VK3D_MAX_WORK_TILES 12288)
set(_VK3D_CLEAR_COARSE_BIN_MASK_LOCAL_SIZE 64)

set(VULKAN_3D_SHADER_WORK_DIR "${VULKAN_SHADER_DIR}/3d")
file(MAKE_DIRECTORY "${VULKAN_SHADER_DIR}")
file(MAKE_DIRECTORY "${VULKAN_3D_SHADER_WORK_DIR}")

# Exact 33-variant order matching ComputeRenderer3D::ShaderCompileStep (indices 0..32),
# followed by index 33 (scaled-to-native alpha-aware resolve from Vulkan3DResolve.comp).
# Format: "<stem>|<StageSymbol>|<CommaSeparatedDefines>"
set(_VK3D_SHADER_SPECS
    "00_InterpSpans_ZBuffer|InterpSpans|InterpSpans,ZBuffer"
    "01_InterpSpans_WBuffer|InterpSpans|InterpSpans,WBuffer"
    "02_BinCombined|BinCombined|BinCombined"
    "03_DepthBlend_ZBuffer|DepthBlend|DepthBlend,ZBuffer"
    "04_DepthBlend_WBuffer|DepthBlend|DepthBlend,WBuffer"
    "05_Rasterise_NoTexture_ZBuffer|Rasterise|Rasterise,ZBuffer,NoTexture"
    "06_Rasterise_NoTexture_WBuffer|Rasterise|Rasterise,WBuffer,NoTexture"
    "07_Rasterise_NoTexture_Toon_ZBuffer|Rasterise|Rasterise,ZBuffer,NoTexture,Toon"
    "08_Rasterise_NoTexture_Toon_WBuffer|Rasterise|Rasterise,WBuffer,NoTexture,Toon"
    "09_Rasterise_NoTexture_Highlight_ZBuffer|Rasterise|Rasterise,ZBuffer,NoTexture,Highlight"
    "10_Rasterise_NoTexture_Highlight_WBuffer|Rasterise|Rasterise,WBuffer,NoTexture,Highlight"
    "11_Rasterise_UseTexture_Decal_ZBuffer|Rasterise|Rasterise,ZBuffer,UseTexture,Decal"
    "12_Rasterise_UseTexture_Decal_WBuffer|Rasterise|Rasterise,WBuffer,UseTexture,Decal"
    "13_Rasterise_UseTexture_Modulate_ZBuffer|Rasterise|Rasterise,ZBuffer,UseTexture,Modulate"
    "14_Rasterise_UseTexture_Modulate_WBuffer|Rasterise|Rasterise,WBuffer,UseTexture,Modulate"
    "15_Rasterise_UseTexture_Toon_ZBuffer|Rasterise|Rasterise,ZBuffer,UseTexture,Toon"
    "16_Rasterise_UseTexture_Toon_WBuffer|Rasterise|Rasterise,WBuffer,UseTexture,Toon"
    "17_Rasterise_UseTexture_Highlight_ZBuffer|Rasterise|Rasterise,ZBuffer,UseTexture,Highlight"
    "18_Rasterise_UseTexture_Highlight_WBuffer|Rasterise|Rasterise,WBuffer,UseTexture,Highlight"
    "19_Rasterise_ShadowMask_ZBuffer|Rasterise|Rasterise,ZBuffer,ShadowMask"
    "20_Rasterise_ShadowMask_WBuffer|Rasterise|Rasterise,WBuffer,ShadowMask"
    "21_ClearCoarseBinMask|ClearCoarseBinMask|ClearCoarseBinMask"
    "22_ClearIndirectWorkCount|ClearIndirectWorkCount|ClearIndirectWorkCount"
    "23_CalcOffsets|CalcOffsets|CalculateWorkOffsets"
    "24_SortWork|SortWork|SortWork"
    "25_FinalPass|FinalPass|FinalPass"
    "26_FinalPass_EdgeMarking|FinalPass|FinalPass,EdgeMarking"
    "27_FinalPass_Fog|FinalPass|FinalPass,Fog"
    "28_FinalPass_EdgeMarking_Fog|FinalPass|FinalPass,EdgeMarking,Fog"
    "29_FinalPass_AntiAliasing|FinalPass|FinalPass,AntiAliasing"
    "30_FinalPass_AntiAliasing_EdgeMarking|FinalPass|FinalPass,AntiAliasing,EdgeMarking"
    "31_FinalPass_AntiAliasing_Fog|FinalPass|FinalPass,AntiAliasing,Fog"
    "32_FinalPass_AntiAliasing_EdgeMarking_Fog|FinalPass|FinalPass,AntiAliasing,EdgeMarking,Fog"
)

set(VULKAN_3D_SPV_FILES "")
set(_VK3D_MANIFEST_LIST "")

foreach (_SPEC ${_VK3D_SHADER_SPECS})
    string(REPLACE "|" ";" _PARTS "${_SPEC}")
    list(GET _PARTS 0 _STEM)
    list(GET _PARTS 1 _STAGE)
    list(GET _PARTS 2 _DEFINES)

    set(_COMP_FILE "${VULKAN_3D_SHADER_WORK_DIR}/${_STEM}.comp")
    set(_SPV_FILE "${VULKAN_3D_SHADER_WORK_DIR}/${_STEM}.spv")

    add_custom_command(
        OUTPUT "${_SPV_FILE}"
        BYPRODUCTS "${_COMP_FILE}"
        COMMAND "${CMAKE_COMMAND}"
            "-DINPUT=${_VK3D_SHADERS_SOURCE}"
            "-DOUTPUT=${_COMP_FILE}"
            "-DSTAGE=${_STAGE}"
            "-DDEFINES=${_DEFINES}"
            "-DSCREEN_WIDTH=${_VK3D_SCREEN_WIDTH}"
            "-DSCREEN_HEIGHT=${_VK3D_SCREEN_HEIGHT}"
            "-DMAX_WORK_TILES=${_VK3D_MAX_WORK_TILES}"
            "-DTILE_SIZE=${_VK3D_TILE_SIZE}"
            "-DCOARSE_TILE_COUNT_Y=${_VK3D_COARSE_TILE_COUNT_Y}"
            "-DCOARSE_TILE_AREA=${_VK3D_COARSE_TILE_AREA}"
            "-DCLEAR_COARSE_BIN_MASK_LOCAL_SIZE=${_VK3D_CLEAR_COARSE_BIN_MASK_LOCAL_SIZE}"
            -P "${_VK3D_GEN_SCRIPT}"
        COMMAND "${VULKAN_GLSL_COMPILER}" ${VULKAN_3D_GLSL_FLAGS} -o "${_SPV_FILE}" "${_COMP_FILE}"
        DEPENDS "${_VK3D_SHADERS_SOURCE}" "${_VK3D_GEN_SCRIPT}" "${_VK3D_LIST_FILE}"
        COMMENT "Compiling Vulkan 3D shader ${_STEM}"
        VERBATIM)

    list(APPEND VULKAN_3D_SPV_FILES "${_SPV_FILE}")
    list(APPEND _VK3D_MANIFEST_LIST "${_STEM}")
endforeach()

set(_VK3D_RESOLVE_STEM "33_ResolveFinal")
set(_VK3D_RESOLVE_SOURCE "${_VK3D_HELPER_DIR}/Vulkan3DResolve.comp")
set(_VK3D_RESOLVE_SPV "${VULKAN_3D_SHADER_WORK_DIR}/${_VK3D_RESOLVE_STEM}.spv")

add_custom_command(
    OUTPUT "${_VK3D_RESOLVE_SPV}"
    COMMAND "${VULKAN_GLSL_COMPILER}" ${VULKAN_3D_GLSL_FLAGS} -o "${_VK3D_RESOLVE_SPV}" "${_VK3D_RESOLVE_SOURCE}"
    DEPENDS "${_VK3D_RESOLVE_SOURCE}" "${_VK3D_LIST_FILE}"
    COMMENT "Compiling Vulkan 3D shader ${_VK3D_RESOLVE_STEM}"
    VERBATIM)

list(APPEND VULKAN_3D_SPV_FILES "${_VK3D_RESOLVE_SPV}")
list(APPEND _VK3D_MANIFEST_LIST "${_VK3D_RESOLVE_STEM}")

string(REPLACE ";" "," _VK3D_MANIFEST "${_VK3D_MANIFEST_LIST}")
set(VULKAN_3D_SHADERS_HEADER "${VULKAN_SHADER_DIR}/Vulkan3DShaders.h")

add_custom_command(
    OUTPUT "${VULKAN_3D_SHADERS_HEADER}"
    COMMAND "${CMAKE_COMMAND}"
        "-DSPV_DIR=${VULKAN_3D_SHADER_WORK_DIR}"
        "-DOUTPUT=${VULKAN_3D_SHADERS_HEADER}"
        "-DMANIFEST=${_VK3D_MANIFEST}"
        -P "${_VK3D_EMBED_SCRIPT}"
    DEPENDS ${VULKAN_3D_SPV_FILES} "${_VK3D_EMBED_SCRIPT}" "${_VK3D_LIST_FILE}"
    COMMENT "Generating Vulkan3DShaders.h"
    VERBATIM)

set_source_files_properties("${VULKAN_3D_SHADERS_HEADER}" PROPERTIES SKIP_AUTOGEN ON GENERATED TRUE)

add_custom_target(melonDS_vulkan_3d_shaders DEPENDS "${VULKAN_3D_SHADERS_HEADER}")

if (TARGET melonDS)
    target_sources(melonDS PRIVATE "${VULKAN_3D_SHADERS_HEADER}")
    add_dependencies(melonDS melonDS_vulkan_3d_shaders)
endif()
