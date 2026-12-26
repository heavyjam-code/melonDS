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

#include <vulkan/vulkan_core.h>
#include "VulkanDeviceView.h"
#include "Vulkan2D.h"
#include "Vulkan3D.h"
#include "GPU_Soft.h"
#include "NDS.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

bool TestVulkan3D(const VulkanDeviceView& view);

namespace
{
using namespace melonDS;

// Deliberately no WSI extension, window, Qt event loop, audio or input.
VulkanDeviceView device {};
VkDebugUtilsMessengerEXT messenger {};
std::atomic<unsigned> validationErrors {};
bool rejectSubmit = false, rejectWait = false;
unsigned waitCount = 0;
VkDescriptorSet compositorSet {};
VkBuffer lineData {};
unsigned directScenes = 0;

// Inject failures at the callable Vulkan boundary without changing drivers
// or leaving a live queue submission when the simulated wait failure fires.
VKAPI_ATTR VkResult VKAPI_CALL Submit(VkQueue queue, u32 count, const VkSubmitInfo* infos, VkFence fence)
{
    if (rejectSubmit)
    {
        rejectSubmit = false;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return vkQueueSubmit(queue, count, infos, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL Wait(VkDevice dev, u32 count, const VkFence* fences, VkBool32 all, u64 timeout)
{
    ++waitCount;
    const auto result = vkWaitForFences(dev, count, fences, all, timeout);
    if (rejectWait && result == VK_SUCCESS)
    {
        rejectWait = false;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL UpdateSets(VkDevice dev, u32 count, const VkWriteDescriptorSet* writes,
                                      u32 copies, const VkCopyDescriptorSet* copy)
{
    if (count == 4 && writes[0].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
        writes[1].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
    {
        compositorSet = writes[0].dstSet;
        lineData = writes[0].pBufferInfo->buffer;
    }
    if (count == 1 && writes[0].dstSet == compositorSet && writes[0].dstBinding == 2 &&
        writes[0].pBufferInfo && writes[0].pBufferInfo->buffer != lineData)
        ++directScenes;
    vkUpdateDescriptorSets(dev, count, writes, copies, copy);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DeviceProc(VkDevice dev, const char* name)
{
    if (!std::strcmp(name, "vkQueueSubmit")) return reinterpret_cast<PFN_vkVoidFunction>(Submit);
    if (!std::strcmp(name, "vkWaitForFences")) return reinterpret_cast<PFN_vkVoidFunction>(Wait);
    if (!std::strcmp(name, "vkUpdateDescriptorSets")) return reinterpret_cast<PFN_vkVoidFunction>(UpdateSets);
    return vkGetDeviceProcAddr(dev, name);
}

VKAPI_ATTR VkBool32 VKAPI_CALL Report(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        ++validationErrors;
    std::fprintf(stderr, "Validation %s\n", data->pMessage);
    return VK_FALSE;
}

bool InitDevice()
{
    VkApplicationInfo app {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo create {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    create.pApplicationInfo = &app;
    const char* layerName = "VK_LAYER_KHRONOS_validation";
    const char* extension = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    u32 count = 0;
    vkEnumerateInstanceLayerProperties(&count, nullptr);
    std::vector<VkLayerProperties> layers(count);
    vkEnumerateInstanceLayerProperties(&count, layers.data());
    for (const auto& layer : layers)
    {
        if (!std::strcmp(layer.layerName, layerName))
        {
            create.enabledLayerCount = 1;
            create.ppEnabledLayerNames = &layerName;
            create.enabledExtensionCount = 1;
            create.ppEnabledExtensionNames = &extension;
        }
    }
    if (vkCreateInstance(&create, nullptr, &device.instance) != VK_SUCCESS)
        return false;
    if (create.enabledLayerCount)
    {
        auto debug = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(device.instance, "vkCreateDebugUtilsMessengerEXT"));
        VkDebugUtilsMessengerCreateInfoEXT cfg {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        cfg.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        cfg.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        cfg.pfnUserCallback = Report;
        if (!debug || debug(device.instance, &cfg, nullptr, &messenger) != VK_SUCCESS)
            return false;
    }
    vkEnumeratePhysicalDevices(device.instance, &count, nullptr);
    std::vector<VkPhysicalDevice> adapters(count);
    vkEnumeratePhysicalDevices(device.instance, &count, adapters.data());
    for (auto gpu : adapters)
    {
        VkPhysicalDeviceProperties props {};
        vkGetPhysicalDeviceProperties(gpu, &props);
        if (props.apiVersion < VK_API_VERSION_1_3)
            continue;
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, families.data());
        for (u32 family = 0; family < count; ++family)
        {
            if (!(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT))
                continue;
            float priority = 0.5f;
            VkDeviceQueueCreateInfo queue {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            queue.queueFamilyIndex = family;
            queue.queueCount = 1;
            queue.pQueuePriorities = &priority;
            VkDeviceCreateInfo info {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
            info.queueCreateInfoCount = 1;
            info.pQueueCreateInfos = &queue;
            VkPhysicalDeviceVulkan13Features f13 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            VkPhysicalDeviceVulkan12Features f12 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
            f13.synchronization2 = f13.dynamicRendering = f13.maintenance4 = VK_TRUE;
            f12.timelineSemaphore = VK_TRUE;
            info.pNext = &f13;
            f13.pNext = &f12;
            if (vkCreateDevice(gpu, &info, nullptr, &device.device) != VK_SUCCESS)
                continue;
            std::printf("Offscreen device %s, validation %s\n", props.deviceName, messenger ? "on" : "off");
            device.physicalDevice = gpu;
            device.queueFamily = family;
            vkGetDeviceQueue(device.device, family, 0, &device.queue);
            device.getInstanceProcAddr = vkGetInstanceProcAddr;
            device.getDeviceProcAddr = DeviceProc;
            VkPipelineCacheCreateInfo cache {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            return vkCreatePipelineCache(device.device, &cache, nullptr, &device.pipelineCache) == VK_SUCCESS;
        }
    }
    return false;
}

void ShutdownDevice()
{
    if (device.pipelineCache)
        vkDestroyPipelineCache(device.device, device.pipelineCache, nullptr);
    if (device.device)
        vkDestroyDevice(device.device, nullptr);
    if (messenger)
    {
        auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(device.instance, "vkDestroyDebugUtilsMessengerEXT"));
        destroy(device.instance, messenger, nullptr);
    }
    if (device.instance)
        vkDestroyInstance(device.instance, nullptr);
}

bool SameScreens(Renderer& reference, Renderer& test, unsigned frame)
{
    void* cpu[2] {};
    void* vk[2] {};
    if (!reference.GetFramebuffers(&cpu[0], &cpu[1]) || !test.GetFramebuffers(&vk[0], &vk[1]))
        return false;
    for (u32 plane = 0; plane < 2; ++plane)
    {
        auto* expected = static_cast<const u32*>(cpu[plane]);
        auto* actual = static_cast<const u32*>(vk[plane]);
        const auto end = expected + 256 * 192;
        const auto difference = std::mismatch(expected, end, actual);
        if (difference.first != end)
        {
            const auto index = difference.first - expected;
            std::fprintf(stderr, "Frame %u plane %u at (%d,%d) expected %08x Vulkan %08x\n",
                frame, plane, int(index % 256), int(index / 256), *difference.first, *difference.second);
            return false;
        }
    }
    return true;
}

void Seed(GPU& gpu)
{
    std::mt19937 random(2);
    for (u32 b = 0; b < 9; ++b)
        for (u32 i = 0; i <= gpu.VRAMMask[b]; ++i)
            gpu.VRAM[b][i] = random();
    for (auto& byte : gpu.Palette) byte = random();
    for (auto& byte : gpu.OAM) byte = random();
    for (auto& map : gpu.VRAMMap_ABG) map = 1;
    for (auto& map : gpu.VRAMMap_BBG) map = 4;
    for (auto& map : gpu.VRAMMap_AOBJ) map = 2;
    for (auto& map : gpu.VRAMMap_BOBJ) map = 8;
    for (auto& map : gpu.VRAMMap_ABGExtPal) map = 16;
    for (auto& map : gpu.VRAMMap_BBGExtPal) map = 128;
    gpu.VRAMMap_AOBJExtPal = 32;
    gpu.VRAMMap_BOBJExtPal = 256;
    gpu.GPU3D.RenderClearAttr1 = 0x1115fa;
    gpu.GPU3D.RenderClearAttr2 = 0x7fff;
}

void ConfigureLine(GPU& gpu, u32 frame, u32 y)
{
    std::mt19937 random((frame * 256 + y) * 9973 + 471);
    gpu.ScreenSwap = random() & 1;
    gpu.ScreensEnabled = random() % 41 != 0;
    gpu.VCount = frame == 10 ? (y + 19) % 192 : y;
    gpu.MasterBrightnessA = random() % 3 == 0 ? random() & 0xc01f : 0;
    gpu.MasterBrightnessB = random() % 3 == 0 ? random() & 0xc01f : 0;
    gpu.GPU3D.RenderXPos = random() & 511;
    for (auto* e : {&gpu.GPU2D_A, &gpu.GPU2D_B})
    {
        e->Enabled = random() % 31 != 0;
        e->ForcedBlank = random() % 43 == 0;
        e->DispCnt = (random() & 0xfffce078) | ((frame < 8 ? frame : random()) & 7) | 0x10000;
        if (frame >= 8 && random() % 4 == 0)
            e->DispCnt = (e->DispCnt & ~0x30000) | (random() & 0x30000);
        if (frame < 8 && y % 3 == 0) e->DispCnt &= ~0xe000;
        if (frame == 6 && !(y % 2)) e->DispCnt &= ~8;
        e->LayerEnable = random() % 2 ? random() % 32 : 31;
        e->OBJEnable = 1;
        for (int i = 0; i < 4; ++i)
        {
            e->BGCnt[i] = random();
            e->BGXPos[i] = random() % 512;
            e->BGYPos[i] = random() % 512;
            e->Win0Coords[i] = random();
            e->Win1Coords[i] = random();
            e->WinCnt[i] = random() % 64;
        }
        e->Win0Active = random() % 4;
        e->Win1Active = random() % 4;
        if (y % 23 == 0) e->Win0Coords[1] = e->Win0Coords[0];
        for (int i = 0; i < 2; ++i)
        {
            e->BGXRefInternal[i] = int(random() % 150000) - 30000;
            e->BGYRefInternal[i] = int(random() % 150000) - 30000;
            e->BGRotA[i] = int(random() % 1024) - 512;
            e->BGRotC[i] = int(random() % 1024) - 512;
        }
        e->BlendCnt = random() % 3 == 0 ? (random() & 0xc0) | 0x3f3f : random() & 0x3fff;
        e->EVA = random() % 17;
        e->EVB = random() % 17;
        e->EVY = random() % 17;
        e->BGMosaicSize[0] = random() % 16;
        e->BGMosaicLine = random() % 192;
        e->OBJMosaicSize[0] = random() % 16;
        e->OBJMosaicLine = random() % 192;
    }
    gpu.VRAMMap_LCDC = frame >= 8 ? 15 : 0;
    gpu.CaptureEnable = frame >= 8;
    gpu.CaptureCnt = 0x80000000u | ((frame & 3) << 20) | ((random() & 3) << 29) |
        ((random() & 3) << 24) | (3u << 18) | ((random() & 3) << 26) | (random() & 0x1f1f);
    if (frame == 11)
        gpu.CaptureCnt = 0x80000000u | (3u << 20) | (3u << 18) | 0x808;
    for (auto& entry : gpu.DispFIFOBuffer) entry = random();
    for (int i = 0; i < 16; ++i)
    {
        gpu.Palette[random() % 2048] = random();
        gpu.OAM[random() % 2048] = random();
    }
    for (int i = 0; i < 9; ++i)
    {
        const u32 addr = random() & gpu.VRAMMask[i];
        gpu.VRAM[i][addr] = random();
        gpu.VRAMDirty[i][addr / VRAMDirtyGranularity] = true;
    }
    // Repeated full remaps exceed the upload pool and exercise partial flushes.
    if (frame == 9)
        for (auto& map : gpu.VRAMMap_ABG) map = (y & 1) ? 1 : 4;
}

bool TestLines(bool compute)
{
    const auto previousScenes = directScenes;
    auto first = std::make_unique<NDS>();
    auto second = std::make_unique<NDS>();
    auto& a = first->GPU;
    auto& b = second->GPU;
    a.Reset();
    b.Reset();
    auto renderer = CreateVulkanRenderer(*second, {}, compute);
    if (!renderer)
        return false;
    b.SetRenderer(std::move(renderer));
    auto& ref = a.GetRenderer();
    auto& vk = b.GetRenderer();
    Seed(a);
    Seed(b);
    ref.Start3DRendering();
    vk.Start3DRendering();
    for (u32 frame = 0; frame < 12; ++frame)
    {
        for (u32 y = 0; y < 192; ++y)
        {
            ConfigureLine(a, frame, y);
            ConfigureLine(b, frame, y);
            ref.DrawSprites(y);
            vk.DrawSprites(y);
            ref.DrawScanline(y);
            vk.DrawScanline(y);
            if (a.GPU2D_A.Win0Active != b.GPU2D_A.Win0Active || a.GPU2D_A.Win1Active != b.GPU2D_A.Win1Active ||
                a.GPU2D_B.Win0Active != b.GPU2D_B.Win0Active || a.GPU2D_B.Win1Active != b.GPU2D_B.Win1Active ||
                (a.CaptureEnable && (std::memcmp(a.VRAM_A, b.VRAM_A, sizeof(a.VRAM_A)) ||
                 std::memcmp(a.VRAMDirty, b.VRAMDirty, sizeof(a.VRAMDirty)))))
            {
                std::fprintf(stderr, "Window latch or capture differs on frame %u line %u\n", frame, y);
                return false;
            }
        }
        if (frame != 10)
        {
            ref.VBlank();
            vk.VBlank();
        }
        a.FinishFrame(263);
        b.FinishFrame(263);
        VulkanFrameSource source {};
        if (GetVulkanFrameSource(vk, source) != (frame != 10))
            return false;
        if (VulkanRendererLevel(vk) != (compute ? 2 : 1) || !SameScreens(ref, vk, frame))
            return false;
    }
    std::printf("2D with %s 3D matched all 1,179,648 pixels, window latches and capture data.\n",
                compute ? "Vulkan" : "software");
    return (directScenes > previousScenes) == compute;
}

void SetQuad(GPU3D& scene, u32 left, u32 top, u32 width, u32 height)
{
    auto& poly = scene.PolygonRAM[0];
    poly = {};
    poly.NumVertices = 4;
    poly.FacingView = true;
    poly.VBottom = 2;
    poly.YTop = top;
    poly.XTop = left;
    poly.YBottom = top + height;
    poly.XBottom = left + width;
    poly.Attr = (31 << 16) | (1 << 24);
    for (int j = 0; j < 4; ++j)
    {
        auto& vertex = scene.VertexRAM[j];
        vertex = {};
        poly.Vertices[j] = &vertex;
        vertex.FinalPosition[0] = j >= 2 ? left + width : left;
        vertex.FinalPosition[1] = (j == 1 || j == 2) ? top + height : top;
        vertex.TexCoords[0] = vertex.FinalPosition[0] * 16;
        vertex.TexCoords[1] = vertex.FinalPosition[1] * 16;
        for (int i = 0; i < 3; ++i)
            vertex.FinalColor[i] = 63 * 8;
        poly.FinalZ[j] = 500;
        poly.FinalW[j] = 0x100;
    }
    scene.RenderPolygonRAM[0] = &poly;
    scene.RenderNumPolygons = 1;
}

// Use the full physical bank as a 256x256 direct-color texture. The 192
// visible rows include both captured pixels and the untouched bank tail.
void SetTextureScene(GPU& gpu, u32 bank)
{
    auto& scene = gpu.GPU3D;
    SetQuad(scene, 0, 0, 256, 192);
    scene.PolygonRAM[0].TexParam = (7u << 26) | (5u << 20) | (5u << 23);
    scene.RenderDispCnt = 1;
    scene.RenderXPos = 0;
    scene.RenderFrameIdentical = false;
    gpu.GPU2D_A.BlendCnt = 0;
    gpu.CaptureEnable = false;
    gpu.VRAMMap_LCDC = 0;
    gpu.VRAMMap_Texture[0] = 1u << bank;
}

bool TestCaptureReuse()
{
    auto first = std::make_unique<NDS>();
    auto second = std::make_unique<NDS>();
    auto& a = first->GPU;
    auto& b = second->GPU;
    auto renderer = CreateVulkanRenderer(*second, {}, true);
    if (!renderer)
        return false;
    b.SetRenderer(std::move(renderer));
    auto& ref = a.GetRenderer();
    auto& vk = b.GetRenderer();
    for (u32 size = 0; size < 4; ++size)
    {
        const u32 bank = size;
        for (auto* gpu : {&a, &b})
        {
            gpu->Reset();
            gpu->GPU3D.RenderClearAttr1 = 0x0f59bc;
            gpu->GPU3D.RenderClearAttr2 = 0x7fff;
            gpu->GPU2D_A.Enabled = true;
            gpu->GPU2D_A.DispCnt = 0x10108;
            gpu->GPU2D_A.LayerEnable = 1;
            gpu->GPU2D_A.BlendCnt = 0x2000;
            gpu->ScreensEnabled = true;
            gpu->ScreenSwap = true;
            gpu->VRAMMap_LCDC = 1u << bank;
            for (u32 i = 0; i < sizeof(gpu->VRAM_A); ++i)
                gpu->VRAM[bank][i] = (i * 7919 + (i >> 8)) & 255;
            gpu->CaptureEnable = true;
            gpu->CaptureCnt = 0x80000000u | (size << 20) | (3u << 18) | (bank << 16) | ((size & 1) << 24);
            gpu->GetRenderer().Start3DRendering();
        }
        for (u32 y = 0; y < 192; ++y)
        {
            for (auto* gpu : {&a, &b})
            {
                gpu->VCount = y;
                gpu->GPU3D.RenderXPos = (y * 7) & 511;
                gpu->Palette[0] = y;
                gpu->MasterBrightnessA = y < 96 ? 0x4007 : 0x8003;
                gpu->GetRenderer().DrawScanline(y);
            }
            if (std::memcmp(a.VRAM[bank], b.VRAM[bank], sizeof(a.VRAM_A)) ||
                std::memcmp(a.VRAMDirty, b.VRAMDirty, sizeof(a.VRAMDirty)))
                return false;
        }
        Vulkan3DStats before {}, after {};
        if (!GetVulkan3DStats(vk, before))
            return false;
        for (auto* gpu : {&a, &b})
        {
            // Submit the next scene immediately, before a CPU framebuffer
            // request or swap, exercising the shared-queue dependencies.
            gpu->GetRenderer().VBlank();
            SetTextureScene(*gpu, bank);
            gpu->GetRenderer().Start3DRendering();
            gpu->GetRenderer().SwapBuffers();
        }
        if (!SameScreens(ref, vk, 100 + size) || !GetVulkan3DStats(vk, after) ||
            after.captureCopies != before.captureCopies + 1)
        {
            std::fprintf(stderr, "Expected a direct GPU copy for capture size %u.\n", size);
            return false;
        }
        for (u32 pass = 0; pass < 3; ++pass)
        {
            before = after;
            for (auto* gpu : {&a, &b})
            {
                if (pass)
                {
                    // First change one byte. Then restore it, but overlap the
                    // mapping with a zero-filled bank. Both must reject reuse.
                    gpu->VRAM[bank][100] ^= 7;
                    gpu->VRAMDirty[bank][0] = true;
                    if (pass == 2)
                        gpu->VRAMMap_Texture[0] |= 1u << (bank ^ 1);
                    gpu->GetRenderer().Start3DRendering();
                }
                for (u32 y = 0; y < 192; ++y)
                {
                    gpu->VCount = y;
                    gpu->GetRenderer().DrawScanline(y);
                }
                gpu->GetRenderer().VBlank();
                gpu->GetRenderer().SwapBuffers();
            }
            if (!SameScreens(ref, vk, 200 + 3 * size + pass) || !GetVulkan3DStats(vk, after))
                return false;
            if (pass && (after.captureCopies != before.captureCopies ||
                         after.captureMisses != before.captureMisses + 1))
            {
                std::fprintf(stderr, "Changed texture unexpectedly reused capture size %u.\n", size);
                return false;
            }
        }
    }
    std::puts("Capture sizes and banks A-D reused on GPU, invalidated by byte changes and overlapping maps.");
    return true;
}

void StartDualScreenFrame(NDS& nds, u32 frame)
{
    auto& gpu = nds.GPU;
    const u32 target = 2 + (frame & 1);
    nds.PowerControl9 = 0x020f | (frame & 1 ? 0 : 0x8000);
    gpu.SetPowerCnt(nds.PowerControl9);
    gpu.MapVRAM_CD(target, 0x80);     // LCDC capture destination
    gpu.MapVRAM_CD(target ^ 1, 0x84); // C is sub BG, D is sub OBJ
    gpu.CaptureCnt = 0x81300000u | (target << 16);
    gpu.GPU2D_A.DispCnt = 0x10108; // regular display, BG0 is 3D

    auto& sub = gpu.GPU2D_B;
    if (target == 3)
    {
        sub.DispCnt = 0x10405; // BG2, mode 5, 256x256 direct bitmap
        sub.BGCnt[2] = 0x4084;
        sub.BGXRef[0] = sub.BGYRef[0] = 0;
        sub.BGRotA[0] = sub.BGRotD[0] = 256;
    }
    else
    {
        // Twelve 64x64 direct-color objects read the 256-pixel stride of D.
        sub.DispCnt = 0x11020;
        auto* oam = reinterpret_cast<u16*>(gpu.OAM + 0x400);
        for (u32 i = 0; i < 128; ++i)
        {
            oam[4 * i] = i < 12 ? 0x0c00 | ((i / 4) * 64) : 0x0200;
            oam[4 * i + 1] = 0xc000 | ((i % 4) * 64);
            oam[4 * i + 2] = 0xf000 | ((i / 4) * 256) | ((i % 4) * 8);
        }
    }
    // The mode change happened in VBlank. Prime the delayed display enables
    // and line-zero OBJ evaluator before driving the visible LCD callbacks.
    for (auto* regs : {&gpu.GPU2D_A, &gpu.GPU2D_B})
    {
        std::fill_n(regs->DispCntLatch, 3, regs->DispCnt);
        regs->UpdateRegistersPreDraw(true);
    }
    gpu.GetRenderer().DrawSprites(0);
    auto& scene = gpu.GPU3D;
    SetQuad(scene, 12 + 25 * frame, 38, 63, 66);
    scene.RenderDispCnt = 0;
    scene.RenderClearAttr1 = 0x1f0000 | (((frame + 1) * 3) << 10);
    scene.RenderClearAttr2 = 0x7fff;
    scene.RenderFrameIdentical = false;
    gpu.GetRenderer().Start3DRendering();
    gpu.StartFrame();
}

bool TestAlternating3D()
{
    auto reference = std::make_unique<NDS>();
    auto vulkan = std::make_unique<NDS>();
    for (auto* nds : {reference.get(), vulkan.get()})
    {
        nds->Reset();
        nds->Start();
    }
    auto& cpu = reference->GPU;
    auto& vk = vulkan->GPU;
    vk.SetRenderer(CreateVulkanRenderer(*vulkan, {}, true));
    const unsigned initialDirect = directScenes;
    std::vector<u16> previous(256 * 192);
    constexpr u32 Frames = 7; // prime C, then replay each bank three times
    constexpr u32 Marker = 127 * 256 + 151;
    for (u32 frame = 0; frame < Frames; ++frame)
    {
        const u32 target = 2 + (frame & 1);
        StartDualScreenFrame(*reference, frame);
        StartDualScreenFrame(*vulkan, frame);
        for (u32 y = 0; y < 192; ++y)
        {
            for (auto* nds : {reference.get(), vulkan.get()})
            {
                auto& gpu = nds->GPU;
                if (frame && y == 58)
                {
                    // A CPU halfword edit to the old capture must appear on a
                    // later row without disturbing either adjacent pixel.
                    const u32 addr = 2 * Marker;
                    if (target == 3)
                    {
                        gpu.SyncVRAM_BBG(addr, true);
                        gpu.WriteVRAM_BBG<u16>(addr, 0x83e0);
                    }
                    else
                    {
                        gpu.SyncVRAM_BOBJ(addr, true);
                        gpu.WriteVRAM_BOBJ<u16>(addr, 0x83e0);
                    }
                    previous[Marker] = 0x83e0;
                }
                nds->CancelEvent(Event_LCD);
                gpu.StartHBlank(y);
                nds->CancelEvent(Event_LCD);
                gpu.StartScanline(y + 1);
            }
            if (std::memcmp(cpu.VRAM[target] + y * 512, vk.VRAM[target] + y * 512, 512))
                return false;
        }
        for (auto* nds : {reference.get(), vulkan.get()})
        {
            nds->CancelEvent(Event_LCD);
            nds->GPU.FinishFrame(263);
        }
        if (VulkanRendererLevel(vk.GetRenderer()) != 2 ||
            !SameScreens(cpu.GetRenderer(), vk.GetRenderer(), 300 + frame) ||
            std::memcmp(cpu.VRAM_C, vk.VRAM_C, sizeof(cpu.VRAM_C)) ||
            std::memcmp(cpu.VRAM_D, vk.VRAM_D, sizeof(cpu.VRAM_D)))
            return false;

        SoftwareFrame pixels {};
        if (!vk.GetSoftwareFrame(pixels))
            return false;
        const auto* live = pixels.planes[frame & 1];
        const auto* replay = pixels.planes[(frame & 1) ^ 1];
        const u32 center = 60 * 256 + 30 + 25 * frame;
        if (live[center] != 0xffffffffu || live[0] == live[center] || live[0] == replay[0])
            return false;
        if (frame)
        {
            // Independent check of the old capture's native 555 -> 666 -> 888
            // conversion, including the CPU edit, on the opposite LCD.
            for (u32 i = 0; i < previous.size(); ++i)
            {
                const u32 word = previous[i];
                const u32 rgb = ((word & 31) << 19) | ((word & 0x3e0) << 6) | ((word & 0x7c00) >> 7);
                const u32 expected = 0xff000000u | rgb | ((rgb & 0xc0c0c0u) >> 6);
                if (replay[i] != expected)
                {
                    std::fprintf(stderr, "Replay frame %u pixel %u expected %08x, got %08x\n",
                                 frame, i, expected, replay[i]);
                    return false;
                }
            }
        }
        std::memcpy(previous.data(), cpu.VRAM[target], previous.size() * sizeof(u16));
        if (previous[center] != 0xffff || previous[0] != (0x8000 | (((frame + 1) * 3) << 10)))
            return false;
    }
    Vulkan3DStats stats {};
    if (!GetVulkan3DStats(vk.GetRenderer(), stats) || stats.submitted != Frames ||
        directScenes - initialDirect != Frames)
        return false;
    std::puts("Seven alternating 3D scenes matched both LCDs and banks C/D, including six edited replays.");
    return true;
}

bool TestHandoff()
{
    auto nds = std::make_unique<NDS>();
    auto& gpu = nds->GPU;
    auto install = [&] {
        gpu.Reset();
        gpu.SetRenderer(CreateVulkanRenderer(*nds, {}, false));
        gpu.ScreensEnabled = true;
        gpu.ScreenSwap = true;
        gpu.GPU2D_A.Enabled = true;
        gpu.GPU2D_A.DispCnt = 1 << 16;
        gpu.Palette[0] = 31;
        return VulkanRendererLevel(gpu.GetRenderer()) == 1;
    };
    auto draw = [&](u32 rows = 192, bool repeat = false) {
        auto& renderer = gpu.GetRenderer();
        for (u32 y = 0; y < rows; ++y)
        {
            gpu.VCount = y;
            renderer.DrawScanline(y);
        }
        renderer.VBlank();
        if (repeat)
            renderer.VBlank();
        gpu.FinishFrame(263);
    };
    VulkanFrameSource source {};
    SoftwareFrame cpu {};
    if (!install() || GetVulkanFrameSource(gpu.GetRenderer(), source))
        return false;
    const auto initialWaits = waitCount;
    draw();
    if (!GetVulkanFrameSource(gpu.GetRenderer(), source) || !source.image ||
        source.device != device.device || !source.owner || waitCount != initialWaits)
        return false;
    if (!gpu.GetSoftwareFrame(cpu) || waitCount != initialWaits + 1 ||
        cpu.id != gpu.GetPresentationFrameId() || cpu.planes[0][0] != 0xfffb0000u)
        return false;
    draw(191);
    if (GetVulkanFrameSource(gpu.GetRenderer(), source))
        return false;
    draw(192, true);
    if (GetVulkanFrameSource(gpu.GetRenderer(), source))
        return false;

    draw();
    gpu.VRAM_A[0] = 123;
    Savestate saved(4 * 1024 * 1024);
    gpu.DoSavestate(&saved);
    saved.Finish();
    if (saved.Error || GetVulkanFrameSource(gpu.GetRenderer(), source))
        return false;
    gpu.VRAM_A[0] = 0;
    Savestate load(saved.Buffer(), saved.Length(), false);
    gpu.DoSavestate(&load);
    if (load.Error || gpu.VRAM_A[0] != 123 || gpu.GetSoftwareFrame(cpu))
        return false;

    draw();
    if (!GetVulkanFrameSource(gpu.GetRenderer(), source))
        return false;
    std::weak_ptr<const void> lifetime = source.owner;
    gpu.SetRenderer(nullptr);
    if (lifetime.expired() || GetVulkanFrameSource(gpu.GetRenderer(), source))
        return false;
    source = {};
    if (!lifetime.expired())
        return false;

    for (bool deferred : {false, true})
    {
        if (!install())
            return false;
        draw();
        if (!gpu.GetSoftwareFrame(cpu))
            return false;
        rejectSubmit = !deferred;
        rejectWait = deferred;
        draw();
        if (gpu.GetSoftwareFrame(cpu) || GetVulkanFrameSource(gpu.GetRenderer(), source) ||
            VulkanRendererLevel(gpu.GetRenderer()) != 0 || rejectSubmit || rejectWait)
            return false;
        draw();
        if (!gpu.GetSoftwareFrame(cpu) || cpu.planes[0][0] != 0xfffb0000u)
            return false;
    }
    std::puts("Lazy handoff, incomplete frames, save/load, retained images and injected failures passed.");
    return true;
}

bool TestEarlyPublication()
{
    auto nds = std::make_unique<NDS>();
    nds->Reset();
    nds->Start();
    auto& gpu = nds->GPU;
    gpu.SetRenderer(CreateVulkanRenderer(*nds, {}, false));
    struct Callback
    {
        GPU& gpu;
        unsigned initialWaits;
        unsigned calls = 0;
        u64 id = 0;
        VkImage image = VK_NULL_HANDLE;
    } state {gpu, waitCount};

    gpu.SetFrameReadyCallback([](void* data, u64 id) {
        auto& state = *static_cast<Callback*>(data);
        ++state.calls;
        VulkanFrameSource source {};
        if (state.gpu.IsPublishingDrawingFrame() && state.gpu.GetPresentationFrameId() == id &&
            GetVulkanFrameSource(state.gpu.GetRenderer(), source) && waitCount == state.initialWaits)
        {
            state.id = id;
            state.image = source.image;
        }
    }, &state);
    gpu.StartFrame();
    // Drive the LCD callbacks in order. Cancel each pending timer instead
    // of running the CPUs, so no firmware, ROM or user input is needed.
    for (u32 row = 0; row < 192; ++row)
    {
        nds->CancelEvent(Event_LCD);
        gpu.StartHBlank(row);
        nds->CancelEvent(Event_LCD);
        gpu.StartScanline(row + 1);
    }
    nds->CancelEvent(Event_LCD);
    gpu.FinishFrame(263);
    VulkanFrameSource completed {};
    SoftwareFrame pixels {};
    const bool ok = state.calls == 1 && state.id != 0 && state.id == gpu.GetPresentationFrameId() &&
        GetVulkanFrameSource(gpu.GetRenderer(), completed) && completed.image == state.image &&
        !gpu.IsPublishingDrawingFrame() && !gpu.GetDrawingSoftwareFrame(pixels) &&
        gpu.GetSoftwareFrame(pixels) && pixels.id == state.id;
    if (ok)
        std::puts("VBlank and end of frame shared one native image and frame ID.");
    return ok;
}

bool Test3DFallback()
{
    auto nds = std::make_unique<NDS>();
    auto& gpu = nds->GPU;
    for (bool deferred : {false, true})
    {
        gpu.Reset();
        gpu.SetRenderer(CreateVulkanRenderer(*nds, {}, true));
        auto& renderer = gpu.GetRenderer();
        if (VulkanRendererLevel(renderer) != 2)
            return false;
        gpu.ScreensEnabled = gpu.ScreenSwap = true;
        gpu.GPU2D_A.Enabled = true;
        gpu.GPU2D_A.DispCnt = 0x10108;
        gpu.GPU2D_A.LayerEnable = 1;
        gpu.GPU3D.RenderClearAttr1 = 0x1f001f;
        gpu.GPU3D.RenderClearAttr2 = 0x7fff;
        gpu.GPU3D.RenderDispCnt = 1 << 14; // rear-plane bitmap
        gpu.VRAMMap_Texture[2] = 1;
        for (u32 i = 0; i < sizeof(gpu.VRAM_A); i += 2)
        {
            gpu.VRAM_A[i] = 0x1f;
            gpu.VRAM_A[i + 1] = 0x80;
        }
        // Even a repeated scene must render once into the empty standby.
        gpu.GPU3D.RenderFrameIdentical = true;
        rejectSubmit = !deferred;
        rejectWait = deferred;
        renderer.Start3DRendering();
        // A write after the scene latch is for the following scene. A late
        // retry must see red, without consuming the dirty bit for blue.
        gpu.VRAM_A[0] = 0;
        gpu.VRAM_A[1] = 0xfc;
        gpu.VRAMDirty[0][0] = true;
        for (u32 row = 0; row < 192; ++row)
        {
            gpu.VCount = row;
            renderer.DrawScanline(row);
        }
        renderer.VBlank();
        gpu.FinishFrame(263);
        SoftwareFrame pixels {};
        if (rejectSubmit || rejectWait || VulkanRendererLevel(renderer) != 1 || !gpu.GetSoftwareFrame(pixels) ||
            pixels.planes[0][0] != 0xffff0000u || pixels.planes[0][256 * 192 - 1] != 0xffff0000u ||
            !gpu.VRAMDirty[0][0])
            return false;
        renderer.Start3DRendering();
        gpu.VCount = 0;
        renderer.DrawScanline(0);
        gpu.FinishFrame(263);
        if (!gpu.GetSoftwareFrame(pixels) || pixels.planes[0][0] != 0xff0000ffu || gpu.VRAMDirty[0][0])
            return false;
    }
    std::puts("3D submission and first-use failures retried the scene with software 3D.");
    return true;
}
}

bool GetVulkanDeviceView(const std::shared_ptr<VulkanPresenter::Device>&, VulkanDeviceView& view)
{
    view = device;
    return true;
}

int main()
{
    const bool ok = InitDevice() && TestLines(false) && TestLines(true) && TestCaptureReuse() && TestAlternating3D() &&
                    TestHandoff() && TestEarlyPublication() && Test3DFallback() && TestVulkan3D(device);
    ShutdownDevice();
    std::printf("%s, %u Vulkan validation errors\n", ok ? "PASS" : "FAIL", validationErrors.load());
    return !ok || validationErrors.load() != 0;
}
