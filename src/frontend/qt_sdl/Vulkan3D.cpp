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

#include "Vulkan3D.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <new>
#include <vector>

#include "GPU3D_Texcache.h"
#include "LatencyTrace.h"
#include "Platform.h"
#include "Vulkan3DShaders.h"
#include "Vulkan3DSpan.h"
#include "VulkanDeviceView.h"

namespace melonDS
{
namespace
{
using namespace Vulkan3DSpan;

// Native reference dimensions and descriptor ABI shared with Vulkan3DShaders.
constexpr u32 TileSize = 8;
constexpr u32 TilesX = Width / TileSize, TilesY = Height / TileSize;
constexpr u32 TileCount = TilesX * TilesY;
constexpr u32 MaxVariants = 256;
constexpr u32 MaxWorkTiles = TileCount * 16;
constexpr u32 BinStride = MaxPolygons / 32;
constexpr u32 FrameBytes = Width * Height * sizeof(u32);
constexpr u32 TileBytes = TileSize * TileSize * sizeof(u32);
constexpr u32 SpanGroupsPerRow = 32768;
constexpr u32 NumBindings = 18;
constexpr u32 NumStorageBuffers = NumBindings - 5 - 1; // Five samplers and one uniform.
constexpr u32 NumPipelines = 34;
static_assert(MaxWorkTiles == 12288 && std::size(kVulkan3DShaders) == NumPipelines);

enum Binding : u32
{
    Polygons, XSpans, YSpans, DepthTiles, AttrTiles, Results, Bins, Work, ColorTiles,
    Meta, Indices, CurrentTexture, Capture128, Capture256, ClearColor, ClearDepth, Output, ScaledOutput,
};

struct BinHeader
{
    u32 VariantWorkCount[MaxVariants][4];
    u32 SortedWorkOffset[MaxVariants];
    u32 SortWorkWorkCount[4];
};

struct MetaUniform
{
    u32 NumPolygons, NumVariants;
    s32 AlphaRef;
    u32 DispCnt;
    u32 ToonTable[34][4];
    u32 ClearColor, ClearDepth, ClearAttr;
    u32 FogOffset, FogShift, FogColor;
    float ClearBitmapOffset[2];
};

struct PushConstants
{
    u32 Variant, Padding;
    float InvTextureSize[2];
    s32 TexIsCapture;
    float CaptureYOffset;
};
static_assert(sizeof(BinHeader) == 5136 && offsetof(BinHeader, SortWorkWorkCount) == 5120);
static_assert(sizeof(MetaUniform) == 592 && offsetof(MetaUniform, ClearBitmapOffset) == 584);
static_assert(sizeof(PushConstants) == 24 && offsetof(PushConstants, InvTextureSize) == 8);

struct Failure
{
    const char* Reason;
    VkResult Result = VK_ERROR_INITIALIZATION_FAILED;
};

void Check(VkResult result, const char* operation)
{
    if (result != VK_SUCCESS)
        throw Failure {operation, result};
}

// A single-object create call need not leave a null output on failure.
template<typename T>
void Created(VkResult result, T& handle, const char* operation)
{
    if (result != VK_SUCCESS)
        handle = VK_NULL_HANDLE;
    Check(result, operation);
}

#define VULKAN_3D_FUNCTIONS(X) \
    X(vkAllocateCommandBuffers) \
    X(vkAllocateDescriptorSets) \
    X(vkAllocateMemory) \
    X(vkBeginCommandBuffer) \
    X(vkBindBufferMemory) \
    X(vkBindImageMemory) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdBindPipeline) \
    X(vkCmdCopyBuffer) \
    X(vkCmdCopyBufferToImage) \
    X(vkCmdDispatch) \
    X(vkCmdDispatchIndirect) \
    X(vkCmdPipelineBarrier2) \
    X(vkCmdPushConstants) \
    X(vkCreateBuffer) \
    X(vkCreateCommandPool) \
    X(vkCreateComputePipelines) \
    X(vkCreateDescriptorPool) \
    X(vkCreateDescriptorSetLayout) \
    X(vkCreateFence) \
    X(vkCreateImage) \
    X(vkCreateImageView) \
    X(vkCreatePipelineLayout) \
    X(vkCreateSampler) \
    X(vkCreateShaderModule) \
    X(vkDestroyBuffer) \
    X(vkDestroyCommandPool) \
    X(vkDestroyDescriptorPool) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkDestroyFence) \
    X(vkDestroyImage) \
    X(vkDestroyImageView) \
    X(vkDestroyPipeline) \
    X(vkDestroyPipelineLayout) \
    X(vkDestroySampler) \
    X(vkDestroyShaderModule) \
    X(vkEndCommandBuffer) \
    X(vkFreeMemory) \
    X(vkGetBufferMemoryRequirements) \
    X(vkGetImageMemoryRequirements) \
    X(vkMapMemory) \
    X(vkQueueSubmit) \
    X(vkResetCommandPool) \
    X(vkResetFences) \
    X(vkUnmapMemory) \
    X(vkUpdateDescriptorSets) \
    X(vkWaitForFences)

struct Buffer
{
    VkBuffer Handle {};
    VkDeviceMemory Memory {};
    VkDeviceSize Size {};
    VkDeviceSize Allocated {};
    void* Mapped {};
};

struct Image
{
    VkImage Handle {};
    VkImageView View {};
    VkDeviceMemory Memory {};
    u32 Width {}, Height {}, Layers {};
    bool Initialized = false;
    bool Queued = false;
};

struct Variant
{
    Image* Texture {};
    u32 Sampler {};
    u32 BlendMode {};

    bool operator==(const Variant& other) const
    {
        return Texture == other.Texture && Sampler == other.Sampler && BlendMode == other.BlendMode;
    }
};

struct Copy
{
    Image* Texture;
    VkBuffer Source; // null for CPU uploads from the staging buffer
    VkBufferImageCopy Region;
};

class Vulkan3D final : public Renderer3D
{
public:
    Vulkan3D(melonDS::GPU3D& gpu, const VulkanDeviceView& view, u32 scale)
        : Renderer3D(gpu), View(view), Device(view.device), Scale(scale), Textures(gpu.GPU, Loader {*this})
    {
        Stats.scale = scale;
    }
    ~Vulkan3D() override;
    bool Init() override;
    void Reset() override;
    void RenderFrame() override;
    void FinishRendering() override;
    u32* GetLine(int line) override;
    bool Failed = false;
    bool DeviceLost = false;
    Vulkan3DStats Stats {};
    const Renderer* CaptureOwner = nullptr;
    VulkanCaptureSource CaptureLookup = nullptr;

