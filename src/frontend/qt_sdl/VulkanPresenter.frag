#version 450

// Must match PushConstants in VulkanPresenter.cpp
layout(push_constant, std430) uniform PushConstants
{
    vec4 uMatrix;
    vec2 uTranslation;
    vec2 uSourceSize;
    vec2 uOutputScale;
    uint uLinear;
};

layout(set = 0, binding = 0) uniform texture2D uTexture;
layout(set = 0, binding = 1) uniform sampler uNearestSampler;
layout(set = 0, binding = 2) uniform sampler uLinearSampler;

layout(location = 0) in vec2 fTexcoord;

layout(location = 0) out vec4 oColor;

void main()
{
    // The texture is premultiplied. Opaque layers are drawn without blending,
    // and alpha is never written to the output.
    if (uLinear != 0)
        oColor = textureLod(sampler2D(uTexture, uLinearSampler), fTexcoord, 0.0);
    else
        oColor = textureLod(sampler2D(uTexture, uNearestSampler), fTexcoord, 0.0);
}
