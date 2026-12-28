# Adds the Vulkan presenter to the melonDS target. Included if ENABLE_VULKAN is set.
#
# This deliberately doesn't use find_package(Vulkan), because that wants the import
# library of the Vulkan loader. melonDS opens the loader at runtime instead, so only the
# headers and a GLSL compiler are needed to build, and it still starts without Vulkan.

find_path(VULKAN_HEADERS_INCLUDE_DIR vulkan/vulkan.h
    HINTS "$ENV{VULKAN_SDK}/Include" "$ENV{VULKAN_SDK}/include"
    DOC "Directory containing vulkan/vulkan.h")
find_program(VULKAN_GLSL_COMPILER
    NAMES glslc glslangValidator glslang
    HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin"
    DOC "GLSL to SPIR-V compiler, either glslc or glslangValidator")

if (NOT VULKAN_HEADERS_INCLUDE_DIR OR NOT VULKAN_GLSL_COMPILER)
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(VULKAN_PACKAGE_HINT "On Debian or Ubuntu, install libvulkan-dev and either glslc or glslang-tools. ")
    else()
        set(VULKAN_PACKAGE_HINT "On MSYS2, install <prefix>-vulkan-headers and <prefix>-shaderc (or <prefix>-glslang). ")
    endif()
    message(FATAL_ERROR
        "ENABLE_VULKAN needs the Vulkan headers and either glslc or glslangValidator.\n"
        "Headers: ${VULKAN_HEADERS_INCLUDE_DIR}\nCompiler: ${VULKAN_GLSL_COMPILER}\n"
        "${VULKAN_PACKAGE_HINT}"
        "Otherwise, install the Vulkan SDK and set the VULKAN_SDK environment variable, or set "
        "VULKAN_HEADERS_INCLUDE_DIR and VULKAN_GLSL_COMPILER directly.")
endif()

message(STATUS "Vulkan headers: ${VULKAN_HEADERS_INCLUDE_DIR}, GLSL compiler: ${VULKAN_GLSL_COMPILER}")

get_filename_component(VULKAN_GLSL_COMPILER_NAME "${VULKAN_GLSL_COMPILER}" NAME_WE)
if (VULKAN_GLSL_COMPILER_NAME STREQUAL "glslc")
    set(VULKAN_GLSL_FLAGS --target-env=vulkan1.3 -O -Werror)
else()
    set(VULKAN_GLSL_FLAGS -V --target-env vulkan1.3)
endif()

set(VULKAN_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/vulkan_shaders")
file(MAKE_DIRECTORY "${VULKAN_SHADER_DIR}")

# VulkanPresenter.vert -> VulkanPresenter_vert.h, containing kVulkanPresenterVert
foreach (STAGE Vert Frag)
    string(TOLOWER "${STAGE}" EXTENSION)
    set(SHADER_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/VulkanPresenter.${EXTENSION}")
    set(SHADER_SPIRV "${VULKAN_SHADER_DIR}/VulkanPresenter.${EXTENSION}.spv")
    set(SHADER_HEADER "${VULKAN_SHADER_DIR}/VulkanPresenter_${EXTENSION}.h")

    add_custom_command(
        OUTPUT "${SHADER_HEADER}"
        BYPRODUCTS "${SHADER_SPIRV}"
        COMMAND "${VULKAN_GLSL_COMPILER}" ${VULKAN_GLSL_FLAGS} -o "${SHADER_SPIRV}" "${SHADER_SOURCE}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT=${SHADER_SPIRV}" "-DOUTPUT=${SHADER_HEADER}"
            "-DNAME=kVulkanPresenter${STAGE}" -P "${CMAKE_CURRENT_SOURCE_DIR}/EmbedSpirv.cmake"
        DEPENDS "${SHADER_SOURCE}" "${CMAKE_CURRENT_SOURCE_DIR}/EmbedSpirv.cmake"
        COMMENT "Compiling Vulkan shader VulkanPresenter.${EXTENSION}"
        VERBATIM)

    set_source_files_properties("${SHADER_HEADER}" PROPERTIES SKIP_AUTOGEN ON)
    target_sources(melonDS PRIVATE "${SHADER_HEADER}")
endforeach()

target_sources(melonDS PRIVATE
    DuplicateFramePolicy.h
    VulkanDeviceView.h
    VulkanPresenter.cpp
    VulkanPresenter.h
    ScreenPanelVulkan.cpp
)
target_include_directories(melonDS PRIVATE "${VULKAN_SHADER_DIR}")
target_compile_definitions(melonDS PRIVATE VULKAN_ENABLED)

if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ENABLE_WAYLAND)
    target_link_libraries(melonDS PRIVATE Wayland::Client)
endif()

# With MSYS2, the headers are in the compiler's default include directory. Passing that one
# explicitly breaks the C++ standard library's #include_next.
if (NOT VULKAN_HEADERS_INCLUDE_DIR IN_LIST CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES)
    target_include_directories(melonDS SYSTEM PRIVATE "${VULKAN_HEADERS_INCLUDE_DIR}")
endif()

# Renderers which share the presenter's device through VulkanDeviceView.h. They can use the
# variables set above.
include("${CMAKE_CURRENT_LIST_DIR}/Vulkan2D.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/Vulkan3D.cmake")
