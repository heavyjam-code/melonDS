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

#include "Vulkan2D.h"
#include "Vulkan2DChanges.h"
#include "Vulkan2DState.h"
#include "Vulkan2D_comp.h"
#include "Vulkan3D.h"
#include "VulkanDeviceView.h"

#include "GPU_Soft.h"
#include "LatencyTrace.h"
#include "NDS.h"
#include "Platform.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <iterator>
#include <new>
#include <optional>
#include <utility>

namespace melonDS
{
namespace Vulkan2D
{
constexpr u32 Width = SoftwareFrame::Width;
constexpr u32 Height = SoftwareFrame::Height;
constexpr u32 PlaneBytes = Width * Height * sizeof(u32);
constexpr u32 PageBytes = VRAMDirtyGranularity;
constexpr u32 PoolBytes = 8 * 1024 * 1024;
constexpr u32 BankBytes = VK2D_BANK_WORDS * sizeof(u32);
constexpr u32 InputBytes = VK2D_LINES * sizeof(Scanline2D) + BankBytes + PoolBytes;
// The texture mirror expands each 16-bit capture pixel to 32 bits. Two
// native screen planes follow it in the same device-local storage buffer.
constexpr u32 MirrorBytes = 2 * BankBytes;
constexpr u32 ResultBytes = MirrorBytes + 2 * PlaneBytes;
static_assert(PageBytes == VK2D_PAGE_BYTES);
static_assert(VK2D_LINES == 2 * Height);

#define VK2D_FUNCTIONS(X) \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) X(AllocateMemory) X(FreeMemory) \
    X(MapMemory) X(UnmapMemory) X(FlushMappedMemoryRanges) X(InvalidateMappedMemoryRanges) \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) \
    X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateComputePipelines) X(DestroyPipeline) X(CreateCommandPool) X(DestroyCommandPool) \
    X(AllocateCommandBuffers) X(ResetCommandPool) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdPipelineBarrier) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdDispatch) \
    X(CmdCopyBuffer) X(CreateFence) X(DestroyFence) X(ResetFences) X(WaitForFences) X(QueueSubmit)

struct HostBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* data = nullptr;
    bool coherent = false;
};

// A failed create/map call can leave its output undefined. Only keep valid
// handles for cleanup when a partial initialization retries at a lower scale.
template<typename T>
bool Created(VkResult result, T& handle)
{
    if (result != VK_SUCCESS)
        handle = {};
    return result == VK_SUCCESS;
}

// A window may still be copying the last image when the renderer changes.
// The presenter retires this token before destroying its device. Holding the
// device owner here would create a reference cycle through the window slots.
struct ScreenImage
{
    VkDevice device {};
    VkImage image {};
    VkDeviceMemory memory {};
    PFN_vkDestroyImage destroy {};
    PFN_vkFreeMemory release {};

    ~ScreenImage()
    {
        if (image) destroy(device, image, nullptr);
        if (memory) release(device, memory, nullptr);
    }
};

// A single fence retires exactly this batch, including its native readback.
// All resources are allocated at startup. Partial initialization is destructible.
class Compositor
{
public:
    explicit Compositor(const VulkanDeviceView& shared) : view(shared), device(shared.device) {}
    ~Compositor();
    Compositor(const Compositor&) = delete;
    Compositor& operator=(const Compositor&) = delete;

    bool Init(u32 scale);
    bool Dispatch(u32 first, u32 rows, const VkDescriptorBufferInfo& scene,
                  const VkDescriptorBufferInfo& scaledScene);
    bool Finish();
    VulkanFrameSource FrameSource() const { return {device, screens, imageOwner, screenScale}; }
    Scanline2D* Lines() const { return static_cast<Scanline2D*>(input.data); }
    u8* OriginalBank() const { return reinterpret_cast<u8*>(Lines() + VK2D_LINES); }
    u8* Pages() const { return OriginalBank() + BankBytes; }
    VkBuffer CaptureBuffer() const { return results; }
    const u32* Plane(u32 index) const { return static_cast<const u32*>(output.data) + index * Width * Height; }

private:
    bool Allocate(const VkMemoryRequirements& req, VkDeviceMemory& memory, HostBuffer* host);
    bool CreateHostBuffer(HostBuffer& host, VkDeviceSize bytes, VkBufferUsageFlags usage);
    bool CreateScreens();
    bool CreatePipeline();

    const VulkanDeviceView& view;
    VkDevice device;
    VkPhysicalDeviceMemoryProperties memoryProperties {};
    HostBuffer input, output;
    VkBuffer results = VK_NULL_HANDLE;
    VkDeviceMemory resultMemory = VK_NULL_HANDLE;
    u32 screenScale = 1;
    VkImage screens = VK_NULL_HANDLE;
    std::shared_ptr<ScreenImage> imageOwner;
    VkImageView screenView = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool submitted = false, initialized = false;

#define VK2D_DECLARE(name) PFN_vk##name name = nullptr;
    VK2D_FUNCTIONS(VK2D_DECLARE)
#undef VK2D_DECLARE
};

Compositor::~Compositor()
{
    if (submitted)
        WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
    if (fence) DestroyFence(device, fence, nullptr);
    if (commandPool) DestroyCommandPool(device, commandPool, nullptr);
    if (pipeline) DestroyPipeline(device, pipeline, nullptr);
    if (pipelineLayout) DestroyPipelineLayout(device, pipelineLayout, nullptr);
    if (descriptorPool) DestroyDescriptorPool(device, descriptorPool, nullptr);
    if (setLayout) DestroyDescriptorSetLayout(device, setLayout, nullptr);
    if (screenView) DestroyImageView(device, screenView, nullptr);
    imageOwner.reset();
    if (results) DestroyBuffer(device, results, nullptr);
    if (resultMemory) FreeMemory(device, resultMemory, nullptr);
    for (HostBuffer* host : {&input, &output})
    {
        if (host->data) UnmapMemory(device, host->memory);
        if (host->buffer) DestroyBuffer(device, host->buffer, nullptr);
        if (host->memory) FreeMemory(device, host->memory, nullptr);
    }
}