    bool GetOutput(VkDescriptorBufferInfo& output) const noexcept
    {
        if (Failed || Pending || !HasScene)
            return false;
        output = {Buffers[Output].Handle, 0, FrameBytes};
        return true;
    }
    bool GetScaledOutput(VkDescriptorBufferInfo& output, u32& scale) const noexcept
    {
        if (Failed)
            return false;
        output = {Buffers[Scale == 1 ? Output : ScaledOutput].Handle, 0, FrameBytes * AreaScale};
        scale = Scale;
        return true;
    }

private:
    struct Loader
    {
        Vulkan3D& Renderer;
        Image* GenerateTexture(u32 width, u32 height, u32 layers);
        void UploadTexture(Image* image, u32 width, u32 height, u32 layer, void* data);
        void DeleteTexture(Image* image);
    };

    const VulkanDeviceView View;
    VkDevice Device;
    const u32 Scale;
    const u32 AreaScale = Scale * Scale;
#define DECLARE(name) PFN_##name name {};
    VULKAN_3D_FUNCTIONS(DECLARE)
#undef DECLARE
    VkPhysicalDeviceMemoryProperties MemoryProperties {};
    VkDeviceSize MaxAllocationSize {}, MaxBufferSize {}, StorageLimit {};
    u64 SceneWaitTimeout = 500'000'000; // ns
    u32 SpanLimit = 0;
    u32 BoundIndices = 0;
    VkCommandPool CommandPool {};
    VkCommandBuffer Cmd {};
    VkFence Fence {};
    bool Pending = false;
    bool HasScene = false;
    bool BinnedScene = false;

    VkDescriptorPool DescriptorPool {};
    VkDescriptorSetLayout SetLayout {};
    VkDescriptorSet Sets[MaxVariants] {};
    VkPipelineLayout PipelineLayout {};
    VkPipeline Pipelines[NumPipelines] {};
    VkSampler Samplers[9] {};
    Buffer Buffers[NumBindings] {};
    Image DummyInteger {}, DummyNormalized {};
    Image ClearImages[2] {};
    u8 ClearDirty = 3;

    // The texcache owns the image arrays. Newly decoded layers are copied
    // before the next dispatch, while unchanged layers retain their contents.
    Texcache<Loader, Image*> Textures;
    VkDeviceSize CachedBytes = 0;
    u32 UploadCount = 0;
    u32 LookupCount = 0;
    u32 CaptureCount = 0;
    Buffer Staging;
    std::vector<u32> UploadData;
    std::vector<Copy> Copies;
    std::vector<VkImageMemoryBarrier2> UploadBarriers;
    Variant Variants[MaxVariants] {};
    u32 ScrolledLine[Width] {};

    void LoadFunctions();
    void InitResources();
    void InitDescriptors();
    void InitPipelines();
    void PrepareSpans(u32 count);
    void UpdateTexture(u32 index, const Variant& variant);
    u32 MemoryType(u32 bits, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred = 0);
    void Allocate(VkDeviceMemory& memory, const VkMemoryRequirements& requirements, bool host);
    void MakeBuffer(Buffer& buffer, VkDeviceSize size, VkBufferUsageFlags usage, bool host);
    void Destroy(Buffer& buffer);
    void MakeImage(Image& image, VkFormat format, u32 width, u32 height, u32 layers, bool array);
    void Destroy(Image& image);
    void QueueCopy(Image& image, u32 layer, VkBuffer source, VkDeviceSize offset);
    u32* QueueUpload(Image& image, u32 layer);
    bool QueueCapture(Image* image, u32 layer, u32 texParam);
    void RecordUploads();
    void PrepareClearBitmap();
    void PrepareUniforms(MetaUniform& meta);
    void SetVariant(const Polygon& polygon, RenderPolygon& rp, u32& count);
    void Submit();
    void Dispatch(const MetaUniform& meta, u32 numIndices, bool wbuffer);
    void ComputeBarrier(bool indirect = false);
    void Fail(Failure failure);
};

void Vulkan3D::LoadFunctions()
{
    if (!View.instance || !View.physicalDevice || !Device || !View.queue ||
        !View.getInstanceProcAddr || !View.getDeviceProcAddr)
        throw Failure {"incomplete device view"};

#define LOAD(name) \
    name = reinterpret_cast<PFN_##name>(View.getDeviceProcAddr(Device, #name)); \
    if (!name) throw Failure {#name};
    VULKAN_3D_FUNCTIONS(LOAD)
#undef LOAD
#undef VULKAN_3D_FUNCTIONS

#define INSTANCE(name) \
    const auto name = reinterpret_cast<PFN_##name>(View.getInstanceProcAddr(View.instance, #name)); \
    if (!name) throw Failure {#name};
    INSTANCE(vkGetPhysicalDeviceMemoryProperties)
    INSTANCE(vkGetPhysicalDeviceProperties2)
    INSTANCE(vkGetPhysicalDeviceFormatProperties)
#undef INSTANCE
    vkGetPhysicalDeviceMemoryProperties(View.physicalDevice, &MemoryProperties);
    VkPhysicalDeviceMaintenance4Properties maintenance4 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES};
    VkPhysicalDeviceMaintenance3Properties maintenance3 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES,
                                                         &maintenance4};
    VkPhysicalDeviceProperties2 properties {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &maintenance3};
    vkGetPhysicalDeviceProperties2(View.physicalDevice, &properties);
    // Software drivers can compile new shader variants during the submission.
    if (properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
        SceneWaitTimeout = 5'000'000'000;
    const auto& limits = properties.properties.limits;
    MaxAllocationSize = maintenance3.maxMemoryAllocationSize;
    MaxBufferSize = std::min(MaxAllocationSize, maintenance4.maxBufferSize);
    StorageLimit = std::min<VkDeviceSize>(MaxBufferSize, limits.maxStorageBufferRange);
    // Some devices support only a 128 MiB storage range. Fit the tile arrays
    // to it, use the exact same bound in all shaders and check the raw count
    // at the fence. Never publish a partially rasterized scene.
    Stats.workTileCapacity = u32(std::min<VkDeviceSize>(MaxWorkTiles * AreaScale, StorageLimit / TileBytes));
    SpanLimit = u32(std::min<VkDeviceSize>(MaxIndices * Scale, StorageLimit / sizeof(SpanSetupX)));
    if (SpanLimit < MaxIndices || Stats.workTileCapacity < TileCount * AreaScale ||
        StorageLimit < FrameBytes * 6 * AreaScale)
        throw Failure {"insufficient storage range", VK_ERROR_FEATURE_NOT_PRESENT};
    // Vulkan guarantees at least 65535 workgroups on each axis. The span
    // and raster stages split larger dispatches over two dimensions.
    static_assert(SpanGroupsPerRow <= 65535 && (MaxWorkTiles * 8 * 8 + 31) / 32 <= 65535);
    if (limits.maxPerStageDescriptorStorageBuffers < NumStorageBuffers ||
        limits.maxDescriptorSetStorageBuffers < NumStorageBuffers ||
        limits.maxPerStageResources < NumBindings || limits.maxPerStageDescriptorSamplers < 5 ||
        limits.maxPerStageDescriptorSampledImages < 5)
        throw Failure {"insufficient compute descriptors", VK_ERROR_FEATURE_NOT_PRESENT};

    constexpr auto features = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    for (VkFormat format : {VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R32_UINT})
    {
        VkFormatProperties props {};
        vkGetPhysicalDeviceFormatProperties(View.physicalDevice, format, &props);
        if ((props.optimalTilingFeatures & features) != features)
            throw Failure {"unsupported texture format", VK_ERROR_FORMAT_NOT_SUPPORTED};
    }
}

u32 Vulkan3D::MemoryType(u32 bits, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred)
{
    u32 match = UINT32_MAX;
    for (u32 i = 0; i < MemoryProperties.memoryTypeCount; ++i)
    {
        const auto flags = MemoryProperties.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (flags & required) == required)
        {
            if ((flags & preferred) == preferred)
                return i;
            match = i;
        }
    }
    if (match == UINT32_MAX)
        throw Failure {"no compatible memory type", VK_ERROR_FEATURE_NOT_PRESENT};
    return match;
}

