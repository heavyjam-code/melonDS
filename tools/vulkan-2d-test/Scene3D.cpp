/*
    Copyright 2016-2026 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/

#include "GPU_Soft.h"
#include "NDS.h"
#include "Vulkan3D.h"
#include "VulkanDeviceView.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>

namespace
{
using namespace melonDS;

void Rectangle(GPU3D& gpu, u32 index, int x, int y, int width, int height,
               u32 rgb, u32 alpha, int depth, u32 mode = 0)
{
    auto& poly = gpu.PolygonRAM[index];
    poly = {};
    poly.NumVertices = 4;
    poly.FacingView = true;
    poly.VTop = 0;
    poly.VBottom = 2;
    poly.YTop = y;
    poly.YBottom = y + height;
    poly.XTop = x;
    poly.XBottom = x + width;
    poly.Attr = (alpha << 16) | ((index + 1) << 24) | (mode << 4);
    poly.Translucent = alpha > 0 && alpha < 31;
    for (u32 j = 0; j < 4; ++j)
    {
        auto& v = gpu.VertexRAM[index * 4 + j];
        v = {};
        poly.Vertices[j] = &v;
        v.FinalPosition[0] = x + (j >= 2 ? width : 0);
        v.FinalPosition[1] = y + (j == 1 || j == 2 ? height : 0);
        v.HiresPosition[0] = v.FinalPosition[0] * 16;
        v.HiresPosition[1] = v.FinalPosition[1] * 16;
        v.TexCoords[0] = j >= 2 ? width * 16 : 0;
        v.TexCoords[1] = j == 1 || j == 2 ? height * 16 : 0;
        for (u32 component = 0; component < 3; ++component)
            v.FinalColor[component] = ((rgb >> (component * 8)) & 63) * 8;
        poly.FinalZ[j] = depth;
        poly.FinalW[j] = 0x100;
    }
    gpu.RenderPolygonRAM[index] = &poly;
    gpu.RenderNumPolygons = index + 1;
}

bool RejectCapture(const Renderer&, u32, VkDescriptorBufferInfo&) noexcept
{
    return false;
}

// Fail only the large 2x span allocation. The native retry uses the same
// device and exercises destruction of a partially initialized renderer.
PFN_vkGetDeviceProcAddr realProcAddr;

VKAPI_ATTR VkResult VKAPI_CALL LimitedAllocate(VkDevice device, const VkMemoryAllocateInfo* info,
                                               const VkAllocationCallbacks* allocator, VkDeviceMemory* memory)
{
    if (info->allocationSize >= 64u * 1024 * 1024)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    auto allocate = reinterpret_cast<PFN_vkAllocateMemory>(realProcAddr(device, "vkAllocateMemory"));
    return allocate(device, info, allocator, memory);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL LimitedProcAddr(VkDevice device, const char* name)
{
    if (std::strcmp(name, "vkAllocateMemory") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(LimitedAllocate);
    return realProcAddr(device, name);
}
}

bool TestVulkan3D(const VulkanDeviceView& view)
{
    using namespace melonDS;
    auto nds = std::make_unique<NDS>();
    auto& gpu = nds->GPU;
    gpu.Reset();
    auto& scene = gpu.GPU3D;
    auto parent = std::make_unique<SoftRenderer>(*nds);
    auto reference = std::make_unique<SoftRenderer3D>(scene, *parent);
    reference->Reset();
    auto renderer = CreateVulkan3D(scene, view, 1);
    if (!renderer)
    {
        std::fprintf(stderr, "Failed to initialize Vulkan 3D for scene comparisons.\n");
        return false;
    }
    Vulkan3DSetCaptureSource(*renderer, *parent, RejectCapture);
    VkDescriptorBufferInfo output {};
    VkDescriptorBufferInfo scaled {};
    u32 outputScale = 0;
    constexpr VkDeviceSize NativeBytes = 256 * 192 * sizeof(u32);
    if (Vulkan3DOutput(*renderer, output) || !Vulkan3DScaledOutput(*renderer, scaled, outputScale) ||
        !scaled.buffer || scaled.offset || scaled.range != NativeBytes || outputScale != 1)
        return false;

    unsigned checked = 0, failed = 0;
    const auto compare = [&](const char* name, bool repeat = false) {
        scene.RenderFrameIdentical = repeat;
        renderer->RenderFrame();
        renderer->FinishRendering();
        if (Vulkan3DHasFailed(*renderer) || !Vulkan3DOutput(*renderer, output) ||
            !output.buffer || output.offset != 0 || output.range != NativeBytes)
        {
            std::fprintf(stderr, "No valid Vulkan scene for %s.\n", name);
            ++failed;
            return;
        }

        // Both renderers see the same coherent VRAM snapshot. Always render
        // the reference afresh, including when the compute path should reuse.
        scene.RenderFrameIdentical = false;
        reference->RenderFrame();
        ++checked;
        for (int y = 0; y < 192; ++y)
        {
            const u32* cpu = reference->GetLine(y);
            const u32* vk = renderer->GetLine(y);
            const auto mismatch = std::mismatch(cpu, cpu + 256, vk);
            if (mismatch.first != cpu + 256)
            {
                std::fprintf(stderr, "%s differs at (%d,%d), software %08x Vulkan %08x\n",
                             name, int(mismatch.first - cpu), y, *mismatch.first, *mismatch.second);
                ++failed;
                return;
            }
        }
    };

    scene.RenderDispCnt = 0;
    scene.RenderNumPolygons = 0;
    scene.RenderClearAttr1 = 0x1F03E0;
    scene.RenderClearAttr2 = 0x7FFF;
    compare("empty");
    if (scaled.buffer != output.buffer)
        return false;
    Rectangle(scene, 0, 0, 0, 256, 192, 0x003F, 31, 500);
    compare("full-screen");
    Rectangle(scene, 1, 100, 30, 40, 39, 0x3F0000, 31, 400);
    compare("Z depth");
    scene.RenderDispCnt = 8;
    Rectangle(scene, 2, 90, 29, 75, 82, 0x003F00, 13, 300);
    compare("translucent");
    scene.RenderXPos = 493;
    compare("reused scene with new X scroll", true);
    scene.RenderXPos = 0;
    for (int i = 0; i < 3; ++i)
        scene.PolygonRAM[i].WBuffer = true;
    compare("W depth");

    std::fill_n(scene.RenderEdgeTable, 8, 0x7FFF);
    std::fill_n(scene.RenderFogDensityTable, 34, 64);
    scene.RenderFogColor = 0x1F7C00;
    scene.PolygonRAM[0].Attr |= 0x8000;
    for (u32 i = 0; i < 8; ++i)
    {
        // Include horizontal edges with AA and edge marking enabled together.
        scene.RenderDispCnt = 8 | ((i & 1) << 5) | ((i & 2) << 6) | ((i & 4) << 2);
        char name[48];
        std::snprintf(name, sizeof(name), "post-processing DISP3DCNT=%x", scene.RenderDispCnt);
        compare(name);
    }
    scene.RenderDispCnt = 0xF8;
    compare("alpha-only fog with AA and edge marking");

    scene.RenderDispCnt = 8;
    // The shadow crosses both ends of the mask, exercising stencil reset between rows.
    Rectangle(scene, 0, 32, 32, 120, 130, 0x3F, 31, 400);
    Rectangle(scene, 1, 40, 48, 120, 105, 0x3F0000, 31, 800, 3);
    scene.PolygonRAM[1].IsShadowMask = true;
    scene.PolygonRAM[1].Attr &= 0x00FFFFFFu;
    Rectangle(scene, 2, 10, 20, 180, 140, 0x3F00, 15, 100, 3);
    scene.PolygonRAM[2].IsShadow = true;
    compare("shadow mask and shadow");
    Rectangle(scene, 0, 10, 20, 172, 126, 0x3F3F3F, 31, 500, 2);
    for (int i = 0; i < 32; ++i)
        scene.RenderToonTable[i] = i | (i << 5);
    scene.RenderDispCnt = 0;
    compare("toon");
    scene.RenderDispCnt = 2;
    compare("highlight");
    Rectangle(scene, 0, 10, 20, 172, 126, 0x3F3F3F, 0, 500);
    scene.RenderDispCnt = 8;
    compare("wireframe");

    Rectangle(scene, 0, 10, 20, 172, 126, 0x3F3F3F, 31, 500);
    scene.RenderDispCnt = 1;
    auto& poly = scene.PolygonRAM[0];
    poly.TexParam = (7u << 26) | (3u << 16);
    gpu.VRAMMap_Texture[0] = 1;
    auto* texels = reinterpret_cast<u16*>(gpu.VRAM_A);
    for (int i = 0; i < 64; ++i)
        texels[i] = 0x8000 | (i % 2 ? 0x001F : 0x7C00);
    compare("direct texture");
    compare("reused texture scene", true);
    texels[0] = 0x83E0;
    gpu.VRAMDirty[0][0] = true;
    compare("identical polygons with a modified texture", true);
    Rectangle(scene, 1, 30, 20, 98, 160, 0x3F3F3F, 31, 300, 1);
    scene.PolygonRAM[1].TexParam = (7u << 26) | (15u << 16) | 16;
    for (int i = 64; i < 128; ++i)
        texels[i] = 0x8000 | (i % 2 ? 0x001F : 0x7C00);
    gpu.VRAMDirty[0][0] = true;
    compare("two raster variants sharing a texture array");
    scene.RenderNumPolygons = 1;
    gpu.VRAMMap_TexPal[0] = 1 << 4;
    for (int i = 0; i < 256; ++i)
        reinterpret_cast<u16*>(gpu.VRAM_E)[i] = 0x7FFF - (i & 31);
    for (u32 format = 1; format <= 7; ++format)
    {
        // A3I5 and A5I3 must retain their RGB when alpha blending is off.
        poly.TexParam = (format << 26) | (3u << 16);
        char name[32];
        std::snprintf(name, sizeof(name), "texture format %u", format);
        compare(name);
    }

    scene.RenderNumPolygons = 0;
    scene.RenderDispCnt = 1 << 14;
    scene.RenderClearAttr2 = 0xFFFE7FFF;
    gpu.VRAMMap_Texture[2] = 4;
    gpu.VRAMMap_Texture[3] = 8;
    for (int i = 0; i < 65536; ++i)
    {
        reinterpret_cast<u16*>(gpu.VRAM_C)[i] = 0x8000 | (i & 0x7FFF);
        reinterpret_cast<u16*>(gpu.VRAM_D)[i] = 0x7FFF;
    }
    compare("rear-plane bitmap with wrapping offsets");
    renderer->Reset();
    if (Vulkan3DOutput(*renderer, output))
        ++failed;
    compare("first scene after reset marked identical", true);
    scene.RenderDispCnt = 0;
    scene.RenderClearAttr1 = 0x00007C00;
    compare("transparent clear with nonzero RGB");

    Vulkan3DStats stats {};
    if (!GetVulkan3DStats(*renderer, stats) || stats.submitted + stats.reused != checked ||
        stats.reused != 2 || stats.textureHits < 2 || stats.textureUploads < 9 ||
        stats.captureCopies != 0 || stats.captureMisses != 3)
    {
        std::fprintf(stderr, "Unexpected Vulkan 3D cache or dispatch counts.\n");
        ++failed;
    }
    std::printf("Vulkan 3D checked %u scenes, %llu reused, %llu texture uploads, %llu hits.\n",
                checked, static_cast<unsigned long long>(stats.reused),
                static_cast<unsigned long long>(stats.textureUploads),
                static_cast<unsigned long long>(stats.textureHits));

    // No GetLine call is needed to detect overflow. Even a GPU-only consumer
    // must reject the partial scene after the fence signals.
    for (int i = 0; i < 17; ++i)
        Rectangle(scene, i, 0, 0, 256, 192, 0x3F, 31, 500 - i);
    renderer->RenderFrame();
    renderer->FinishRendering();
    if (!Vulkan3DHasFailed(*renderer) || Vulkan3DOutput(*renderer, output))
    {
        std::fprintf(stderr, "Missed Vulkan 3D tile overflow.\n");
        ++failed;
    }

    renderer.reset();
    scene.RenderNumPolygons = 0;
    scene.RenderClearAttr1 = 0x1F03E0;
    scene.RenderClearAttr2 = 0x7FFF;
    auto limited = view;
    realProcAddr = view.getDeviceProcAddr;
    limited.getDeviceProcAddr = LimitedProcAddr;
    renderer = CreateVulkan3D(scene, limited, 2);
    if (!renderer || !GetVulkan3DStats(*renderer, stats) || stats.scale != 1)
    {
        std::fprintf(stderr, "Failed to retry an oversized scene allocation at native resolution.\n");
        return false;
    }
    compare("native fallback after failed 2x allocation");

    renderer.reset();
    renderer = CreateVulkan3D(scene, view, 2);
    if (!renderer || !GetVulkan3DStats(*renderer, stats))
        return false;
    if (stats.scale != 2)
    {
        std::fprintf(stderr, "2x renderer unexpectedly used %ux.\n", stats.scale);
        return false;
    }
    if (!Vulkan3DScaledOutput(*renderer, scaled, outputScale) || !scaled.buffer || scaled.offset ||
        scaled.range != 4 * NativeBytes || outputScale != 2)
        return false;
    compare("2x clear");
    if (scaled.buffer == output.buffer)
        return false;
    Rectangle(scene, 0, 30, 20, 120, 120, 0x3F, 31, 500);
    compare("2x solid rectangle");
    scene.RenderXPos = 511;
    compare("2x repeated scene with X scroll", true);
    scene.RenderXPos = 0;

    // With no DS antialiasing, the native output of this diagonal has only
    // red and green pixels. A true 2x resolve must produce partial coverage.
    scene.PolygonRAM[0].NumVertices = 3;
    scene.RenderFrameIdentical = false;
    renderer->RenderFrame();
    renderer->FinishRendering();
    unsigned mixed = 0;
    for (int y = 0; y < 192; ++y)
    {
        const auto* line = renderer->GetLine(y);
        for (int x = 0; x < 256; ++x)
            mixed += (line[x] & 63) && (line[x] & 0x3F00) && (line[x] >> 24) == 31;
    }
    if (Vulkan3DHasFailed(*renderer) || !mixed || mixed > 240)
    {
        std::fprintf(stderr, "Unexpected 2x diagonal coverage (%u mixed pixels).\n", mixed);
        ++failed;
    }
    std::printf("2x diagonal resolved %u partially covered native pixels.\n", mixed);

    // A red triangle over transparent blue must not acquire a blue fringe.
    // Retain the clear RGB only where all four samples are transparent.
    scene.RenderClearAttr1 = 0x7C00;
    renderer->RenderFrame();
    renderer->FinishRendering();
    unsigned partialAlpha = 0;
    for (int y = 0; y < 192; ++y)
    {
        const auto* line = renderer->GetLine(y);
        for (int x = 0; x < 256; ++x)
        {
            const u32 alpha = line[x] >> 24;
            const u32 rgb = line[x] & 0xFFFFFF;
            if (rgb != (alpha ? 0x3Fu : 0x3F0000u) || alpha > 31)
            {
                std::fprintf(stderr, "2x alpha resolve differs at (%d,%d): %08x\n", x, y, line[x]);
                return false;
            }
            partialAlpha += alpha && alpha < 31;
        }
    }
    if (!partialAlpha || partialAlpha != mixed)
        ++failed;
    renderer->Reset();
    scene.RenderNumPolygons = 0;
    scene.RenderDispCnt = 1 << 14;
    scene.RenderClearAttr2 = 0xFFFE7FFF;
    compare("2x wrapped rear-plane after reset", true);
    scene.RenderDispCnt = 1;
    scene.RenderClearAttr1 = 0x1F03E0;
    scene.RenderClearAttr2 = 0x7FFF;
    Rectangle(scene, 0, 10, 20, 172, 126, 0x3F3F3F, 31, 500);
    scene.PolygonRAM[0].TexParam = (7u << 26) | (3u << 16);
    compare("2x direct texture with exact texel boundaries");
    return failed == 0;
}