bool Compositor::Allocate(const VkMemoryRequirements& req, VkDeviceMemory& memory, HostBuffer* host)
{
    const VkMemoryPropertyFlags preferred = host ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT
                                                  : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    for (bool prefer : {true, false})
    {
        for (u32 i = 0; i < memoryProperties.memoryTypeCount; ++i)
        {
            if (!(req.memoryTypeBits & (1u << i)))
                continue;
            auto flags = memoryProperties.memoryTypes[i].propertyFlags;
            if (host && !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
                continue;
            if (bool(flags & preferred) != prefer)
                continue;

            VkMemoryAllocateInfo info {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            info.allocationSize = req.size;
            info.memoryTypeIndex = i;
            if (Created(AllocateMemory(device, &info, nullptr, &memory), memory))
            {
                if (host)
                    host->coherent = (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
                return true;
            }
        }
    }
    return false;
}

bool Compositor::CreateHostBuffer(HostBuffer& host, VkDeviceSize bytes, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo info {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = bytes;
    info.usage = usage;
    if (!Created(CreateBuffer(device, &info, nullptr, &host.buffer), host.buffer))
        return false;
    VkMemoryRequirements req {};
    GetBufferMemoryRequirements(device, host.buffer, &req);
    return Allocate(req, host.memory, &host) &&
           BindBufferMemory(device, host.buffer, host.memory, 0) == VK_SUCCESS &&
           Created(MapMemory(device, host.memory, 0, VK_WHOLE_SIZE, 0, &host.data), host.data);
}

bool Compositor::CreateScreens()
{
    imageOwner = std::make_shared<ScreenImage>();
    imageOwner->device = device;
    imageOwner->destroy = DestroyImage;
    imageOwner->release = FreeMemory;
    VkImageCreateInfo info {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = VK_FORMAT_R32_UINT;
    info.extent = {Width * screenScale, Height * screenScale, 1};
    info.mipLevels = 1;
    info.arrayLayers = 2;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (CreateImage(device, &info, nullptr, &screens) != VK_SUCCESS)
        return false;
    imageOwner->image = screens;
    VkMemoryRequirements req {};
    GetImageMemoryRequirements(device, screens, &req);
    if (!Allocate(req, imageOwner->memory, nullptr) ||
        BindImageMemory(device, screens, imageOwner->memory, 0) != VK_SUCCESS)
        return false;

    VkImageViewCreateInfo imageView {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    imageView.image = screens;
    imageView.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    imageView.format = info.format;
    imageView.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2};
    return Created(CreateImageView(device, &imageView, nullptr, &screenView), screenView);
}

bool Compositor::CreatePipeline()
{
    VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo layout {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layout.bindingCount = std::size(bindings);
    layout.pBindings = bindings;
    if (!Created(CreateDescriptorSetLayout(device, &layout, nullptr, &setLayout), setLayout))
        return false;

    VkDescriptorPoolSize types[] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
    };
    VkDescriptorPoolCreateInfo pool {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = 1;
    pool.poolSizeCount = 2;
    pool.pPoolSizes = types;
    if (!Created(CreateDescriptorPool(device, &pool, nullptr, &descriptorPool), descriptorPool))
        return false;

    VkDescriptorSetAllocateInfo alloc {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = descriptorPool;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &setLayout;
    if (AllocateDescriptorSets(device, &alloc, &set) != VK_SUCCESS)
        return false;

    VkDescriptorBufferInfo data {input.buffer, 0, InputBytes};
    VkDescriptorBufferInfo resultData {results, 0, ResultBytes};
    VkDescriptorImageInfo image {VK_NULL_HANDLE, screenView, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[std::size(bindings)] {};
    for (u32 i = 0; i < std::size(writes); ++i)
    {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = bindings[i].descriptorType;
    }
    writes[0].pBufferInfo = &data;
    writes[1].pImageInfo = &image;
    writes[2].pBufferInfo = &data; // valid unused binding with software 3D
    writes[3].pBufferInfo = &resultData;
    writes[4].pBufferInfo = &data;
    UpdateDescriptorSets(device, std::size(writes), writes, 0, nullptr);

    VkPipelineLayoutCreateInfo pipelineInfo {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineInfo.setLayoutCount = 1;
    pipelineInfo.pSetLayouts = &setLayout;
    if (!Created(CreatePipelineLayout(device, &pipelineInfo, nullptr, &pipelineLayout), pipelineLayout))
        return false;
    VkShaderModuleCreateInfo shader {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    shader.codeSize = sizeof(kVulkan2DComp);
    shader.pCode = kVulkan2DComp;
    VkShaderModule module = VK_NULL_HANDLE;
    if (CreateShaderModule(device, &shader, nullptr, &module) != VK_SUCCESS)
        return false;
    VkComputePipelineCreateInfo compute {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    compute.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    compute.stage.module = module;
    compute.stage.pName = "main";
    const VkSpecializationMapEntry entry {0, 0, sizeof(screenScale)};
    const VkSpecializationInfo specialization {1, &entry, sizeof(screenScale), &screenScale};
    compute.stage.pSpecializationInfo = &specialization;
    compute.layout = pipelineLayout;
    auto result = CreateComputePipelines(device, view.pipelineCache, 1, &compute, nullptr, &pipeline);
    DestroyShaderModule(device, module, nullptr);
    return result == VK_SUCCESS;
}

bool Compositor::Init(u32 scale)
{
    screenScale = scale;
#define VK2D_LOAD(name) \
    name = reinterpret_cast<PFN_vk##name>(view.getDeviceProcAddr(device, "vk" #name)); \
    if (!name) return false;
    VK2D_FUNCTIONS(VK2D_LOAD)
#undef VK2D_LOAD
#undef VK2D_FUNCTIONS

    auto getMemory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        view.getInstanceProcAddr(view.instance, "vkGetPhysicalDeviceMemoryProperties"));
    auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        view.getInstanceProcAddr(view.instance, "vkGetPhysicalDeviceProperties"));
    auto getFormat = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(
        view.getInstanceProcAddr(view.instance, "vkGetPhysicalDeviceFormatProperties"));
    if (!getMemory || !getProperties || !getFormat)
        return false;
    VkPhysicalDeviceProperties properties {};
    VkFormatProperties format {};
    getMemory(view.physicalDevice, &memoryProperties);
    getProperties(view.physicalDevice, &properties);
    getFormat(view.physicalDevice, VK_FORMAT_R32_UINT, &format);
    constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    if ((format.optimalTilingFeatures & required) != required ||
        properties.limits.maxImageDimension2D < Width * screenScale ||
        properties.limits.maxStorageBufferRange < InputBytes)
        return false;

    VkBufferCreateInfo result {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    result.size = ResultBytes;
    result.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (!Created(CreateBuffer(device, &result, nullptr, &results), results))
        return false;
    VkMemoryRequirements req {};
    GetBufferMemoryRequirements(device, results, &req);
    if (!Allocate(req, resultMemory, nullptr) ||
        BindBufferMemory(device, results, resultMemory, 0) != VK_SUCCESS ||
        !CreateHostBuffer(input, InputBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
        !CreateHostBuffer(output, 2 * PlaneBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT) ||
        !CreateScreens() || !CreatePipeline())
        return false;

    VkCommandPoolCreateInfo pool {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = view.queueFamily;
    if (!Created(CreateCommandPool(device, &pool, nullptr, &commandPool), commandPool))
        return false;
    VkCommandBufferAllocateInfo alloc {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = commandPool;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    VkFenceCreateInfo fenceInfo {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    return AllocateCommandBuffers(device, &alloc, &cmd) == VK_SUCCESS &&
           Created(CreateFence(device, &fenceInfo, nullptr, &fence), fence);
}

bool Compositor::Dispatch(u32 first, u32 rows, const VkDescriptorBufferInfo& scene,
                          const VkDescriptorBufferInfo& scaledScene)
{
    assert(!submitted && rows > 0 && first + rows <= Height);
    VkMappedMemoryRange range {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = input.memory;
    range.size = VK_WHOLE_SIZE;
    if (!input.coherent && FlushMappedMemoryRanges(device, 1, &range) != VK_SUCCESS)
        return false;

    const VkDescriptorBufferInfo fallback {input.buffer, 0, PlaneBytes};
    VkWriteDescriptorSet writes[2] {};
    for (auto& write : writes)
    {
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = set;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    writes[0].dstBinding = 2;
    writes[0].pBufferInfo = scene.buffer ? &scene : &fallback;
    writes[1].dstBinding = 4;
    writes[1].pBufferInfo = scene.buffer ? &scaledScene : &fallback;
    UpdateDescriptorSets(device, std::size(writes), writes, 0, nullptr);

    VkCommandBufferBeginInfo begin {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (ResetCommandPool(device, commandPool, 0) != VK_SUCCESS ||
        BeginCommandBuffer(cmd, &begin) != VK_SUCCESS)
        return false;

    VkImageMemoryBarrier barrier {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = screens;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2};
    barrier.oldLayout = initialized ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.srcAccessMask = initialized ? VK_ACCESS_TRANSFER_READ_BIT : 0;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    // The scene may have been submitted by the previous line-215 workload.
    // A previous capture can still be the source of a texture upload.
    VkMemoryBarrier sceneReady {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    sceneReady.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    sceneReady.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &sceneReady, 0, nullptr, 1, &barrier);
    CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, nullptr);
    CmdDispatch(cmd, Width / 64, rows * 2, 1);

    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkMemoryBarrier readback {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    readback.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    readback.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, 1, &readback, 0, nullptr, 1, &barrier);
    // Native output is composed from the 3D resolve, before any display
    // scaling. Only copy the contiguous batch, preserving previously sealed rows.
    VkBufferCopy copies[2] {};
    for (u32 i = 0; i < 2; ++i)
    {
        const VkDeviceSize offset = i * PlaneBytes + first * SoftwareFrame::StrideBytes;
        copies[i] = {MirrorBytes + offset, offset, rows * SoftwareFrame::StrideBytes};
    }
    CmdCopyBuffer(cmd, results, output.buffer, std::size(copies), copies);
    VkMemoryBarrier host {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                       0, 1, &host, 0, nullptr, 0, nullptr);
    if (EndCommandBuffer(cmd) != VK_SUCCESS || ResetFences(device, 1, &fence) != VK_SUCCESS)
        return false;

    VkSubmitInfo submit {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    LatencyTrace::Mark("vk.2d.submit", rows);
    if (QueueSubmit(view.queue, 1, &submit, fence) != VK_SUCCESS)
        return false;
    submitted = true;
    initialized = true;
    return true;
}

bool Compositor::Finish()
{
    if (!submitted)
        return true;
    LatencyTrace::Mark("vk.2d.wait.begin");
    if (WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
        return false;
    submitted = false;
    VkMappedMemoryRange range {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = output.memory;
    range.size = VK_WHOLE_SIZE;
    if (!output.coherent && InvalidateMappedMemoryRanges(device, 1, &range) != VK_SUCCESS)
        return false;
    LatencyTrace::Mark("vk.2d.wait.end");
    return true;
}

// A modified page receives a fresh location. Already recorded lines retain
// their earlier mapping even across a VRAM remap or a second write in HBlank.
// A full batch takes one copy of each initial page plus the changed pages.
struct PageTable
{
    u32 words[VK2D_PAGE_COUNT] {};
    bool initialized = false;

    template<u32 Size>
    void Update(const u8* src, u32 base, NonStupidBitField<Size>& changes, u8* pool, u32& used)
    {
        assert(base + Size <= VK2D_PAGE_COUNT);
        if (!initialized)
        {
            for (u32 i = 0; i < Size; ++i)
                words[base + i] = (used + i * PageBytes) / sizeof(u32);
            std::memcpy(pool + used, src, Size * PageBytes);
            used += Size * PageBytes;
            return;
        }
        for (auto it = changes.Begin(); it != changes.End(); ++it)
        {
            words[base + *it] = used / sizeof(u32);
            std::memcpy(pool + used, src + *it * PageBytes, PageBytes);
            used += PageBytes;
        }
    }
};

// A GPU copy is an optional mirror of a physical capture bank. The native
// CPU data is always authoritative, including untouched and wrapped rows.
// Publish only after every captured line has been submitted on the queue.
struct CaptureMirror
{
    std::array<u16, BankBytes / sizeof(u16)> native;
    u32 control = 0, bank = 0, width = 0, height = 0, written = 0;
    bool collecting = false, ready = false;

    void Invalidate() { collecting = ready = false; }
};

class VulkanRenderer final : public SoftRenderer
{
public:
    VulkanRenderer(NDS& nds, const VulkanDeviceView& shared, u32 scale)
        : SoftRenderer(nds), view(shared), requestedScale(scale) {}
    ~VulkanRenderer() override;
    bool Init() override;
    void Reset() override;
    void Stop() override;
    void PreSavestate() override;
    void Start3DRendering() override;
    void Finish3DRendering() override;
    void DrawScanline(u32 line) override;
    void VBlank() override;
    void SwapBuffers() override;
    bool GetFramebuffers(void** top, void** bottom) override;
    int Level() const { return !active ? 0 : standby3D ? 2 : 1; }
    bool Stats(Vulkan3DStats& stats) const
    {
        if (!GetVulkan3DStats(*Rend3D, stats))
            return false;
        // A retry for the screen image can create a fresh 3D renderer.
        stats.requestedScale = requestedScale;
        return true;
    }
    bool FrameSource(VulkanFrameSource& source) const noexcept;
    void TrackChanges(bool enabled) noexcept;
    bool ContentVersions(u64 (&versions)[2]) const noexcept
    {
        return active && sealedPair && changes && changes->screens.GetVersions(versions);
    }

private:
    bool IsDrawingFrameReady() const noexcept override { return !failedFrame; }
    bool GetSoftwareFrame(SoftwareFrame& frame) const noexcept override
    {
        const_cast<VulkanRenderer*>(this)->Resolve();
        return validFront && SoftRenderer::GetSoftwareFrame(frame);
    }
    bool GetDrawingSoftwareFrame(SoftwareFrame& frame) const noexcept override
    {
        const_cast<VulkanRenderer*>(this)->Resolve();
        return !failedFrame && SoftRenderer::GetDrawingSoftwareFrame(frame);
    }
    void ResetBatch();
    void Flush(bool defer = false);
    void Resolve();
    void Fail2D();
    bool Check3D(bool forceSoftware = false);
    void PrepareMirror(u32 row, bool writeCapture);
    void StoreMirror();
    bool LookupCapture(u32 texParam, VkDescriptorBufferInfo& source) const noexcept;
    void UpdateVRAM(u32 engine);
    template<u32 Size>
    void UpdatePages(u32 engine, ScreenChanges::Region region, u32 base, const u8* src, NonStupidBitField<Size>& dirty);
    void Record(Scanline2D& dst, melonDS::GPU2D& regs, u32 row, bool capture2D);
    void RecordTracked(Scanline2D& dst, melonDS::GPU2D& regs, u32 row, bool capture2D);

    struct ChangeTracking
    {
        ScreenChanges screens;
        // The mapped input can be slow to read, and keeps stale values in unused fields.
        Scanline2D line;
        u64 scene = 0;
    };

    VulkanDeviceView view;
    u32 requestedScale; // zero selects software 3D
    std::optional<Compositor> compositor;
    SoftRenderer2D* engines[2] {};
    std::unique_ptr<SoftRenderer3D> standby3D;
    VkDescriptorBufferInfo scene {}, scaledScene {};
    bool sceneChecked = false;
    CaptureMirror mirror;
    PageTable tables[2];
    std::unique_ptr<ChangeTracking> changes;
    u32 first = 0, rows = 0, used = 0;
    u32* pendingDestination[2] {};
    u32 pendingFirst = 0, pendingRows = 0, consecutiveRows = 0;
    bool sealedPair = false, drawingPair = false;
    bool validFront = false;
    bool active = false;
    bool failedFrame = false;
};

VulkanRenderer::~VulkanRenderer()
{
    if (compositor)
        compositor->Finish();
    // Pending 3D uploads can refer to this compositor's capture buffer.
    // The base class otherwise destroys Rend3D after the derived members.
    if (standby3D)
        Rend3D.reset();
}

bool VulkanRenderer::Init()
{
    // GPU::SetRenderer synchronizes captures and drops the old renderer before
    // calling Init. In particular, never allocate two 8x scenes during a switch.
    if (compositor)
        return active;
    engines[0] = dynamic_cast<SoftRenderer2D*>(Rend2D_A.get());
    engines[1] = dynamic_cast<SoftRenderer2D*>(Rend2D_B.get());
    auto* reference = dynamic_cast<SoftRenderer3D*>(Rend3D.get());
    if (!engines[0] || !engines[1] || !reference)
        return false;
    u32 scale = requestedScale;
    for (;;)
    {
        std::unique_ptr<Renderer3D> renderer;
        if (scale)
            renderer = CreateVulkan3D(GPU.GPU3D, view, scale);
        u32 actual = 1;
        if (renderer && !Vulkan3DScaledOutput(*renderer, scaledScene, actual))
            renderer.reset();
        if (!renderer)
        {
            scaledScene = {};
            actual = 1;
        }

        // Compute may already have selected a lower scale. If its screen
        // image also fails, retire both allocations before retrying together.
        bool ready = false;
        try
        {
            ready = compositor.emplace(view).Init(actual);
        }
        catch (const std::bad_alloc&)
        {
            Platform::Log(Platform::Warn, "Out of host memory creating Vulkan screens.\n");
        }
        if (!ready)
        {
            compositor.reset();
            if (!renderer)
                return false;
            scale = actual / 2;
            if (scale)
                Platform::Log(Platform::Warn, "Vulkan %ux composition failed, retrying at %ux.\n", actual, scale);
            else
                Platform::Log(Platform::Warn, "Retrying Vulkan 2D without compute 3D.\n");
            continue;
        }
        if (renderer)
        {
            // Keep an unthreaded, uninitialized reference for a device failure.
            // Threaded software rendering can be selected again on reconfigure.
            Rend3D.release();
            standby3D.reset(reference);
            Rend3D = std::move(renderer);
            Vulkan3DSetCaptureSource(*Rend3D, *this,
                [](const Renderer& source, u32 param, VkDescriptorBufferInfo& buffer) noexcept {
                    return static_cast<const VulkanRenderer&>(source).LookupCapture(param, buffer);
                });
        }
        else if (requestedScale)
        {
            LatencyTrace::Mark("vk.3d.fallback");
            Platform::Log(Platform::Warn, "Vulkan 3D initialization failed, using software 3D.\n");
        }
        active = true;
        return true;
    }
}

bool VulkanRenderer::Check3D(bool forceSoftware)
{
    if (!standby3D || (!forceSoftware && !Vulkan3DHasFailed(*Rend3D)))
        return false;

    // A previous 2D submission may still be reading the scene buffer.
    Resolve();
    if (!standby3D)
        return true;
    LatencyTrace::Mark("vk.3d.fallback");
    Platform::Log(Platform::Warn, "Vulkan renderer failed, replaying the scene in software.\n");
    scene = {};
    scaledScene = {};
    mirror.Invalidate();
    // Vulkan already latched the flat textures and palettes before submitting
    // this scene. Refreshing them now could consume writes for the next scene.
    // Even a repeated scene needs its first software image.
    standby3D->Reset();
    standby3D->RenderLatchedFrame();
    Rend3D = std::move(standby3D);
    return true;
}

void VulkanRenderer::Start3DRendering()
{
    // VCOUNT can skip VBlank. Consume any previous scene before overwriting it.
    Flush();
    sceneChecked = false;
    scene = {};
    Rend3D->RenderFrame();
    Check3D();
}

void VulkanRenderer::Finish3DRendering()
{
    Rend3D->FinishRendering();
    Check3D();
}

void VulkanRenderer::ResetBatch()
{
    rows = 0;
    used = 0;
    tables[0].initialized = false;
    tables[1].initialized = false;
}

void VulkanRenderer::Reset()
{
    Resolve();
    ResetBatch();
    consecutiveRows = 0;
    sealedPair = drawingPair = validFront = false;
    sceneChecked = false;
    scene = {};
    mirror.Invalidate();
    failedFrame = false;
    SoftRenderer::Reset();
}

void VulkanRenderer::Stop()
{
    Resolve();
    ResetBatch();
    consecutiveRows = 0;
    sealedPair = drawingPair = validFront = false;
    mirror.Invalidate();
    failedFrame = false;
    SoftRenderer::Stop();
}

void VulkanRenderer::PreSavestate()
{
    Flush();
    Resolve();
    sealedPair = drawingPair = false;
    consecutiveRows = 0;
    mirror.Invalidate();
    if (standby3D)
        Finish3DRendering();
    SoftRenderer::PreSavestate();
}

bool VulkanRenderer::GetFramebuffers(void** top, void** bottom)
{
    Resolve();
    return SoftRenderer::GetFramebuffers(top, bottom);
}

bool VulkanRenderer::FrameSource(VulkanFrameSource& source) const noexcept
{
    if (!active || !sealedPair || drawingPair != GPU.IsPublishingDrawingFrame() ||
        !GPU.GetPresentationFrameId())
        return false;
    source = compositor->FrameSource();
    return true;
}

void VulkanRenderer::VBlank()
{
    // The presenter can copy the sealed pair immediately on this queue. A
    // CPU consumer waits on demand, or the next batch retires the upload.
    const bool complete = active && rows && consecutiveRows == Height && !GPU.GPU3D.AbortFrame;
    Flush(complete);
    sealedPair = drawingPair = complete && !failedFrame;
    if (changes)
    {
        changes->screens.Seal(sealedPair);
        if (sealedPair && scene.buffer)
            LatencyTrace::Mark("vk3d.displayed", changes->scene);
    }
}

void VulkanRenderer::TrackChanges(bool enabled) noexcept
{
    if (enabled == bool(changes))
        return;
    changes.reset();
    if (!enabled)
        return;
    try
    {
        changes = std::make_unique<ChangeTracking>();
    }
    catch (const std::bad_alloc&)
    {
        // Optional. Every frame is presented without it.
    }
}

void VulkanRenderer::SwapBuffers()
{
    // A guest can jump over VBlank by changing VCOUNT. Complete any remaining
    // visible rows before the core's single internal swap in that case.
    Flush();
    sealedPair = sealedPair && drawingPair && !failedFrame && !GPU.GPU3D.AbortFrame;
    drawingPair = false;
    consecutiveRows = 0;
    validFront = !failedFrame;
    if (!failedFrame)
        SoftRenderer::SwapBuffers();
    failedFrame = false;
}

void VulkanRenderer::Flush(bool defer)
{
    if (!rows)
        return;

    if (compositor->Dispatch(first, rows, scene, scaledScene))
    {
        pendingFirst = first;
        pendingRows = rows;
        for (u32 screen = 0; screen < 2; ++screen)
            pendingDestination[screen] = DrawingPlane(screen);
        if (mirror.collecting && mirror.written == mirror.height)
        {
            mirror.collecting = false;
            mirror.ready = true;
            LatencyTrace::Mark("vk.2d.capture.ready", mirror.bank);
        }
        if (!defer)
            Resolve();
    }
    else
        Fail2D();
    ResetBatch();
}

void VulkanRenderer::Resolve()
{
    if (!pendingRows)
        return;
    const u32 count = std::exchange(pendingRows, 0u);
    if (!compositor->Finish())
    {
        const bool swapped = pendingDestination[0] != DrawingPlane(0);
        Fail2D();
        if (swapped)
        {
            SoftRenderer::SwapBuffers();
            validFront = false;
            failedFrame = false;
        }
        return;
    }
    for (u32 screen = 0; screen < 2; ++screen)
        std::memcpy(pendingDestination[screen] + pendingFirst * Width,
                    compositor->Plane(screen) + pendingFirst * Width, count * SoftwareFrame::StrideBytes);
    LatencyTrace::Mark("vk.2d.complete", count);
}

void VulkanRenderer::Fail2D()
{
    // Preserve the last complete pair. Old register/VRAM state cannot be
    // replayed from the live GPU when submission or a deferred wait fails.
    failedFrame = true;
    active = sealedPair = drawingPair = false;
    mirror.Invalidate();
    LatencyTrace::Mark("vk.2d.fallback");
    Platform::Log(Platform::Warn, "Vulkan 2D submission failed, using software rendering.\n");
    Check3D(true);
}

void VulkanRenderer::PrepareMirror(u32 row, bool writeCapture)
{
    const u32 control = GPU.CaptureCnt;
    const bool eligible = standby3D && writeCapture && GPU.VCount == row &&
        (control >> 29) == 4 && ((GPU.GPU2D_A.DispCnt >> 16) & 3) == 1 &&
        (!(control & (1u << 24)) || scene.buffer);
    if (row == 0 && eligible)
    {
        mirror.Invalidate();
        const u32 size = (control >> 20) & 3;
        mirror.bank = (control >> 16) & 3;
        mirror.width = size ? 256 : 128;
        mirror.height = size ? 64 * size : 128;
        mirror.written = 0;
        mirror.control = control;
        mirror.collecting = true;
        std::memcpy(mirror.native.data(), GPU.VRAM[mirror.bank], BankBytes);
        std::memcpy(compositor->OriginalBank(), mirror.native.data(), BankBytes);
    }
    else if (mirror.collecting && mirror.written < mirror.height &&
             (!eligible || control != mirror.control || row != mirror.written))
        mirror.Invalidate();
}

void VulkanRenderer::StoreMirror()
{
    const u32 offset = ((((mirror.control >> 18) & 3) << 14) + mirror.written * mirror.width) & 0xffff;
    std::memcpy(mirror.native.data() + offset, GPU.VRAM[mirror.bank] + 2 * offset, 2 * mirror.width);
    ++mirror.written;
}

bool VulkanRenderer::LookupCapture(u32 texParam, VkDescriptorBufferInfo& source) const noexcept
{
    if (!mirror.ready || ((texParam >> 26) & 7) != 7)
        return false;

    const u32 addr = (texParam & 0xffff) * 8;
    const u32 offset = addr & (BankBytes - 1);
    const u32 width = 8u << ((texParam >> 20) & 7);
    const u32 height = 8u << ((texParam >> 23) & 7);
    const u32 length = width * height * sizeof(u16);
    // Texture cache update has already materialized the currently mapped
    // bytes. Check the entire requested range, catching DMA, partial CPU
    // writes, aliases and changes to the non-captured tail of a 256x256 map.
    if (GPU.VRAMMap_Texture[addr / BankBytes] != (1u << mirror.bank) ||
        length > BankBytes - offset ||
        std::memcmp(GPU.VRAMFlat_Texture + addr, mirror.native.data() + offset / sizeof(u16), length) != 0)
    {
        LatencyTrace::Mark("vk.2d.capture.miss", addr);
        return false;
    }
    source = {compositor->CaptureBuffer(), 2 * offset, 2 * length};
    LatencyTrace::Mark("vk.2d.capture.hit", addr);
    return true;
}

template<u32 Size>
void VulkanRenderer::UpdatePages(u32 engine, ScreenChanges::Region region, u32 base, const u8* src,
                                 NonStupidBitField<Size>& dirty)
{
    tables[engine].Update(src, base, dirty, compositor->Pages(), used);
    if (changes)
        changes->screens.UpdateVRAM(engine, region, src, dirty, !tables[engine].initialized);
}

void VulkanRenderer::UpdateVRAM(u32 engine)
{
    if (engine == 0)
    {
        auto bg = GPU.VRAMDirty_ABG.DeriveState(GPU.VRAMMap_ABG, GPU);
        auto bgPal = GPU.VRAMDirty_ABGExtPal.DeriveState(GPU.VRAMMap_ABGExtPal, GPU);
        auto objPal = GPU.VRAMDirty_AOBJExtPal.DeriveState(&GPU.VRAMMap_AOBJExtPal, GPU);
        GPU.MakeVRAMFlat_ABGCoherent(bg);
        GPU.MakeVRAMFlat_ABGExtPalCoherent(bgPal);
        GPU.MakeVRAMFlat_AOBJExtPalCoherent(objPal);
        UpdatePages(engine, ScreenChanges::Background, 0, GPU.VRAMFlat_ABG, bg);
        UpdatePages(engine, ScreenChanges::BackgroundPalette, VK2D_BG_PALETTE_PAGE, GPU.VRAMFlat_ABGExtPal, bgPal);
        UpdatePages(engine, ScreenChanges::ObjectPalette, VK2D_OBJ_PALETTE_PAGE, GPU.VRAMFlat_AOBJExtPal, objPal);
    }
    else
    {
        auto bg = GPU.VRAMDirty_BBG.DeriveState(GPU.VRAMMap_BBG, GPU);
        auto bgPal = GPU.VRAMDirty_BBGExtPal.DeriveState(GPU.VRAMMap_BBGExtPal, GPU);
        auto objPal = GPU.VRAMDirty_BOBJExtPal.DeriveState(&GPU.VRAMMap_BOBJExtPal, GPU);
        GPU.MakeVRAMFlat_BBGCoherent(bg);
        GPU.MakeVRAMFlat_BBGExtPalCoherent(bgPal);
        GPU.MakeVRAMFlat_BOBJExtPalCoherent(objPal);
        UpdatePages(engine, ScreenChanges::Background, 0, GPU.VRAMFlat_BBG, bg);
        UpdatePages(engine, ScreenChanges::BackgroundPalette, VK2D_BG_PALETTE_PAGE, GPU.VRAMFlat_BBGExtPal, bgPal);
        UpdatePages(engine, ScreenChanges::ObjectPalette, VK2D_OBJ_PALETTE_PAGE, GPU.VRAMFlat_BOBJExtPal, objPal);
    }
    tables[engine].initialized = true;
}

void VulkanRenderer::RecordTracked(Scanline2D& dst, melonDS::GPU2D& regs, u32 row, bool capture2D)
{
    if (!changes)
    {
        Record(dst, regs, row, capture2D);
        return;
    }
    Record(changes->line, regs, row, capture2D);
    std::memcpy(&dst, &changes->line, sizeof(dst));
    changes->screens.Record(regs.Num, changes->line);
}

void VulkanRenderer::Record(Scanline2D& dst, melonDS::GPU2D& regs, u32 row, bool capture2D)
{
    const u32 engine = regs.Num;
    dst.row = row;
    dst.vcount = GPU.VCount;
    dst.screen = engine ^ (GPU.ScreenSwap ? 0u : 1u);
    dst.display = regs.DispCnt;
    dst.enabled = (regs.Enabled ? 1u : 0u) | (GPU.ScreensEnabled ? 2u : 0u);
    dst.forcedBlank = regs.ForcedBlank;
    dst.layers = regs.LayerEnable;
    dst.brightness = engine ? GPU.MasterBrightnessB : GPU.MasterBrightnessA;
    dst.scene = scene.buffer ? VK2D_SCENE_DIRECT | (GPU.GPU3D.GetRenderXPos() & 511u) |
        (GPU.GPU3D.AbortFrame ? VK2D_SCENE_ABORT : 0u) : 0u;
    dst.capture = !engine && mirror.collecting && mirror.written < mirror.height ? mirror.control : 0u;
    dst.blend = regs.BlendCnt;
    dst.eva = regs.EVA;
    dst.evb = regs.EVB;
    dst.evy = regs.EVY;
    dst.bgMosaicX = regs.BGMosaicSize[0];
    dst.bgMosaicLine = regs.BGMosaicLine;

    if (engine == 0)
    {
        const u32 mode = (regs.DispCnt >> 16) & 3;
        if (mode == 2)
        {
            const u32 bank = (regs.DispCnt >> 18) & 3;
            if (GPU.VRAMMap_LCDC & (1u << bank))
                std::memcpy(dst.source, GPU.VRAM[bank] + GPU.VCount * Width * sizeof(u16), Width * sizeof(u16));
            else
                std::memset(dst.source, 0, Width * sizeof(u16));
        }
        else if (mode == 3)
            std::memcpy(dst.source, GPU.DispFIFOBuffer, Width * sizeof(u16));
        else if ((regs.DispCnt & 8) && !scene.buffer)
            std::memcpy(dst.source, Output3D, Width * sizeof(u32));
    }

    SoftRenderer2D& sprites = *engines[engine];
    if (!regs.Enabled || regs.ForcedBlank)
    {
        if (capture2D)
            sprites.DrawScanline(GPU.VCount);
        return;
    }

    UpdateVRAM(engine);
    std::memcpy(dst.pages, tables[engine].words, sizeof(dst.pages));
    std::memcpy(dst.palette, GPU.Palette + engine * 1024, sizeof(dst.palette));
    for (u32 i = 0; i < 4; ++i)
    {
        dst.bgCnt[i] = regs.BGCnt[i];
        dst.bgX[i] = regs.BGXPos[i];
        dst.bgY[i] = regs.BGYPos[i];
    }
    for (u32 i = 0; i < 2; ++i)
    {
        dst.refX[i] = regs.BGXRefInternal[i];
        dst.refY[i] = regs.BGYRefInternal[i];
        dst.rotA[i] = regs.BGRotA[i];
        dst.rotC[i] = regs.BGRotC[i];
    }
    std::memcpy(&dst.winMasks, regs.WinCnt, sizeof(dst.winMasks));
    for (u32 i = 0; i < 2; ++i)
    {
        const u8* coords = i ? regs.Win1Coords : regs.Win0Coords;
        u8& latch = i ? regs.Win1Active : regs.Win0Active;
        dst.windows[i] = coords[0] | (coords[1] << 8) | (latch << 16);
        // GPU2D::CalculateWindowMask leaves the horizontal comparator in
        // its final state. Capture's CPU compositor advances it itself.
        if (!capture2D && (regs.DispCnt & (0x2000u << i)))
            latch = (latch & ~2u) | (coords[0] > coords[1] ? 2u : 0u);
    }

    // The one-scanline-ahead evaluator handles affine, double-size, bitmap,
    // indexed and OBJ-window sprites. X mosaic latches the winning indexed
    // pixel before the current line supplies its palette and window masks.
    if (capture2D)
        sprites.DrawScanline(GPU.VCount);
    else
        sprites.ApplySpriteMosaicX();
    std::memcpy(dst.obj, sprites.SpritePixels(), sizeof(dst.obj));
    if (regs.DispCnt & 0x8000)
    {
        const auto* window = sprites.SpriteWindow();
        for (u32 x = 0; x < Width; ++x)
            dst.obj[x] |= static_cast<u32>(window[x]) << 21;
    }
}

void VulkanRenderer::DrawScanline(u32 row)
{
    Resolve();
    sealedPair = drawingPair = false;
    if (row == consecutiveRows && GPU.VCount == row)
        ++consecutiveRows;
    else
        consecutiveRows = Height + 1;
    // Reserve enough room for both engines even if a remap invalidated all
    // pages. A discontinuity starts a new contiguous readback range too.
    constexpr u32 MaxRowBytes = 2 * VK2D_PAGE_COUNT * PageBytes;
    if (rows && (row != first + rows || used + MaxRowBytes > PoolBytes))
        Flush();
    if (!active || GPU.VCount >= Height)
    {
        SoftRenderer::DrawScanline(row);
        return;
    }

    const u32 capture = GPU.CaptureCnt;
    const u32 size = (capture >> 20) & 3;
    const bool writeCapture = GPU.CaptureEnable && GPU.VCount < (size ? size * 64 : 128) &&
        (GPU.VRAMMap_LCDC & (1u << ((capture >> 16) & 3)));
    const bool capture2D = writeCapture && ((capture >> 29) & 3) != 1 && !(capture & (1u << 24));

    if (standby3D && !sceneChecked)
    {
        // Validate binning/overflow on the scene's fence. Its pixels stay in
        // the storage buffer, including when a scene is reused across frames.
        Finish3DRendering();
        if (standby3D && Vulkan3DOutput(*Rend3D, scene))
            LatencyTrace::Mark("vk.2d.scene.direct");
        sceneChecked = true;
    }
    if (!scene.buffer || writeCapture)
    {
        Output3D = Rend3D->GetLine(GPU.VCount);
        if (Check3D())
            Output3D = Rend3D->GetLine(GPU.VCount);
    }
    PrepareMirror(row, writeCapture);

    if (!rows)
    {
        first = row;
        Vulkan3DStats stats;
        if (changes && scene.buffer && GetVulkan3DStats(*Rend3D, stats))
        {
            changes->scene = stats.submitted;
            changes->screens.SetScene(stats.submitted);
        }
    }
    auto* lines = compositor->Lines() + 2 * rows;
    RecordTracked(lines[0], GPU.GPU2D_A, row, capture2D);
    RecordTracked(lines[1], GPU.GPU2D_B, row, false);
    ++rows;

    // All display sources, including an aliased LCDC bank, were sampled
    // before this store. The CPU, DMA, texture cache and savestates see
    // native 16-bit capture data in physical VRAM immediately on this line.
    if (writeCapture)
    {
        LatencyTrace::Mark("vk.2d.capture", GPU.VCount);
        DoCapture(GPU.VCount);
        if (mirror.collecting && mirror.written < mirror.height)
            StoreMirror();
    }
}

} // namespace Vulkan2D

std::unique_ptr<Renderer> CreateVulkanRenderer(
    NDS& nds, const std::shared_ptr<VulkanPresenter::Device>& device, bool compute3D, u32 scale)
{
    VulkanDeviceView view {};
    if (!GetVulkanDeviceView(device, view))
        return nullptr;
    return std::make_unique<Vulkan2D::VulkanRenderer>(nds, view, compute3D ? Vulkan3DRequestedScale(scale) : 0);
}

int VulkanRendererLevel(const Renderer& renderer) noexcept
{
    const auto* vulkan = dynamic_cast<const Vulkan2D::VulkanRenderer*>(&renderer);
    return vulkan ? vulkan->Level() : 0;
}

bool GetVulkan3DStats(const Renderer& renderer, Vulkan3DStats& stats) noexcept
{
    const auto* vulkan = dynamic_cast<const Vulkan2D::VulkanRenderer*>(&renderer);
    return vulkan && vulkan->Stats(stats);
}

bool GetVulkanFrameSource(const Renderer& renderer, VulkanFrameSource& frame) noexcept
{
    const auto* vulkan = dynamic_cast<const Vulkan2D::VulkanRenderer*>(&renderer);
    return vulkan && vulkan->FrameSource(frame);
}

void SetVulkanChangeTracking(Renderer& renderer, bool enabled) noexcept
{
    if (auto* vulkan = dynamic_cast<Vulkan2D::VulkanRenderer*>(&renderer))
        vulkan->TrackChanges(enabled);
}

bool GetVulkanContentVersions(const Renderer& renderer, std::uint64_t (&versions)[2]) noexcept
{
    const auto* vulkan = dynamic_cast<const Vulkan2D::VulkanRenderer*>(&renderer);
    return vulkan && vulkan->ContentVersions(versions);
}
}
