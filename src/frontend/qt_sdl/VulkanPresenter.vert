#version 450

// Must match PushConstants in VulkanPresenter.cpp
layout(push_constant, std430) uniform PushConstants
{
    vec4 uMatrix;       // m[0], m[1], m[2], m[3]
    vec2 uTranslation;  // m[4], m[5]
    vec2 uSourceSize;   // in source pixels
    vec2 uOutputScale;  // 2 / output size in physical pixels
    uint uLinear;
};

layout(location = 0) out vec2 fTexcoord;

void main()
{
    // triangle strip: top left, top right, bottom left, bottom right
    vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    vec2 source = corner * uSourceSize;
    vec2 pos = source.x * uMatrix.xy + source.y * uMatrix.zw + uTranslation;

    // Vulkan clip space has y pointing down, same as the output
    gl_Position = vec4(pos * uOutputScale - 1.0, 0.0, 1.0);
    fTexcoord = corner;
}
