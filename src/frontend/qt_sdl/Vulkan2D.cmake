# DS pixel compositor with a specialization constant for the display scale.
# Target SPIR-V 1.5 to avoid a maintenance4 dependency for the shader's
# fixed 64-thread workgroup on Vulkan 1.3.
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
target_sources(melonDS PRIVATE Vulkan2D.cpp Vulkan2D.h Vulkan2DChanges.h Vulkan2DState.h "${VULKAN_2D_HEADER}")

# The offscreen regression executable creates its own device. Only this
# opt-in target needs the Vulkan import library or the dummy platform.
option(ENABLE_VULKAN_2D_TESTS "Build the offscreen native Vulkan renderer checks" OFF)
if (ENABLE_VULKAN_2D_TESTS)
    find_package(Vulkan REQUIRED)
    set(_VK_TEST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/vulkan-2d-test")
    add_executable(vulkan-2d-test EXCLUDE_FROM_ALL
        "${_VK_TEST_DIR}/Test.cpp" "${_VK_TEST_DIR}/Scene3D.cpp" "${_VK_TEST_DIR}/Platform.cpp"
        Vulkan2D.cpp Vulkan3D.cpp "${VULKAN_2D_HEADER}")
    set_target_properties(vulkan-2d-test PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    target_include_directories(vulkan-2d-test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${VULKAN_SHADER_DIR}")
    target_link_libraries(vulkan-2d-test PRIVATE core Vulkan::Vulkan)
    add_dependencies(vulkan-2d-test melonDS_vulkan_3d_shaders)
endif()
