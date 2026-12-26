# Included only by the Vulkan frontend, with or without the OpenGL renderer.
include("${CMAKE_CURRENT_LIST_DIR}/Vulkan3DShaders.cmake")
target_sources(melonDS PRIVATE Vulkan3D.cpp Vulkan3D.h Vulkan3DSpan.h)