void Vulkan3D::Allocate(VkDeviceMemory& memory, const VkMemoryRequirements& requirements, bool host)
{
    if (requirements.size > MaxAllocationSize)
        throw Failure {"memory allocation limit", VK_ERROR_OUT_OF_DEVICE_MEMORY};
    VkMemoryAllocateInfo info {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    info.allocationSize = requirements.size;
    info.memoryTypeIndex = host
        ? MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
        : MemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    Created(vkAllocateMemory(Device, &info, nullptr, &memory), memory, "vkAllocateMemory");
}

void Vulkan3D::MakeBuffer(Buffer& buffer, VkDeviceSize size, VkBufferUsageFlags usage, bool host)
{
    if (size > MaxBufferSize || ((usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) && size > StorageLimit))
        throw Failure {"buffer size limit", VK_ERROR_FEATURE_NOT_PRESENT};
    VkBufferCreateInfo info {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = usage;
    buffer.Size = size;
    Created(vkCreateBuffer(Device, &info, nullptr, &buffer.Handle), buffer.Handle, "vkCreateBuffer");
    VkMemoryRequirements requirements {};
    vkGetBufferMemoryRequirements(Device, buffer.Handle, &requirements);
    Allocate(buffer.Memory, requirements, host);
    buffer.Allocated = requirements.size;
    Stats.bufferBytes += buffer.Allocated;
    Stats.peakBufferBytes = std::max(Stats.peakBufferBytes, Stats.bufferBytes);
    Check(vkBindBufferMemory(Device, buffer.Handle, buffer.Memory, 0), "vkBindBufferMemory");
    if (host)
    {
        void* mapped = nullptr;
        Check(vkMapMemory(Device, buffer.Memory, 0, size, 0, &mapped), "vkMapMemory");
        buffer.Mapped = mapped;
    }
}

void Vulkan3D::Destroy(Buffer& buffer)
{
    if (buffer.Mapped) vkUnmapMemory(Device, buffer.Memory);
    if (buffer.Handle) vkDestroyBuffer(Device, buffer.Handle, nullptr);
    if (buffer.Memory) vkFreeMemory(Device, buffer.Memory, nullptr);
    Stats.bufferBytes -= buffer.Allocated;
    buffer = {};
}

void Vulkan3D::MakeImage(Image& image, VkFormat format, u32 width, u32 height, u32 layers, bool array)
{
    image.Width = width;
    image.Height = height;
    image.Layers = layers;
    VkImageCreateInfo info {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, 1};
    info.mipLevels = 1;
    info.arrayLayers = layers;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    Created(vkCreateImage(Device, &info, nullptr, &image.Handle), image.Handle, "vkCreateImage");
    VkMemoryRequirements requirements {};
    vkGetImageMemoryRequirements(Device, image.Handle, &requirements);
    Allocate(image.Memory, requirements, false);
    Check(vkBindImageMemory(Device, image.Handle, image.Memory, 0), "vkBindImageMemory");
    VkImageViewCreateInfo view {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = image.Handle;
    view.viewType = array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    Created(vkCreateImageView(Device, &view, nullptr, &image.View), image.View, "vkCreateImageView");
}

void Vulkan3D::Destroy(Image& image)
{
    if (image.View) vkDestroyImageView(Device, image.View, nullptr);
    if (image.Handle) vkDestroyImage(Device, image.Handle, nullptr);
    if (image.Memory) vkFreeMemory(Device, image.Memory, nullptr);
    image = {};
}

void Vulkan3D::InitResources()
{
    VkCommandPoolCreateInfo pool {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = View.queueFamily;
    Created(vkCreateCommandPool(Device, &pool, nullptr, &CommandPool), CommandPool, "vkCreateCommandPool");
    VkCommandBufferAllocateInfo alloc {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = CommandPool;
    alloc.commandBufferCount = 1;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    Check(vkAllocateCommandBuffers(Device, &alloc, &Cmd), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fence {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    Created(vkCreateFence(Device, &fence, nullptr, &Fence), Fence, "vkCreateFence");

    constexpr auto storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    // The compact CPU indices cover every supported row. Start the GPU's
    // much larger X span cache at no more than 72 MiB and grow between scenes.
    Stats.spanCapacity = std::min(SpanLimit, MaxIndices * 2);
    const auto binSize = sizeof(BinHeader) + AreaScale * TileCount * (BinStride / 32 + 2 * BinStride) * sizeof(u32);
    MakeBuffer(Buffers[Polygons], sizeof(RenderPolygon) * MaxPolygons, storage, true);
    MakeBuffer(Buffers[XSpans], sizeof(SpanSetupX) * Stats.spanCapacity, storage, false);
    MakeBuffer(Buffers[YSpans], sizeof(SpanSetupY) * MaxYSpans, storage, true);
    for (auto binding : {ColorTiles, DepthTiles, AttrTiles})
        MakeBuffer(Buffers[binding], TileBytes * Stats.workTileCapacity, storage, false);
    MakeBuffer(Buffers[Results], FrameBytes * 6 * AreaScale, storage, false);
    MakeBuffer(Buffers[Bins], binSize, storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false);
    MakeBuffer(Buffers[Work], Stats.workTileCapacity * 4 * sizeof(u32), storage, false);
    MakeBuffer(Buffers[Meta], sizeof(MetaUniform), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true);
    MakeBuffer(Buffers[Indices], sizeof(SetupIndices) * SpanLimit, storage, true);
    // The trailing word receives the GPU's unclamped tile count for overflow detection.
    MakeBuffer(Buffers[Output], FrameBytes + sizeof(u32),
               storage | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
    if (Scale > 1)
        MakeBuffer(Buffers[ScaledOutput], FrameBytes * AreaScale, storage | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false);

    constexpr VkSamplerAddressMode modes[] = {
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
    };
    for (u32 i = 0; i < std::size(Samplers); ++i)
    {
        VkSamplerCreateInfo info {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        info.magFilter = info.minFilter = VK_FILTER_NEAREST;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = modes[i % 3];
        info.addressModeV = modes[i / 3];
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        Created(vkCreateSampler(Device, &info, nullptr, &Samplers[i]), Samplers[i], "vkCreateSampler");
    }
    MakeImage(DummyInteger, VK_FORMAT_R8G8B8A8_UINT, 1, 1, 1, true);
    MakeImage(DummyNormalized, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, true);
    for (auto& image : ClearImages)
        MakeImage(image, VK_FORMAT_R32_UINT, 256, 256, 1, false);
}

void Vulkan3D::InitDescriptors()
{
    VkDescriptorSetLayoutBinding bindings[NumBindings] {};
    for (u32 i = 0; i < NumBindings; ++i)
    {
        const auto type = i == Meta ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
            : i >= CurrentTexture && i <= ClearDepth ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
            : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i] = {i, type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo layout {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layout.bindingCount = NumBindings;
    layout.pBindings = bindings;
    Created(vkCreateDescriptorSetLayout(Device, &layout, nullptr, &SetLayout), SetLayout,
            "vkCreateDescriptorSetLayout");

    const VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NumStorageBuffers * MaxVariants},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, MaxVariants},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 5 * MaxVariants},
    };
    VkDescriptorPoolCreateInfo pool {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = MaxVariants;
    pool.poolSizeCount = std::size(sizes);
    pool.pPoolSizes = sizes;
    Created(vkCreateDescriptorPool(Device, &pool, nullptr, &DescriptorPool), DescriptorPool,
            "vkCreateDescriptorPool");
    std::array<VkDescriptorSetLayout, MaxVariants> layouts;
    layouts.fill(SetLayout);
    VkDescriptorSetAllocateInfo alloc {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = DescriptorPool;
    alloc.descriptorSetCount = MaxVariants;
    alloc.pSetLayouts = layouts.data();
    Check(vkAllocateDescriptorSets(Device, &alloc, Sets), "vkAllocateDescriptorSets");

    // Each raster variant keeps its own set until the submission completes.
    // All other stages can use any set, including set zero for empty scenes.
    constexpr auto read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkDescriptorImageInfo images[] = {
        {Samplers[0], DummyInteger.View, read},
        {Samplers[0], DummyNormalized.View, read},
        {Samplers[0], DummyNormalized.View, read},
        {Samplers[4], ClearImages[0].View, read},
        {Samplers[4], ClearImages[1].View, read},
    };
    VkDescriptorBufferInfo buffers[NumBindings] {};
    VkWriteDescriptorSet writes[NumBindings] {};
    for (u32 i = 0; i < NumBindings; ++i)
    {
        auto& write = writes[i];
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstBinding = i;
        write.descriptorCount = 1;
        write.descriptorType = bindings[i].descriptorType;
        if (write.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
            write.pImageInfo = &images[i - CurrentTexture];
        else
        {
            const auto binding = i == ScaledOutput && Scale == 1 ? Output : i;
            buffers[i] = {Buffers[binding].Handle, 0, binding == Output ? FrameBytes : Buffers[binding].Size};
            write.pBufferInfo = &buffers[i];
        }
    }
    for (auto set : Sets)
    {
        for (auto& write : writes)
            write.dstSet = set;
        vkUpdateDescriptorSets(Device, NumBindings, writes, 0, nullptr);
    }
}

void Vulkan3D::PrepareSpans(u32 count)
{
    // The previous scene's fence has retired all uses of the scratch buffer
    // and descriptor sets. Neither externally visible output buffer moves.
    Stats.peakSpans = std::max(Stats.peakSpans, count);
    if (count > Stats.spanCapacity)
    {
        const u32 capacity = std::min(SpanLimit, std::max(count, Stats.spanCapacity * 2));
        auto& spans = Buffers[XSpans];
        Destroy(spans);
        MakeBuffer(spans, sizeof(SpanSetupX) * capacity, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
        Stats.spanCapacity = capacity;
        const VkDescriptorBufferInfo buffer {spans.Handle, 0, spans.Size};
        VkWriteDescriptorSet write {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstBinding = XSpans;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &buffer;
        for (auto set : Sets)
        {
            write.dstSet = set;
            vkUpdateDescriptorSets(Device, 1, &write, 0, nullptr);
        }
    }

    // Only set zero interpolates spans. Its runtime array length excludes
    // padding in the last workgroup and in the last row of a 2D dispatch.
    if (count != BoundIndices)
    {
        const VkDescriptorBufferInfo buffer {Buffers[Indices].Handle, 0, count * sizeof(SetupIndices)};
        VkWriteDescriptorSet write {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = Sets[0];
        write.dstBinding = Indices;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &buffer;
        vkUpdateDescriptorSets(Device, 1, &write, 0, nullptr);
        BoundIndices = count;
    }
}

void Vulkan3D::UpdateTexture(u32 index, const Variant& variant)
{
    VkDescriptorImageInfo image {Samplers[variant.Sampler],
        variant.Texture ? variant.Texture->View : DummyInteger.View,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = Sets[index];
    write.dstBinding = CurrentTexture;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image;
    vkUpdateDescriptorSets(Device, 1, &write, 0, nullptr);
}

void Vulkan3D::InitPipelines()
{
    const VkPushConstantRange range {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushConstants)};
    VkPipelineLayoutCreateInfo layout {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &SetLayout;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &range;
    Created(vkCreatePipelineLayout(Device, &layout, nullptr, &PipelineLayout), PipelineLayout,
            "vkCreatePipelineLayout");

    const u32 constants[] {Scale, Stats.workTileCapacity};
    const VkSpecializationMapEntry entries[] {{0, 0, sizeof(u32)}, {1, sizeof(u32), sizeof(u32)}};
    const VkSpecializationInfo specialization {std::size(entries), entries, sizeof(constants), constants};
    for (u32 i = 0; i < NumPipelines; ++i)
    {
        if (i == 33 && Scale == 1)
            continue;
        VkShaderModuleCreateInfo moduleInfo {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        moduleInfo.codeSize = kVulkan3DShaders[i].size;
        moduleInfo.pCode = kVulkan3DShaders[i].data;
        VkShaderModule module {};
        Check(vkCreateShaderModule(Device, &moduleInfo, nullptr, &module), "vkCreateShaderModule");
        VkComputePipelineCreateInfo pipeline {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline.layout = PipelineLayout;
        pipeline.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipeline.stage.module = module;
        pipeline.stage.pName = "main";
        pipeline.stage.pSpecializationInfo = &specialization;
        const VkResult result = vkCreateComputePipelines(Device, View.pipelineCache, 1, &pipeline,
                                                          nullptr, &Pipelines[i]);
        vkDestroyShaderModule(Device, module, nullptr);
        Check(result, "vkCreateComputePipelines");
    }
}

bool Vulkan3D::Init()
{
    if (PipelineLayout)
        return !Failed;
    try
    {
        LoadFunctions();
        InitResources();
        InitDescriptors();
        InitPipelines();
        Reset();
        return true;
    }
    catch (Failure failure)
    {
        Fail(failure);
        return false;
    }
}

Vulkan3D::~Vulkan3D()
{
    // A timed-out submission can still be executing. Don't release its
    // resources until this particular fence signals or the device is lost.
    while (Pending)
    {
        const VkResult result = vkWaitForFences(Device, 1, &Fence, VK_TRUE, UINT64_MAX);
        Pending = result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST;
    }
    if (CommandPool) vkDestroyCommandPool(Device, CommandPool, nullptr);
    if (Fence) vkDestroyFence(Device, Fence, nullptr);
    for (auto pipeline : Pipelines)
        if (pipeline) vkDestroyPipeline(Device, pipeline, nullptr);
    if (PipelineLayout) vkDestroyPipelineLayout(Device, PipelineLayout, nullptr);
    if (DescriptorPool) vkDestroyDescriptorPool(Device, DescriptorPool, nullptr);
    if (SetLayout) vkDestroyDescriptorSetLayout(Device, SetLayout, nullptr);
    for (auto sampler : Samplers)
        if (sampler) vkDestroySampler(Device, sampler, nullptr);
    Textures.Reset();
    Destroy(DummyInteger);
    Destroy(DummyNormalized);
    for (auto& image : ClearImages)
        Destroy(image);
    Destroy(Staging);
    for (auto& buffer : Buffers)
        Destroy(buffer);
}

void Vulkan3D::Reset()
{
    FinishRendering();
    if (Failed)
        return;
    Textures.Reset();
    ClearDirty = 3;
    HasScene = false;
    BinnedScene = false;
    std::memset(Buffers[Output].Mapped, 0, FrameBytes);
}

Image* Vulkan3D::Loader::GenerateTexture(u32 width, u32 height, u32 layers)
{
    // Large textures can repeatedly alias the same VRAM. Keep pathological
    // display lists from growing host or device allocations without bound.
    const VkDeviceSize bytes = VkDeviceSize(width) * height * layers * sizeof(u32);
    if (Renderer.CachedBytes + bytes > 256u * 1024 * 1024)
        throw Failure {"texture cache capacity", VK_ERROR_OUT_OF_DEVICE_MEMORY};

    auto image = std::make_unique<Image>();
    try
    {
        Renderer.MakeImage(*image, VK_FORMAT_R8G8B8A8_UINT, width, height, layers, true);
    }
    catch (...)
    {
        Renderer.Destroy(*image);
        throw;
    }
    Renderer.CachedBytes += bytes;
    return image.release();
}

void Vulkan3D::Loader::DeleteTexture(Image* image)
{
    if (!image)
        return;
    Renderer.CachedBytes -= VkDeviceSize(image->Width) * image->Height * image->Layers * sizeof(u32);
    Renderer.Destroy(*image);
    delete image;
}

void Vulkan3D::Loader::UploadTexture(Image* image, u32 width, u32 height, u32 layer, void* data)
{
    std::memcpy(Renderer.QueueUpload(*image, layer), data, width * height * sizeof(u32));
    ++Renderer.UploadCount;
}

void Vulkan3D::QueueCopy(Image& image, u32 layer, VkBuffer source, VkDeviceSize offset)
{
    if (!image.Queued)
    {
        VkImageMemoryBarrier2 barrier {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.image = image.Handle;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, image.Layers};
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        if (image.Initialized)
        {
            barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        }
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        UploadBarriers.push_back(barrier);
        image.Queued = true;
    }

    VkBufferImageCopy copy {};
    copy.bufferOffset = offset;
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
    copy.imageExtent = {image.Width, image.Height, 1};
    Copies.push_back({&image, source, copy});
}

u32* Vulkan3D::QueueUpload(Image& image, u32 layer)
{
    const size_t offset = UploadData.size();
    UploadData.resize(offset + image.Width * image.Height);
    QueueCopy(image, layer, VK_NULL_HANDLE, offset * sizeof(u32));
    return UploadData.data() + offset;
}

bool Vulkan3D::QueueCapture(Image* image, u32 layer, u32 texParam)
{
    if (!CaptureLookup)
        return false;
    VkDescriptorBufferInfo source {};
    const VkDeviceSize bytes = VkDeviceSize(image->Width) * image->Height * sizeof(u32);
    if (!CaptureLookup(*CaptureOwner, texParam, source) ||
        !source.buffer || (source.offset & 3) || source.range < bytes)
    {
        ++Stats.captureMisses;
        return false;
    }
    QueueCopy(*image, layer, source.buffer, source.offset);
    ++CaptureCount;
    return true;
}

void Vulkan3D::RecordUploads()
{
    if (Copies.empty())
        return;

    const VkDeviceSize bytes = UploadData.size() * sizeof(u32);
    if (Staging.Size < bytes)
    {
        Destroy(Staging);
        MakeBuffer(Staging, std::max<VkDeviceSize>(bytes, 1024 * 1024), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
    }
    if (bytes)
        std::memcpy(Staging.Mapped, UploadData.data(), bytes);
    VkDependencyInfo dep {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = static_cast<u32>(UploadBarriers.size());
    dep.pImageMemoryBarriers = UploadBarriers.data();
    VkMemoryBarrier2 capture {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    if (CaptureCount)
    {
        // The 2D compositor wrote the capture on this queue. Copy its
        // quantized pixels directly, preserving the cache's normal layering.
        capture.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        capture.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        capture.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        capture.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &capture;
    }
    vkCmdPipelineBarrier2(Cmd, &dep);
    for (const auto& copy : Copies)
    {
        vkCmdCopyBufferToImage(Cmd, copy.Source ? copy.Source : Staging.Handle, copy.Texture->Handle,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy.Region);
        copy.Texture->Queued = false;
        copy.Texture->Initialized = true;
    }
    for (auto& barrier : UploadBarriers)
    {
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    }
    if (CaptureCount)
    {
        // Later 2D submissions may overwrite the same capture slots.
        capture.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        capture.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        capture.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        capture.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    }
    vkCmdPipelineBarrier2(Cmd, &dep);
    Copies.clear();
    UploadBarriers.clear();
    UploadData.clear();
}

void Vulkan3D::PrepareClearBitmap()
{
    // Both GPU captures and CPU-decoded textures are sampled from the same
    // integer cache. The normalized GL capture samplers remain valid dummies.
    if (!DummyInteger.Initialized)
    {
        *QueueUpload(DummyInteger, 0) = 0;
        *QueueUpload(DummyNormalized, 0) = 0;
    }

    // Even with rear-plane texturing disabled, the descriptors must have
    // valid images in the declared layout before the first depth dispatch.
    for (u32 i = 0; i < 2; ++i)
    {
        auto& image = ClearImages[i];
        if (image.Initialized && (!(GPU3D.RenderDispCnt & (1 << 14)) || !(ClearDirty & (1 << i))))
            continue;
        auto* pixels = QueueUpload(image, 0);
        for (u32 j = 0; j < 256 * 256; ++j)
        {
            const u16 value = GPU.ReadVRAMFlat_Texture<u16>(0x40000 + i * 0x20000 + j * 2);
            pixels[j] = i == 0 ? RGB6(value) | ((value & 0x8000) ? 0x1F000000u : 0u)
                : ((value & 0x7FFFu) * 0x200 + 0x1FF) | ((value & 0x8000u) << 9);
        }
        ClearDirty &= ~(1u << i);
    }
}

void Vulkan3D::PrepareUniforms(MetaUniform& meta)
{
    meta.DispCnt = GPU3D.RenderDispCnt;
    meta.AlphaRef = GPU3D.RenderAlphaRef;
    const u32 clear = GPU3D.RenderClearAttr1;
    meta.ClearColor = RGBA(clear);
    meta.ClearDepth = (GPU3D.RenderClearAttr2 & 0x7FFF) * 0x200 + 0x1FF;
    meta.ClearAttr = clear & 0x3F008000;
    meta.ClearBitmapOffset[0] = float((GPU3D.RenderClearAttr2 >> 16) & 0xFF) / 256.f;
    meta.ClearBitmapOffset[1] = float(GPU3D.RenderClearAttr2 >> 24) / 256.f;
    for (u32 i = 0; i < 32; ++i)
        meta.ToonTable[i][0] = RGB6(GPU3D.RenderToonTable[i]);
    for (u32 i = 0; i < 34; ++i)
        meta.ToonTable[i][1] = GPU3D.RenderFogDensityTable[i];
    for (u32 i = 0; i < 8; ++i)
        meta.ToonTable[i][2] = RGB6(GPU3D.RenderEdgeTable[i]);
    meta.FogOffset = GPU3D.RenderFogOffset;
    meta.FogShift = GPU3D.RenderFogShift;
    meta.FogColor = RGBA(GPU3D.RenderFogColor);
}

void Vulkan3D::SetVariant(const Polygon& polygon, RenderPolygon& rp, u32& count)
{
    Variant variant {};
    variant.BlendMode = polygon.IsShadowMask ? 4 : (polygon.Attr >> 4) & 3;
    u32 layer = 0;
    u32* previous = nullptr;
    const u32 param = polygon.TexParam;
    if (!polygon.IsShadowMask && (GPU3D.RenderDispCnt & 1) && ((param >> 26) & 7))
    {
        ++LookupCount;
        Textures.GetTexture(param, polygon.TexPalette, variant.Texture, layer, previous,
            [this](Image* image, u32 slot, u32 bitmap) { return QueueCapture(image, slot, bitmap); });
        const auto mode = [param](u32 axis) -> u32 {
            if (!(param & (1u << (16 + axis)))) return 0;
            return (param & (1u << (18 + axis))) ? 2 : 1;
        };
        variant.Sampler = mode(0) + 3 * mode(1);
    }
    rp.TextureLayer = float(layer);
    if (previous && *previous < count && Variants[*previous] == variant)
    {
        rp.Variant = *previous;
        return;
    }

    // Group by array, sampler and shading mode. Layers of the same image
    // deliberately share a dispatch, even with a different palette or base.
    u32 index = count;
    while (index && !(Variants[index - 1] == variant))
        --index;
    if (index)
        --index;
    else
    {
        if (count == MaxVariants)
            throw Failure {"too many raster variants"};
        index = count++;
        Variants[index] = variant;
        UpdateTexture(index, variant);
    }
    rp.Variant = index;
    if (previous)
        *previous = index;
}

void Vulkan3D::ComputeBarrier(bool indirect)
{
    VkMemoryBarrier2 barrier {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    if (indirect)
    {
        barrier.dstStageMask |= VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        barrier.dstAccessMask |= VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
    }
    VkDependencyInfo dep {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(Cmd, &dep);
}

void Vulkan3D::Dispatch(const MetaUniform& meta, u32 numIndices, bool wbuffer)
{
    const auto bindSet = [&](u32 index) {
        vkCmdBindDescriptorSets(Cmd, VK_PIPELINE_BIND_POINT_COMPUTE, PipelineLayout,
                                0, 1, &Sets[index], 0, nullptr);
    };
    const auto bindPipeline = [&](u32 index) {
        vkCmdBindPipeline(Cmd, VK_PIPELINE_BIND_POINT_COMPUTE, Pipelines[index]);
    };
    const auto dispatch = [&](u32 pipeline, u32 x, u32 y = 1, u32 z = 1) {
        bindPipeline(pipeline);
        vkCmdDispatch(Cmd, x, y, z);
    };

    // Pipeline indices follow ComputeRenderer3D::ShaderCompileStep.
    bindSet(0);
    dispatch(21, TileCount * AreaScale / 64); // Clear coarse masks, including empty scenes.
    if (numIndices)
    {
        ComputeBarrier();
        dispatch(22, (meta.NumVariants + 31) / 32); // Clear indirect counts.
        const u32 groups = (numIndices + 31) / 32;
        dispatch(wbuffer, std::min(groups, SpanGroupsPerRow), (groups + SpanGroupsPerRow - 1) / SpanGroupsPerRow);
        ComputeBarrier();
        dispatch(2, (meta.NumPolygons + 31) / 32, TilesX * Scale / 8, TilesY * Scale / 4);
        ComputeBarrier();
        dispatch(23, (meta.NumVariants + 31) / 32); // Prefix sums by variant.
        ComputeBarrier(true);
        bindPipeline(24);
        vkCmdDispatchIndirect(Cmd, Buffers[Bins].Handle, offsetof(BinHeader, SortWorkWorkCount));
        ComputeBarrier(true);

        // Variants scatter to distinct GPU-assigned slots, but their descriptors
        // span the same three arrays. Order only those compute storage writes
        // between dispatches. The depth pass below makes all three readable.
        const auto tileWrite = [&](Binding binding) {
            VkBufferMemoryBarrier2 barrier {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            barrier.srcStageMask = barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            barrier.srcAccessMask = barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.buffer = Buffers[binding].Handle;
            barrier.size = VK_WHOLE_SIZE;
            return barrier;
        };
        const VkBufferMemoryBarrier2 tiles[] {tileWrite(ColorTiles), tileWrite(DepthTiles), tileWrite(AttrTiles)};
        VkDependencyInfo tileWrites {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        tileWrites.bufferMemoryBarrierCount = std::size(tiles);
        tileWrites.pBufferMemoryBarriers = tiles;

        const bool highlight = meta.DispCnt & (1 << 1);
        const u32 plain[] = {5, 5, highlight ? 9u : 7u, 5, 19};
        const u32 textured[] = {13, 11, highlight ? 17u : 15u, 11, 19};
        u32 previousPipeline = UINT32_MAX;
        for (u32 i = 0; i < meta.NumVariants; ++i)
        {
            const auto& variant = Variants[i];
            const auto* image = variant.Texture;
            const u32 pipeline = (image ? textured : plain)[variant.BlendMode] + wbuffer;
            if (pipeline != previousPipeline)
            {
                bindPipeline(pipeline);
                previousPipeline = pipeline;
            }
            bindSet(i);
            PushConstants push {};
            push.Variant = i;
            if (image)
            {
                push.InvTextureSize[0] = 1.f / float(image->Width);
                push.InvTextureSize[1] = 1.f / float(image->Height);
            }
            vkCmdPushConstants(Cmd, PipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
            if (i)
                vkCmdPipelineBarrier2(Cmd, &tileWrites);
            vkCmdDispatchIndirect(Cmd, Buffers[Bins].Handle, i * sizeof(BinHeader::VariantWorkCount[0]));
        }
    }
    ComputeBarrier();
    dispatch(3 + wbuffer, TilesX * Scale, TilesY * Scale); // Depth, shadows and blending.
    // This dependency also retires the preceding 2D batch's compute reads
    // before the final pass overwrites either output on the same queue.
    ComputeBarrier();

    const u32 effects = ((meta.DispCnt >> 5) & 1) | ((meta.DispCnt >> 6) & 2) | ((meta.DispCnt >> 2) & 4);
    dispatch(25 + effects, Width * Scale / 32, Height * Scale);
    if (Scale > 1)
    {
        ComputeBarrier();
        dispatch(33, Width / 32, Height); // Native, alpha-weighted guest/capture resolve.
    }

    VkMemoryBarrier2 barrier {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    VkDependencyInfo dep {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &barrier;
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    if (numIndices)
    {
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier2(Cmd, &dep);
        const VkBufferCopy copy {3 * sizeof(u32), FrameBytes, sizeof(u32)};
        vkCmdCopyBuffer(Cmd, Buffers[Bins].Handle, Buffers[Output].Handle, 1, &copy);
        barrier.srcStageMask |= VK_PIPELINE_STAGE_2_COPY_BIT;
        barrier.srcAccessMask |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
    }
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_2_COPY_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                            VK_ACCESS_2_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier2(Cmd, &dep);
}

void Vulkan3D::Submit()
{
    u8 dirty = 0;
    const bool changed = Textures.Update(dirty);
    ClearDirty |= dirty;
    if (HasScene && !changed && GPU3D.RenderFrameIdentical)
    {
        ++Stats.reused;
        LatencyTrace::Mark("vk3d.reused");
        return;
    }

    if (GPU3D.RenderNumPolygons > MaxPolygons)
        throw Failure {"polygon RAM limit"};
    // Reclaim cold arrays only between scenes, when the previous fence is done.
    if (CachedBytes > 128u * 1024 * 1024)
        Textures.Reset();
    UploadCount = LookupCount = CaptureCount = 0;
    PrepareClearBitmap();
    MetaUniform meta {};
    PrepareUniforms(meta);
    auto* polygons = static_cast<RenderPolygon*>(Buffers[Polygons].Mapped);
    Builder builder {static_cast<SpanSetupY*>(Buffers[YSpans].Mapped),
                     static_cast<SetupIndices*>(Buffers[Indices].Mapped), s32(Scale)};
    builder.IndexCapacity = SpanLimit;
    bool wbuffer = false;
    for (u32 i = 0; i < GPU3D.RenderNumPolygons; ++i)
    {
        const auto* poly = GPU3D.RenderPolygonRAM[i];
        if (!poly)
            throw Failure {"missing polygon"};
        if (poly->Degenerate)
            continue;

        RenderPolygon rp {};
        if (!builder.Add(*poly, meta.NumPolygons, rp))
            throw Failure {"invalid polygon or span range"};
        if (meta.NumPolygons == 0)
            wbuffer = poly->WBuffer;
        SetVariant(*poly, rp, meta.NumVariants);
        polygons[meta.NumPolygons++] = rp;
    }
    if (builder.NumIndices)
        PrepareSpans(builder.NumIndices);
    else
        UpdateTexture(0, {});

    std::memcpy(Buffers[Meta].Mapped, &meta, sizeof(meta));
    Check(vkResetCommandPool(Device, CommandPool, 0), "vkResetCommandPool");
    VkCommandBufferBeginInfo begin {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    Check(vkBeginCommandBuffer(Cmd, &begin), "vkBeginCommandBuffer");
    RecordUploads();
    Dispatch(meta, builder.NumIndices, wbuffer);
    Check(vkEndCommandBuffer(Cmd), "vkEndCommandBuffer");

    VkSubmitInfo submit {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &Cmd;
    Check(vkResetFences(Device, 1, &Fence), "vkResetFences");
    Check(vkQueueSubmit(View.queue, 1, &submit, Fence), "vkQueueSubmit");
    Pending = true;
    BinnedScene = builder.NumIndices != 0;
    ++Stats.submitted;
    Stats.textureUploads += UploadCount;
    Stats.captureCopies += CaptureCount;
    Stats.textureHits += LookupCount - UploadCount - CaptureCount;
    LatencyTrace::Mark("vk3d.submitted", meta.NumPolygons);
    LatencyTrace::Mark("vk3d.variants", meta.NumVariants);
    LatencyTrace::Mark("vk3d.texture_uploads", UploadCount);
    LatencyTrace::Mark("vk3d.capture_copies", CaptureCount);
    LatencyTrace::Mark("vk3d.texture_hits", LookupCount - UploadCount - CaptureCount);
}

void Vulkan3D::Fail(Failure failure)
{
    if (!Failed)
    {
        Platform::Log(Platform::Warn, "Vulkan 3D %ux failed at %s (VkResult %d).\n",
                      Scale, failure.Reason, int(failure.Result));
        LatencyTrace::Mark("vk3d.failed", failure.Result);
    }
    Failed = true;
    DeviceLost = failure.Result == VK_ERROR_DEVICE_LOST;
}

void Vulkan3D::RenderFrame()
{
    FinishRendering();
    if (Failed)
        return;
    try
    {
        Submit();
    }
    catch (Failure failure)
    {
        Fail(failure);
    }
    catch (const std::bad_alloc&)
    {
        Fail({"scene allocation", VK_ERROR_OUT_OF_HOST_MEMORY});
    }
}

void Vulkan3D::FinishRendering()
{
    if (!Pending || Failed)
        return;

    // Keep line 215 asynchronous. Wait only for this scene, on the first
    // consumer or before reusing/destroying resources, never for presentation.
    LatencyTrace::Mark("vk3d.wait.begin");
    const VkResult result = vkWaitForFences(Device, 1, &Fence, VK_TRUE, SceneWaitTimeout);
    LatencyTrace::Mark("vk3d.wait.end");
    Pending = result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST;
    if (result != VK_SUCCESS)
    {
        Fail({"vkWaitForFences", result});
        return;
    }
    const auto* output = static_cast<const u32*>(Buffers[Output].Mapped);
    if (BinnedScene)
    {
        const u32 workTiles = output[Width * Height];
        Stats.peakWorkTiles = std::max(Stats.peakWorkTiles, workTiles);
        if (workTiles > Stats.workTileCapacity)
        {
            Fail({"tile work capacity"});
            return;
        }
    }
    HasScene = true;
}

u32* Vulkan3D::GetLine(int line)
{
    FinishRendering();
    if (Failed || GPU3D.AbortFrame || u32(line) >= Height)
    {
        std::fill_n(ScrolledLine, Width, 0u);
        return ScrolledLine;
    }
    auto* row = static_cast<u32*>(Buffers[Output].Mapped) + line * Width;
    return ScrollLine(row, ScrolledLine, GPU3D.GetRenderXPos());
}
}

u32 Vulkan3DRequestedScale(u32 configured) noexcept
{
    const char* setting = std::getenv("MELONDS_VULKAN_3D_SCALE");
    if (setting && setting[0] && !setting[1] && Vulkan3DSpan::IsValidScale(setting[0] - '0'))
        return setting[0] - '0';
    return Vulkan3DSpan::IsValidScale(configured) ? configured : 1;
}

std::unique_ptr<Renderer3D> CreateVulkan3D(GPU3D& gpu, const VulkanDeviceView& view)
{
    return CreateVulkan3D(gpu, view, Vulkan3DRequestedScale(1));
}

std::unique_ptr<Renderer3D> CreateVulkan3D(GPU3D& gpu, const VulkanDeviceView& view, u32 scale)
{
    if (!Vulkan3DSpan::IsValidScale(scale))
        scale = 1;
    const u32 requested = scale;
    for (;;)
    {
        try
        {
            auto renderer = std::make_unique<Vulkan3D>(gpu, view, scale);
            if (renderer->Init())
            {
                renderer->Stats.requestedScale = requested;
                LatencyTrace::Mark("vk3d.scale", scale);
                LatencyTrace::Mark("vk3d.work_tiles", renderer->Stats.workTileCapacity);
                return renderer;
            }
            if (renderer->DeviceLost)
                return nullptr;
        }
        catch (const std::bad_alloc&)
        {
            Platform::Log(Platform::Warn, "Out of host memory creating Vulkan 3D.\n");
        }
        if (scale == 1)
            return nullptr;
        scale /= 2;
        Platform::Log(Platform::Warn, "Retrying Vulkan 3D at %ux.\n", scale);
    }
}

bool Vulkan3DHasFailed(const Renderer3D& renderer) noexcept
{
    const auto* vk = dynamic_cast<const Vulkan3D*>(&renderer);
    return vk && vk->Failed;
}

bool Vulkan3DOutput(const Renderer3D& renderer, VkDescriptorBufferInfo& output) noexcept
{
    const auto* vk = dynamic_cast<const Vulkan3D*>(&renderer);
    return vk && vk->GetOutput(output);
}

bool Vulkan3DScaledOutput(const Renderer3D& renderer, VkDescriptorBufferInfo& output, u32& scale) noexcept
{
    const auto* vk = dynamic_cast<const Vulkan3D*>(&renderer);
    return vk && vk->GetScaledOutput(output, scale);
}

bool GetVulkan3DStats(const Renderer3D& renderer, Vulkan3DStats& stats) noexcept
{
    const auto* vk = dynamic_cast<const Vulkan3D*>(&renderer);
    if (!vk)
        return false;
    stats = vk->Stats;
    return true;
}

void Vulkan3DSetCaptureSource(Renderer3D& renderer, const Renderer& source, VulkanCaptureSource lookup) noexcept
{
    if (auto* vk = dynamic_cast<Vulkan3D*>(&renderer))
    {
        vk->CaptureOwner = &source;
        vk->CaptureLookup = lookup;
    }
}
}
