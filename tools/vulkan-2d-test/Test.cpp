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
bool rejectScaledScreen = false;
unsigned rejectedScaledScreens = 0;
VkImage lastScreenImage {};
VkExtent3D lastScreenExtent {};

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
    if (count >= 4 && writes[0].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
        writes[1].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
    {
        compositorSet = writes[0].dstSet;
        lineData = writes[0].pBufferInfo->buffer;
    }
    if (count && writes[0].dstSet == compositorSet && writes[0].dstBinding == 2 &&
        writes[0].pBufferInfo && writes[0].pBufferInfo->buffer != lineData)
        ++directScenes;
    vkUpdateDescriptorSets(dev, count, writes, copies, copy);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateImage(VkDevice dev, const VkImageCreateInfo* info,
                                          const VkAllocationCallbacks* allocator, VkImage* image)
{
    const bool screen = info->format == VK_FORMAT_R32_UINT && info->arrayLayers == VulkanFrameSource::Layers &&
                        (info->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (screen && rejectScaledScreen && info->extent.width > VulkanFrameSource::Width)
    {
        ++rejectedScaledScreens;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    const auto result = vkCreateImage(dev, info, allocator, image);
    if (screen && result == VK_SUCCESS)
    {
        lastScreenImage = *image;
        lastScreenExtent = info->extent;
    }
    return result;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DeviceProc(VkDevice dev, const char* name)
{
    if (!std::strcmp(name, "vkQueueSubmit")) return reinterpret_cast<PFN_vkVoidFunction>(Submit);
    if (!std::strcmp(name, "vkWaitForFences")) return reinterpret_cast<PFN_vkVoidFunction>(Wait);
    if (!std::strcmp(name, "vkUpdateDescriptorSets")) return reinterpret_cast<PFN_vkVoidFunction>(UpdateSets);
    if (!std::strcmp(name, "vkCreateImage")) return reinterpret_cast<PFN_vkVoidFunction>(CreateImage);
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

void ConfigureLine(GPU& gpu, u32 frame, u32 y, bool writeVRAM = true)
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
    for (int i = 0; i < 9 && writeVRAM; ++i)
    {
        const u32 addr = random() & gpu.VRAMMask[i];
        gpu.VRAM[i][addr] = random();
        gpu.VRAMDirty[i][addr / VRAMDirtyGranularity] = true;
    }
    // Repeated full remaps exceed the upload pool and exercise partial flushes.
    if (frame == 9)
        for (auto& map : gpu.VRAMMap_ABG) map = (y & 1) ? 1 : 4;
}

bool TestLines(bool compute, bool trackChanges = false)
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
    SetVulkanChangeTracking(vk, trackChanges);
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
    std::printf("2D with %s 3D matched all 1,179,648 pixels, window latches and capture data%s.\n",
                compute ? "Vulkan" : "software", trackChanges ? " while tracking changes" : "");
    return (directScenes > previousScenes) == compute;
}

void SetQuad(GPU3D& scene, u32 left, u32 top, u32 width, u32 height, u32 index = 0)
{
    auto& poly = scene.PolygonRAM[index];
    poly = {};
    poly.NumVertices = 4;
    poly.FacingView = true;
    poly.VBottom = 2;
    poly.YTop = top;
    poly.XTop = left;
    poly.YBottom = top + height;
    poly.XBottom = left + width;
    poly.Attr = (31 << 16) | ((index + 1) << 24);
    for (int j = 0; j < 4; ++j)
    {
        auto& vertex = scene.VertexRAM[index * 4 + j];
        vertex = {};
        poly.Vertices[j] = &vertex;
        vertex.FinalPosition[0] = j >= 2 ? left + width : left;
        vertex.FinalPosition[1] = (j == 1 || j == 2) ? top + height : top;
        vertex.HiresPosition[0] = vertex.FinalPosition[0] * 16;
        vertex.HiresPosition[1] = vertex.FinalPosition[1] * 16;
        vertex.TexCoords[0] = vertex.FinalPosition[0] * 16;
        vertex.TexCoords[1] = vertex.FinalPosition[1] * 16;
        for (int i = 0; i < 3; ++i)
            vertex.FinalColor[i] = 63 * 8;
        poly.FinalZ[j] = 500;
        poly.FinalW[j] = 0x100;
    }
    scene.RenderPolygonRAM[index] = &poly;
    scene.RenderNumPolygons = index + 1;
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

bool ReadScreens(const VulkanFrameSource& frame, u32 scale, std::vector<u32>& pixels)
{
    const u32 width = VulkanFrameSource::Width * scale;
    const u32 height = VulkanFrameSource::Height * scale;
    if (!frame.owner || frame.device != device.device || frame.image != lastScreenImage || frame.scale != scale ||
        lastScreenExtent.width != width || lastScreenExtent.height != height || lastScreenExtent.depth != 1)
    {
        std::fprintf(stderr, "Expected %ux GPU image (%ux%u, two R32_UINT layers), got %ux (%ux%u).\n",
                     scale, width, height, frame.scale, lastScreenExtent.width, lastScreenExtent.height);
        return false;
    }

    struct Readback
    {
        VkBuffer buffer {};
        VkDeviceMemory memory {};
        VkCommandPool pool {};
        VkFence fence {};
        void* mapped {};

        ~Readback()
        {
            if (mapped) vkUnmapMemory(device.device, memory);
            if (buffer) vkDestroyBuffer(device.device, buffer, nullptr);
            if (memory) vkFreeMemory(device.device, memory, nullptr);
            if (pool) vkDestroyCommandPool(device.device, pool, nullptr);
            if (fence) vkDestroyFence(device.device, fence, nullptr);
        }
    } readback;

    const size_t size = size_t(width) * height * VulkanFrameSource::Layers;
    VkBufferCreateInfo buffer {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = size * sizeof(u32);
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(device.device, &buffer, nullptr, &readback.buffer) != VK_SUCCESS)
        return false;
    VkMemoryRequirements requirements {};
    vkGetBufferMemoryRequirements(device.device, readback.buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memory {};
    vkGetPhysicalDeviceMemoryProperties(device.physicalDevice, &memory);
    constexpr auto HostCoherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    u32 type = 0;
    while (type < memory.memoryTypeCount && (!(requirements.memoryTypeBits & (1u << type)) ||
                                           (memory.memoryTypes[type].propertyFlags & HostCoherent) != HostCoherent))
        ++type;
    if (type == memory.memoryTypeCount)
        return false;
    VkMemoryAllocateInfo alloc {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = requirements.size;
    alloc.memoryTypeIndex = type;
    if (vkAllocateMemory(device.device, &alloc, nullptr, &readback.memory) != VK_SUCCESS ||
        vkBindBufferMemory(device.device, readback.buffer, readback.memory, 0) != VK_SUCCESS ||
        vkMapMemory(device.device, readback.memory, 0, VK_WHOLE_SIZE, 0, &readback.mapped) != VK_SUCCESS)
        return false;

    VkCommandPoolCreateInfo pool {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = device.queueFamily;
    VkFenceCreateInfo fence {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateCommandPool(device.device, &pool, nullptr, &readback.pool) != VK_SUCCESS ||
        vkCreateFence(device.device, &fence, nullptr, &readback.fence) != VK_SUCCESS)
        return false;
    VkCommandBufferAllocateInfo commands {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    commands.commandPool = readback.pool;
    commands.commandBufferCount = 1;
    VkCommandBuffer cmd {};
    VkCommandBufferBeginInfo begin {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkAllocateCommandBuffers(device.device, &commands, &cmd) != VK_SUCCESS ||
        vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS)
        return false;

    VkBufferImageCopy copy {};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, VulkanFrameSource::Layers};
    copy.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(cmd, frame.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
    VkMemoryBarrier barrier {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &barrier, 0, nullptr, 0, nullptr);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
        return false;
    VkSubmitInfo submit {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    if (vkQueueSubmit(device.queue, 1, &submit, readback.fence) != VK_SUCCESS)
        return false;
    if (vkWaitForFences(device.device, 1, &readback.fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
    {
        vkQueueWaitIdle(device.queue);
        return false;
    }
    const auto* data = static_cast<const u32*>(readback.mapped);
    pixels.assign(data, data + size);
    return true;
}

constexpr u32 ScreenWidth = VulkanFrameSource::Width;
constexpr u32 ScreenHeight = VulkanFrameSource::Height;
constexpr u32 NativePixels = ScreenWidth * ScreenHeight;

// Changes a single input of the compositor, which may or may not be visible.
void Mutate(GPU& gpu, u32 kind, u32 value)
{
    auto& e = value & 1 ? gpu.GPU2D_B : gpu.GPU2D_A;
    value >>= 1;
    const u32 bg = value & 3, pair = value & 1, bit = (value >> 2) & 31;
    auto write = [&](u32 bank) {
        // Sprites rarely use one particular color of an extended palette (F or I).
        const u32 bytes = bank == 5 || bank == 8 ? 512 : 1;
        for (u32 i = 0; i < bytes; ++i)
        {
            const u32 addr = ((value >> 2) + i) & gpu.VRAMMask[bank];
            gpu.VRAM[bank][addr] ^= 1 + (value & 0x7f);
            gpu.VRAMDirty[bank][addr / VRAMDirtyGranularity] = true;
        }
    };
    switch (kind)
    {
    case 0: e.DispCnt ^= 1u << bit; break;
    case 1: e.LayerEnable ^= 1u << (bit % 5); break;
    case 2: e.BGCnt[bg] ^= 1u << (value & 0x400 ? bit & 1 : bit & 15); break; // more often the priority
    case 3: e.BGXPos[bg] ^= 1u << (bit % 9); break;
    case 4: e.BGYPos[bg] ^= 1u << (bit % 9); break;
    case 5: e.BGXRefInternal[pair] ^= 1 << (bit % 18); break;
    case 6: e.BGYRefInternal[pair] ^= 1 << (bit % 18); break;
    case 7: e.BGRotA[pair] ^= 1 << (bit % 10); break;
    case 8: e.BGRotC[pair] ^= 1 << (bit % 10); break;
    case 9: e.Win0Coords[pair] ^= 1u << (bit & 7); break;
    case 10: e.Win1Coords[pair] ^= 1u << (bit & 7); break;
    case 11: e.WinCnt[bg] ^= 1u << (bit % 6); break;
    case 12: e.Win0Active ^= 1u << pair; break;
    case 13: e.Win1Active ^= 1u << pair; break;
    case 14: e.BlendCnt ^= 1u << (bit % 14); break;
    case 15: e.EVA ^= 1u << bg; break;
    case 16: e.EVB ^= 1u << bg; break;
    case 17: e.EVY ^= 1u << bg; break;
    case 18: e.BGMosaicSize[0] ^= 1u << bg; break;
    case 19: e.BGMosaicLine ^= 1u << (bit & 7); break;
    case 20: e.OBJMosaicSize[0] ^= 1u << bg; break;
    case 21: e.Enabled = !e.Enabled; break;
    case 22: e.ForcedBlank ^= 1; break;
    case 23: (e.Num ? gpu.MasterBrightnessB : gpu.MasterBrightnessA) ^= 1u << (bit < 5 ? bit : 14 + pair); break;
    case 24: gpu.ScreenSwap = !gpu.ScreenSwap; break;
    case 25: gpu.ScreensEnabled = !gpu.ScreensEnabled; break;
    case 26: gpu.GPU3D.RenderXPos ^= 1u << (bit % 9); break;
    case 27: gpu.Palette[1024 * e.Num + (value >> 2) % (value & 0x400 ? 2 : 1024)] ^= 1 + (value & 0x7e); break;
    case 28: gpu.DispFIFOBuffer[(value >> 2) & 255] ^= 1u << (bit & 15); break;
    case 29: gpu.CaptureCnt ^= 1u << (bit & 7); break;
    default: write(kind % 9); break;
    }
}

// States which random registers rarely have for a whole frame, and the inputs which matter
// for them.
constexpr u32 NewScene = 39, NoChange = 40;
constexpr u8 Relevant[][6] = {
    {0, 0, 2, 2, 14, NewScene}, // as configured, in addition to all of the other inputs
    {36, 37, 38, 30, 23, 0},    // VRAM display
    {28, 28, 28, 23, 0, 0},     // main memory display
    {25, 25, 25, 23, 0, 0},     // display off
    {23, 23, 23, 21, 24, 25},   // engine disabled
    {23, 23, 23, 22, 24, 25},   // forced blank
    {27, 27, 27, 26, 0, NewScene}, // only the 3D layer and the backdrop
    {2, 2, 2, 27, 1, NewScene}, // 3D with one background and sprites
};

void Specialize(GPU& gpu, u32 variant)
{
    if (!variant)
        return;
    gpu.ScreensEnabled = true;
    gpu.VRAMMap_LCDC = 15;
    for (auto* e : {&gpu.GPU2D_A, &gpu.GPU2D_B})
    {
        const u32 mode = variant == 3 ? 0 : variant < 3 && !e->Num ? variant + 1 : 1;
        e->DispCnt = (e->DispCnt & ~0x30000u) | (mode << 16);
        e->Enabled = variant != 4;
        e->ForcedBlank = variant == 5;
        if (variant < 6)
            continue;
        e->DispCnt = (e->DispCnt & ~0xe007u) | 8;
        e->LayerEnable = variant == 6 ? !e->Num : 0x13;
    }
}

// Equal content versions promise equal pixels. Compare every frame with the one before it on
// the GPU, while changing a single input at a time in all kinds of configurations.
bool TestContentVersions(bool compute, u32 scale)
{
    constexpr u32 Setups = 12;
    // Some lines of a setup write different values to the same address. That VRAM is never the
    // same for a whole frame, so there also have to be setups without writes.
    auto writes = [](u32 setup) { return setup >= 6; };
    const u32 pixels = 256 * 192 * scale * scale;
    auto nds = std::make_unique<NDS>();
    auto& gpu = nds->GPU;
    gpu.Reset();
    gpu.SetRenderer(CreateVulkanRenderer(*nds, {}, compute, scale));
    auto& vk = gpu.GetRenderer();
    if (VulkanRendererLevel(vk) != (compute ? 2 : 1))
        return false;
    Seed(gpu);

    std::mt19937 random(compute ? 91 : 17);
    u64 last[2] {};
    std::vector<u32> before, image;
    u32 kept = 0, same = 0, changed = 0, repeats = 0, repeated = 0, scenes = 0;
    auto draw = [&](u32 setup, u32 variant, u32 kind, u32 row, u32 value) {
        if (kind == NewScene)
            gpu.GPU3D.RenderClearAttr1 ^= 1u << (value % 5);
        gpu.GPU3D.RenderFrameIdentical = kind != NewScene;
        // Registers are configured again for each row, but memory keeps its contents.
        const bool everywhere = (value >> 31) && kind != 27 && kind < 30;
        vk.Start3DRendering();
        for (u32 y = 0; y < 192; ++y)
        {
            ConfigureLine(gpu, setup, y, writes(setup));
            Specialize(gpu, variant);
            if (kind < NewScene && (y == row || everywhere))
                Mutate(gpu, kind, value);
            vk.DrawSprites(y);
            vk.DrawScanline(y);
        }
        vk.VBlank();
        gpu.FinishFrame(263);
    };
    // Returns the screens with a new version, or a negative value on failure.
    auto check = [&](u32 setup, u32 kind) {
        u64 versions[2] {};
        VulkanFrameSource source {};
        before.swap(image);
        if (!GetVulkanFrameSource(vk, source) || !GetVulkanContentVersions(vk, versions) ||
            !versions[0] || !versions[1] || !ReadScreens(source, scale, image))
            return -1;
        int result = 0;
        for (u32 screen = 0; screen < 2 && !before.empty(); ++screen)
        {
            const bool equal = std::equal(image.data() + screen * pixels, image.data() + (screen + 1) * pixels,
                                          before.data() + screen * pixels);
            if (versions[screen] != last[screen])
            {
                result |= 1 << screen;
                ++(equal ? same : changed);
                scenes += kind == NewScene && !equal;
            }
            else if (equal)
                ++kept;
            else
            {
                std::fprintf(stderr, "Screen %u changed with input %u of setup %u, but kept its version.\n",
                             screen, kind, setup);
                return -1;
            }
        }
        std::copy(versions, versions + 2, last);
        return result;
    };

    // The versions aren't known without tracking, or if it was started during a frame.
    u64 unknown[2] {};
    draw(0, 0, NoChange, 0, 0);
    if (GetVulkanContentVersions(vk, unknown))
        return false;
    SetVulkanChangeTracking(vk, true);
    if (GetVulkanContentVersions(vk, unknown))
        return false;

    for (u32 setup = 0; setup < Setups; ++setup)
    {
        if (setup == 10) // displaced VCOUNT, always incomplete
            continue;
        // Setup 9 remaps VRAM on every line, which is slow.
        const u32 rounds = scale > 1 || setup == 9 ? 1 : 2;
        constexpr u32 Special = std::size(Relevant) * std::size(Relevant[0]);
        for (u32 i = 0; i < rounds * Special + NewScene; ++i)
        {
            const u32 variant = i < rounds * Special ? i % Special / std::size(Relevant[0]) : 0;
            const u32 kind = i < rounds * Special ? Relevant[variant][i % std::size(Relevant[0])] : i - rounds * Special;
            const u32 row = random() % 192, value = random();
            for (bool mutated : {false, true, false})
            {
                draw(setup, variant, mutated ? kind : NoChange, row, value);
                if (check(setup, kind) < 0)
                    return false;
                // Nothing at all is different in an exact repeat.
                if (writes(setup) || mutated || i % 16)
                    continue;
                for (u32 n = 0; n < 2; ++n)
                {
                    draw(setup, variant, NoChange, 0, 0);
                    const int screens = check(setup, NoChange);
                    if (screens < 0)
                        return false;
                    repeats += n;
                    repeated += n && !screens;
                }
            }
        }
    }
    std::printf("%ux content versions with %s 3D: %u kept with equal pixels, %u new with different ones (%u by a new scene), "
                "%u new without a visible change. %u of %u exact repeats recognized.\n",
                scale, compute ? "Vulkan" : "software", kept, changed, scenes, same, repeated, repeats);

    // Neither an incomplete frame nor another renderer has versions.
    vk.DrawScanline(0);
    gpu.VCount = 0;
    gpu.FinishFrame(263);
    if (GetVulkanContentVersions(vk, unknown))
        return false;
    SetVulkanChangeTracking(vk, false);
    gpu.SetRenderer(nullptr);
    SetVulkanChangeTracking(gpu.GetRenderer(), true);
    return !GetVulkanContentVersions(gpu.GetRenderer(), unknown) && kept && changed && (scenes || !compute) &&
           repeats && repeated == repeats;
}

constexpr u32 Red = 0xffff0000u, Green = 0xff00ff00u, Blue = 0xff0000ffu, Yellow2D = 0xfffbfb00u;
constexpr u32 RedBlended = 0xff82007du, GreenBlended = 0xff00827du;
constexpr u16 CaptureSentinel = 0x5aa5;

void ConfigureScaledScreens(GPU& gpu)
{
    gpu.ScreensEnabled = true;
    auto& main = gpu.GPU2D_A;
    main.Enabled = true;
    main.DispCnt = 0x11118; // regular display, 3D BG0 and 1D OBJ tiles
    main.LayerEnable = 17;
    main.OBJEnable = true;
    main.BGCnt[0] = 1;
    main.BlendCnt = 0x0100; // blend the semi-transparent OBJ with BG0, half each
    main.EVA = main.EVB = 8;

    auto* oam = reinterpret_cast<u16*>(gpu.OAM);
    for (u32 i = 0; i < 128; ++i)
        oam[4 * i] = 0x0200;
    oam[0] = 0x0400 | 88;
    oam[1] = 0x4000 | 104;
    oam[2] = 0;
    std::fill_n(gpu.VRAM_B, 128, 0x11); // solid 16x16 sprite, palette index 1
    std::fill_n(gpu.VRAMMap_AOBJ, std::size(gpu.VRAMMap_AOBJ), 2);
    gpu.VRAMDirty[1][0] = true;
    auto* palette = reinterpret_cast<u16*>(gpu.Palette);
    palette[256 + 1] = 0x7c00;
    palette[512] = 0x03ff;

    gpu.GPU2D_B.Enabled = true;
    gpu.GPU2D_B.DispCnt = 0x10000;
    gpu.GPU2D_B.LayerEnable = 0;
    gpu.VRAMMap_LCDC = 1;
    gpu.CaptureCnt = 0x81300000u; // native 256x192, source A raw 3D to bank A
    gpu.GPU3D.RenderDispCnt = 0; // opaque samples with no DS edge antialiasing
    gpu.GPU3D.RenderClearAttr1 = 0x1f03e0;
    gpu.GPU3D.RenderClearAttr2 = 0x7fff;
}

void SetScaledTriangle(GPU3D& scene, u32 fraction)
{
    SetQuad(scene, 24, 20, 144, 120);
    scene.PolygonRAM[0].NumVertices = 3;
    for (u32 j = 0; j < 3; ++j)
    {
        auto& vertex = scene.VertexRAM[j];
        vertex.HiresPosition[0] += fraction;
        vertex.FinalColor[1] = vertex.FinalColor[2] = 0;
    }
    scene.RenderFrameIdentical = false;
}

bool RenderScaledFrame(GPU& gpu, u32 scale, std::vector<u32>& image, u16 firstCapturePixel = 0x83e0)
{
    auto& renderer = gpu.GetRenderer();
    auto* capture = reinterpret_cast<u16*>(gpu.VRAM_A);
    if (gpu.CaptureEnable)
        std::fill_n(capture, sizeof(gpu.VRAM_A) / sizeof(u16), CaptureSentinel);
    renderer.Start3DRendering();
    for (u32 y = 0; y < ScreenHeight; ++y)
    {
        gpu.VCount = y;
        renderer.DrawSprites(y);
        renderer.DrawScanline(y);
        // Each native guest row must be available at the end of its callback.
        if (gpu.CaptureEnable && (capture[y * ScreenWidth] != firstCapturePixel ||
                                  capture[(y + 1) * ScreenWidth] != CaptureSentinel))
        {
            std::fprintf(stderr, "%ux capture was not written synchronously at row %u.\n", scale, y);
            return false;
        }
    }
    renderer.VBlank();
    gpu.FinishFrame(263);
    VulkanFrameSource frame {};
    return GetVulkanFrameSource(renderer, frame) && ReadScreens(frame, scale, image);
}

bool CheckTransparentCapture(GPU& gpu, u32 scale, std::vector<u32>& image)
{
    const auto* capture = reinterpret_cast<const u16*>(gpu.VRAM_A);
    const u32 width = ScreenWidth * scale, area = scale * scale;
    gpu.ScreenSwap = false;
    gpu.GPU2D_A.LayerEnable = 1;
    gpu.GPU3D.RenderClearAttr1 = 0x7c00; // transparent blue under an opaque red triangle
    SetScaledTriangle(gpu.GPU3D, 15);
    if (!RenderScaledFrame(gpu, scale, image, 0x7c00))
        return false;

    const auto* live = image.data() + NativePixels * area;
    u32 partial = 0;
    for (u32 y = 0; y < ScreenHeight; ++y)
    {
        for (u32 x = 0; x < ScreenWidth; ++x)
        {
            u32 red = 0;
            for (u32 sy = 0; sy < scale; ++sy)
            {
                for (u32 sx = 0; sx < scale; ++sx)
                {
                    const u32 color = live[(y * scale + sy) * width + x * scale + sx];
                    if (color != Red && color != 0xff000000u)
                    {
                        std::fprintf(stderr, "%ux transparent 3D sample unexpectedly showed color %08x.\n", scale, color);
                        return false;
                    }
                    red += color == Red;
                }
            }
            const u32 alpha = (red * 31 + area / 2) / area;
            const u32 expected = (red ? 0x001fu : 0x7c00u) | (alpha ? 0x8000u : 0);
            if (capture[y * ScreenWidth + x] != expected)
            {
                std::fprintf(stderr, "%ux alpha-weighted capture at (%u,%u) expected %04x, got %04x.\n",
                             scale, x, y, expected, capture[y * ScreenWidth + x]);
                return false;
            }
            partial += red && red < area;
        }
    }
    std::printf("%ux raw 3D capture alpha-weighted %u partial pixels, omitting the transparent clear RGB in mixed pixels.\n",
                scale, partial);
    return partial != 0;
}

bool TestScaledScreens()
{
    std::vector<u32> native;
    for (u32 scale : {1u, 2u, 4u, 8u})
    {
        auto nds = std::make_unique<NDS>();
        auto& gpu = nds->GPU;
        gpu.Reset();
        gpu.SetRenderer(CreateVulkanRenderer(*nds, {}, true, scale));
        ConfigureScaledScreens(gpu);
        gpu.CaptureEnable = true;
        const auto* capture = reinterpret_cast<const u16*>(gpu.VRAM_A);
        const u32 width = ScreenWidth * scale;
        const u32 area = scale * scale;
        const u32 plane = NativePixels * area;
        std::vector<u32> first;
        std::vector<u32> image;
        for (u32 pass = 0; pass < 2; ++pass)
        {
            gpu.ScreenSwap = pass == 0;
            SetScaledTriangle(gpu.GPU3D, pass ? 15 : 1);
            if (!RenderScaledFrame(gpu, scale, image))
            {
                std::fprintf(stderr, "No %ux image for routing pass %u.\n", scale, pass);
                return false;
            }
            const u32* live = image.data() + pass * plane;
            const u32* sub = image.data() + (pass ^ 1) * plane;
            if (!std::all_of(sub, sub + plane, [](u32 color) { return color == Yellow2D; }))
            {
                std::fprintf(stderr, "%ux routed native 2D layer differs on pass %u.\n", scale, pass);
                return false;
            }
            SoftwareFrame cpu {};
            if (!gpu.GetSoftwareFrame(cpu) || cpu.planes[pass][92 * ScreenWidth + 106] != RedBlended ||
                cpu.planes[pass][92 * ScreenWidth + 118] != GreenBlended ||
                cpu.planes[pass ^ 1][NativePixels - 1] != Yellow2D ||
                (scale == 1 && !std::equal(live, live + plane, cpu.planes[pass])))
            {
                std::fprintf(stderr, "%ux native CPU frame or sprite blending differs on pass %u.\n", scale, pass);
                return false;
            }
            if (scale == 1 && !pass)
                native.assign(live, live + plane);

            u32 mixed = 0, mixedSprite = 0, different = 0, moved = 0;
            for (u32 y = 0; y < ScreenHeight; ++y)
            {
                for (u32 x = 0; x < ScreenWidth; ++x)
                {
                    const bool sprite = x >= 104 && x < 120 && y >= 88 && y < 104;
                    const u32 red = sprite ? RedBlended : Red;
                    const u32 green = sprite ? GreenBlended : Green;
                    u32 countRed = 0;
                    for (u32 sy = 0; sy < scale; ++sy)
                    {
                        for (u32 sx = 0; sx < scale; ++sx)
                        {
                            const u32 index = (y * scale + sy) * width + x * scale + sx;
                            const u32 color = live[index];
                            if (color != red && color != green)
                            {
                                std::fprintf(stderr, "%ux pass %u unexpected screen sample at (%u,%u) + (%u,%u): %08x\n",
                                             scale, pass, x, y, sx, sy, color);
                                return false;
                            }
                            countRed += color == red;
                            different += color != native[y * ScreenWidth + x];
                            moved += pass && color != first[index];
                        }
                    }
                    if (countRed && countRed != area)
                        (sprite ? mixedSprite : mixed)++;

                    // Opaque red/green samples have equal resolve weights.
                    // Recover the unblended colors within the sprite's native
                    // footprint too, since raw 3D capture must omit the OBJ.
                    const u32 r = (countRed * 63 + area / 2) / area;
                    const u32 g = ((area - countRed) * 63 + area / 2) / area;
                    const u32 expected = 0x8000u | (r >> 1) | ((g >> 1) << 5);
                    if (capture[y * ScreenWidth + x] != expected)
                    {
                        std::fprintf(stderr, "%ux raw 3D capture at (%u,%u) expected %04x, got %04x.\n",
                                     scale, x, y, expected, capture[y * ScreenWidth + x]);
                        return false;
                    }
                    const auto expand = [](u32 value) { return (value << 2) | (value >> 4); };
                    const u32 cpuRed = sprite ? (r + 1) / 2 : r;
                    const u32 cpuGreen = sprite ? (g + 1) / 2 : g;
                    const u32 expectedCpu = 0xff000000u | (expand(cpuRed) << 16) | (expand(cpuGreen) << 8) |
                                            (sprite ? 0x7du : 0u);
                    if (cpu.planes[pass][y * ScreenWidth + x] != expectedCpu)
                    {
                        std::fprintf(stderr, "%ux native screen at (%u,%u) expected %08x, got %08x.\n",
                                     scale, x, y, expectedCpu, cpu.planes[pass][y * ScreenWidth + x]);
                        return false;
                    }
                }
            }
            if (!std::all_of(capture + NativePixels, capture + sizeof(gpu.VRAM_A) / sizeof(u16),
                             [](u16 value) { return value == CaptureSentinel; }) ||
                (scale == 1 ? (mixed || mixedSprite || different) : (!mixed || !mixedSprite || !different)))
                return false;
            if (pass && ((moved != 0) != (scale > 1)))
            {
                std::fprintf(stderr, "%ux fractional movement changed %u output pixels.\n", scale, moved);
                return false;
            }
            if (!pass)
                first.assign(live, live + plane);
            std::printf("%ux GPU image %ux%u x2, LCD %u has %u covered edge blocks (%u under OBJ), "
                        "%u samples different from nearest 1x, %u changed by fractional motion.\n",
                        scale, width, ScreenHeight * scale, pass, mixed, mixedSprite, different, moved);
        }

        Vulkan3DStats stats {};
        if (scale == 8)
        {
            if (!CheckTransparentCapture(gpu, scale, image))
                return false;
            auto& scene = gpu.GPU3D;
            gpu.CaptureEnable = false;
            gpu.GPU2D_A.LayerEnable = 1;
            scene.RenderXPos = 511; // signed -1, first native column has no 3D sample
            SetQuad(scene, 0, 0, ScreenWidth, ScreenHeight);
            SetQuad(scene, 0, 0, ScreenWidth, ScreenHeight, 1);
            for (u32 j = 4; j < 8; ++j)
            {
                scene.VertexRAM[j].FinalColor[0] = scene.VertexRAM[j].FinalColor[1] = 0;
                scene.PolygonRAM[1].FinalZ[j - 4] = 300;
            }
            // Both full-screen polygons share a raster variant. At 8x each
            // touches 49,152 raster tiles, so one dispatch must cover 98,304.
            if (!RenderScaledFrame(gpu, scale, image) || !GetVulkan3DStats(gpu.GetRenderer(), stats) ||
                stats.peakWorkTiles < 98304)
            {
                std::fprintf(stderr, "8x raster dispatch did not cover all work items (%u reported).\n", stats.peakWorkTiles);
                return false;
            }
            for (u32 y = 0; y < ScreenHeight * scale; ++y)
            {
                const u32* line = image.data() + plane + y * width;
                if (!std::all_of(line, line + scale, [](u32 color) { return color == 0xff000000u; }) ||
                    !std::all_of(line + scale, line + width, [](u32 color) { return color == Blue; }))
                {
                    std::fprintf(stderr, "8x depth/scroll stress image differs at row %u.\n", y);
                    return false;
                }
            }
            std::printf("8x dispatched %u work tiles with peak allocation %llu buffer bytes, "
                        "span capacity %u, work-tile capacity %u.\n", stats.peakWorkTiles,
                        static_cast<unsigned long long>(stats.peakBufferBytes), stats.spanCapacity, stats.workTileCapacity);
        }
        if (VulkanRendererLevel(gpu.GetRenderer()) != 2 || !GetVulkan3DStats(gpu.GetRenderer(), stats) ||
            stats.requestedScale != scale || stats.scale != scale)
        {
            std::fprintf(stderr, "Unexpected downgrade from requested %ux compute 3D (actual %ux).\n", scale, stats.scale);
            return false;
        }
    }
    return true;
}

bool TestScaledImageFallback()
{
    auto nds = std::make_unique<NDS>();
    auto& gpu = nds->GPU;
    gpu.Reset();
    const unsigned before = rejectedScaledScreens;
    rejectScaledScreen = true;
    gpu.SetRenderer(CreateVulkanRenderer(*nds, {}, true, 8));
    rejectScaledScreen = false;
    ConfigureScaledScreens(gpu);
    gpu.ScreenSwap = true;
    gpu.CaptureEnable = false;
    SetScaledTriangle(gpu.GPU3D, 1);
    std::vector<u32> image;
    SoftwareFrame cpu {};
    Vulkan3DStats stats {};
    if (rejectedScaledScreens == before || VulkanRendererLevel(gpu.GetRenderer()) != 2 ||
        !GetVulkan3DStats(gpu.GetRenderer(), stats) || stats.requestedScale != 8 || stats.scale != 1 ||
        !RenderScaledFrame(gpu, 1, image) ||
        !gpu.GetSoftwareFrame(cpu) || !std::equal(image.data(), image.data() + NativePixels, cpu.planes[0]) ||
        !std::equal(image.data() + NativePixels, image.data() + 2 * NativePixels, cpu.planes[1]))
    {
        std::fprintf(stderr, "Scaled image allocation failure did not render coherent 1x GPU and CPU frames.\n");
        return false;
    }
    std::puts("Scaled compositor allocation failure recovered with native Vulkan compute and two native GPU layers.");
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

// The core tells which screen has the 3D layer, and whether the next frame has a new scene.
bool TestFrameContent()
{
    auto nds = std::make_unique<NDS>();
    nds->Reset();
    nds->Start();
    auto& gpu = nds->GPU;
    struct Callback
    {
        GPU& gpu;
        FrameContent content;
        bool called = false, valid = false;
    };
    // Without VBlank, the frame ends early, like for a guest which writes VCOUNT.
    auto run = [&](bool swap, bool flush, u32 display, FrameContent& content, bool vblank = true) {
        gpu.SetPowerCnt(0x020f | (swap ? 0x8000 : 0));
        nds->PowerControl9 = 0x020f | (swap ? 0x8000 : 0);
        gpu.GPU2D_A.DispCnt = display;
        gpu.GPU3D.FlushRequest = flush;
        Callback state {gpu, {}};
        gpu.SetFrameReadyCallback([](void* data, u64) {
            auto& state = *static_cast<Callback*>(data);
            state.called = true;
            state.valid = state.gpu.GetFrameContent(state.content);
        }, &state);
        gpu.StartFrame();
        FrameContent stale;
        if (gpu.GetFrameContent(stale))
            return false;
        for (u32 row = 0; row < (vblank ? 192u : 100u); ++row)
        {
            nds->CancelEvent(Event_LCD);
            gpu.StartHBlank(row);
            nds->CancelEvent(Event_LCD);
            gpu.StartScanline(row + 1);
        }
        nds->CancelEvent(Event_LCD);
        gpu.FinishFrame(263);
        // The answer is the same for the early callback and at the end of the frame.
        const bool valid = gpu.GetFrameContent(content);
        return vblank ? valid && state.called && state.valid && state.content.Screens3D == content.Screens3D &&
                        state.content.SceneFollows == content.SceneFollows
                      : !valid && !state.called;
    };

    constexpr u32 With3D = 0x10108, Without3D = 0x10100, Blank = 0x10188, VRAMDisplay = 0x20108;
    FrameContent content;
    bool ok = run(true, true, With3D, content); // settles the display enables
    ok = ok && run(true, true, With3D, content) && content.Screens3D == 1 && content.SceneFollows;
    ok = ok && run(true, false, With3D, content) && content.Screens3D == 1 && !content.SceneFollows;
    ok = ok && run(false, false, With3D, content) && content.Screens3D == 2 && !content.SceneFollows;
    ok = ok && run(true, true, Without3D, content) && content.Screens3D == 0 && content.SceneFollows;
    ok = ok && run(true, false, Blank, content) && content.Screens3D == 0;
    ok = ok && run(true, false, VRAMDisplay, content) && content.Screens3D == 0;
    // A fog color change without new geometry still renders a new scene.
    gpu.GPU3D.FogColor ^= 1;
    ok = ok && run(true, false, With3D, content) && content.SceneFollows;
    ok = ok && run(true, false, With3D, content, false);
    ok = ok && run(true, false, With3D, content) && !content.SceneFollows;
    // The guest sleeps, so nothing new is drawn.
    const auto lastFrame = gpu.GetPresentationFrameId();
    gpu.BlankFrame();
    ok = ok && gpu.GetPresentationFrameId() == lastFrame && !gpu.GetFrameContent(content);
    ok = ok && run(true, false, With3D, content);
    gpu.Reset();
    ok = ok && !gpu.GetFrameContent(content);
    if (ok)
        std::puts("Frame content followed screen swaps, scene flushes, blank screens, skipped VBlanks and sleep.");
    return ok;
}

bool Test3DFallback()
{
    auto nds = std::make_unique<NDS>();
    auto& gpu = nds->GPU;
    for (bool deferred : {false, true})
    {
        gpu.Reset();
        const u32 scale = deferred ? 8 : 1;
        gpu.SetRenderer(CreateVulkanRenderer(*nds, {}, true, scale));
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
        VulkanFrameSource frame {};
        std::vector<u32> image;
        if (!GetVulkanFrameSource(renderer, frame) || !ReadScreens(frame, scale, image) ||
            !std::all_of(image.data(), image.data() + NativePixels * scale * scale,
                         [](u32 color) { return color == Red; }))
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

int main(int argc, char** argv)
{
    // Pass one of these names to only run a part of the checks, for example in parallel.
    auto selected = [&](const char* part) { return argc < 2 || !std::strcmp(argv[1], part); };
    bool ok = InitDevice();
    if (selected("content-software"))
        ok = ok && TestContentVersions(false, 1) && TestFrameContent();
    if (selected("content-compute"))
        ok = ok && TestLines(true, true) && TestContentVersions(true, 1);
    if (selected("content-scaled"))
        ok = ok && TestContentVersions(true, 4);
    if (selected("render"))
        ok = ok && TestLines(false) && TestLines(true) && TestCaptureReuse() && TestAlternating3D() &&
             TestHandoff() && TestEarlyPublication() && Test3DFallback() && TestVulkan3D(device) &&
             TestScaledScreens() && TestScaledImageFallback();
    ShutdownDevice();
    std::printf("%s, %u Vulkan validation errors\n", ok ? "PASS" : "FAIL", validationErrors.load());
    return !ok || validationErrors.load() != 0;
}
