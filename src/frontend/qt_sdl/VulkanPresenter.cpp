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

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

// The loader is opened at runtime, so that melonDS still starts without it
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#ifndef _WIN32
// These are the same types as in Xlib.h, which would also define macros like Status, None and
// Success. The platform headers of Vulkan don't need anything else, so there's no dependency on
// the ones of X11 and Wayland either.
typedef struct _XDisplay Display;
typedef unsigned long Window;
typedef unsigned long VisualID;
#include <vulkan/vulkan_xlib.h>
#ifdef WAYLAND_ENABLED
#include <vulkan/vulkan_wayland.h>
#endif
#endif

#ifndef VK_EXT_swapchain_maintenance1
#error "The Vulkan headers are too old, version 1.3.241 or newer is required"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#ifdef MELONDS_VULKAN_PROBE
#include <filesystem>
#include <fstream>
#endif

#include "VulkanDeviceView.h"
#include "VulkanPresenter.h"

#include "duckstation/window_info.h"
#include "LatencyTrace.h"
#include "Platform.h"
#include "xxhash/xxhash.h"

#include "VulkanPresenter_vert.h"
#include "VulkanPresenter_frag.h"

namespace Platform = melonDS::Platform;
using Platform::Log;
using Platform::LogLevel;
namespace LatencyTrace = melonDS::LatencyTrace;

namespace
{

// Some errors can be temporary while the window is changing. Only give up once there was
// no successful present for this long, and more than a few attempts were made.
constexpr int kMaxFailures = 10;
constexpr std::chrono::seconds kFailureTimeout {2};

// Textures are kept for this many frames after they were last needed. The OSD changes size
// all the time.
constexpr int kMaxTextureAge = 60;

// Replaced swapchains which may still be in use by the display. No new ones are created
// while there are this many.
constexpr size_t kMaxRetiredSwapchains = 4;

// No swapchain has nearly this many images, so if this many presents seem to be pending,
// their fences don't work.
constexpr size_t kMaxPresentFences = 32;

// How long to wait for the GPU and the display when closing a presenter. Anything which is
// still in use after that is not destroyed, but handed over to the device.
constexpr uint64_t kTeardownTimeout = 500'000'000; // ns

// Anything larger than this is not a plausible pipeline cache.
constexpr uint64_t kMaxPipelineCacheSize = 256 * 1024 * 1024;

// Whether to replace swapchains which are suboptimal despite having the right size.
#ifdef _WIN32
constexpr bool kReplaceSuboptimal = false;
#else
constexpr bool kReplaceSuboptimal = true;
#endif

// The GPU time of each frame in nanoseconds, by window. The value is taken by the time, and
// labels have to be static.
constexpr const char* kGpuTimeLabels[] =
    {"vk_gpu_ns.window0", "vk_gpu_ns.window1", "vk_gpu_ns.window2", "vk_gpu_ns.window3"};

// The size of each texture copied from an image on the GPU, by window and layer of that image.
// Both are traced at the same time with the same value, so only the label tells them apart.
constexpr const char* kGpuCopyLabels[][2] =
{
    {"vk_gpu_copy.window0.top", "vk_gpu_copy.window0.bottom"},
    {"vk_gpu_copy.window1.top", "vk_gpu_copy.window1.bottom"},
    {"vk_gpu_copy.window2.top", "vk_gpu_copy.window2.bottom"},
    {"vk_gpu_copy.window3.top", "vk_gpu_copy.window3.bottom"},
};

#define VULKAN_INSTANCE_FUNCTIONS(X) \
    X(vkCreateDevice) \
    X(vkDestroyInstance) \
    X(vkDestroySurfaceKHR) \
    X(vkEnumerateDeviceExtensionProperties) \
    X(vkEnumeratePhysicalDevices) \
    X(vkGetDeviceProcAddr) \
    X(vkGetPhysicalDeviceFeatures2) \
    X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceProperties2) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR)

#define VULKAN_DEVICE_FUNCTIONS(X) \
    X(vkAcquireNextImageKHR) \
    X(vkAllocateCommandBuffers) \
    X(vkAllocateDescriptorSets) \
    X(vkAllocateMemory) \
    X(vkBeginCommandBuffer) \
    X(vkBindBufferMemory) \
    X(vkBindImageMemory) \
    X(vkCmdBeginRendering) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdBindPipeline) \
    X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImage) \
    X(vkCmdDraw) \
    X(vkCmdEndRendering) \
    X(vkCmdPipelineBarrier2) \
    X(vkCmdPushConstants) \
    X(vkCmdResetQueryPool) \
    X(vkCmdSetScissor) \
    X(vkCmdSetViewport) \
    X(vkCmdWriteTimestamp2) \
    X(vkCreateBuffer) \
    X(vkCreateCommandPool) \
    X(vkCreateDescriptorPool) \
    X(vkCreateDescriptorSetLayout) \
    X(vkCreateFence) \
    X(vkCreateGraphicsPipelines) \
    X(vkCreateImage) \
    X(vkCreateImageView) \
    X(vkCreatePipelineCache) \
    X(vkCreatePipelineLayout) \
    X(vkCreateQueryPool) \
    X(vkCreateSampler) \
    X(vkCreateSemaphore) \
    X(vkCreateShaderModule) \
    X(vkCreateSwapchainKHR) \
    X(vkDestroyBuffer) \
    X(vkDestroyCommandPool) \
    X(vkDestroyDescriptorPool) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkDestroyDevice) \
    X(vkDestroyFence) \
    X(vkDestroyImage) \
    X(vkDestroyImageView) \
    X(vkDestroyPipeline) \
    X(vkDestroyPipelineCache) \
    X(vkDestroyPipelineLayout) \
    X(vkDestroyQueryPool) \
    X(vkDestroySampler) \
    X(vkDestroySemaphore) \
    X(vkDestroyShaderModule) \
    X(vkDestroySwapchainKHR) \
    X(vkEndCommandBuffer) \
    X(vkFreeMemory) \
    X(vkGetBufferMemoryRequirements) \
    X(vkGetDeviceQueue) \
    X(vkGetFenceStatus) \
    X(vkGetImageMemoryRequirements) \
    X(vkGetPipelineCacheData) \
    X(vkGetQueryPoolResults) \
    X(vkGetSemaphoreCounterValue) \
    X(vkGetSwapchainImagesKHR) \
    X(vkMapMemory) \
    X(vkQueuePresentKHR) \
    X(vkQueueSubmit2) \
    X(vkResetCommandPool) \
    X(vkResetFences) \
    X(vkUpdateDescriptorSets) \
    X(vkWaitForFences) \
    X(vkWaitSemaphores)

struct Loader
{
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    PFN_vkCreateInstance vkCreateInstance = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties vkEnumerateInstanceExtensionProperties = nullptr;
    PFN_vkEnumerateInstanceLayerProperties vkEnumerateInstanceLayerProperties = nullptr;
    PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion = nullptr;

    Loader()
    {
        // This is never unloaded, some drivers don't cope well with that.
#ifdef _WIN32
        HMODULE lib = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!lib)
            return;

        vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            reinterpret_cast<void*>(GetProcAddress(lib, "vkGetInstanceProcAddr")));
#else
        void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib)
            return;

        vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
#endif
        if (!vkGetInstanceProcAddr)
            return;

#define X(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(nullptr, #name));
        X(vkCreateInstance)
        X(vkEnumerateInstanceExtensionProperties)
        X(vkEnumerateInstanceLayerProperties)
        X(vkEnumerateInstanceVersion)
#undef X
    }

    bool valid() const
    {
        // vkEnumerateInstanceVersion doesn't exist in Vulkan 1.0
        return vkCreateInstance && vkEnumerateInstanceExtensionProperties
            && vkEnumerateInstanceLayerProperties && vkEnumerateInstanceVersion;
    }
};

const Loader& GetLoader()
{
    static const Loader loader;
    return loader;
}

// Precedes the data in the pipeline cache file. Drivers are supposed to reject data which they
// can't use, but they don't have to notice if it's damaged.
struct PipelineCacheHeader
{
    // These have to match exactly.
    char magic[8] = {'M', 'E', 'L', 'O', 'N', 'V', 'K', 'C'};
    uint32_t version = 1;
    uint32_t vendorID = 0, deviceID = 0, driverVersion = 0;
    uint8_t uuid[VK_UUID_SIZE] = {};

    uint64_t size = 0, hash = 0;
};
static_assert(sizeof(PipelineCacheHeader) == 56, "this is a file format, there can't be any padding");

// Must match the shaders
struct PushConstants
{
    float matrix[4];
    float translation[2];
    float sourceSize[2];
    float outputScale[2];
    uint32_t linear;
};

const char* ResultName(VkResult res)
{
    switch (res)
    {
#define X(name) case name: return #name;
        X(VK_SUCCESS)
        X(VK_NOT_READY)
        X(VK_TIMEOUT)
        X(VK_INCOMPLETE)
        X(VK_SUBOPTIMAL_KHR)
        X(VK_ERROR_OUT_OF_HOST_MEMORY)
        X(VK_ERROR_OUT_OF_DEVICE_MEMORY)
        X(VK_ERROR_INITIALIZATION_FAILED)
        X(VK_ERROR_DEVICE_LOST)
        X(VK_ERROR_MEMORY_MAP_FAILED)
        X(VK_ERROR_LAYER_NOT_PRESENT)
        X(VK_ERROR_EXTENSION_NOT_PRESENT)
        X(VK_ERROR_FEATURE_NOT_PRESENT)
        X(VK_ERROR_INCOMPATIBLE_DRIVER)
        X(VK_ERROR_TOO_MANY_OBJECTS)
        X(VK_ERROR_FORMAT_NOT_SUPPORTED)
        X(VK_ERROR_UNKNOWN)
        X(VK_ERROR_SURFACE_LOST_KHR)
        X(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR)
        X(VK_ERROR_OUT_OF_DATE_KHR)
        X(VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT)
#undef X
        default: return "unknown error";
    }
}

const char* PresentModeName(VkPresentModeKHR mode)
{
    switch (mode)
    {
        case VK_PRESENT_MODE_IMMEDIATE_KHR: return "IMMEDIATE";
        case VK_PRESENT_MODE_MAILBOX_KHR: return "MAILBOX";
        case VK_PRESENT_MODE_FIFO_KHR: return "FIFO";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
        default: return "other";
    }
}

template<typename T, typename F>
VkResult Enumerate(std::vector<T>& out, F&& func)
{
    VkResult res;
    do
    {
        uint32_t count = 0;
        out.clear();
        res = func(&count, static_cast<T*>(nullptr));
        if (res != VK_SUCCESS || count == 0)
            return res;

        out.resize(count);
        res = func(&count, out.data());
        out.resize(res == VK_SUCCESS ? count : 0);
    }
    while (res == VK_INCOMPLETE);

    return res;
}

bool IsOutOfMemory(VkResult res)
{
    return res == VK_ERROR_OUT_OF_HOST_MEMORY || res == VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

#ifdef _WIN32
std::wstring ToWide(const std::string& str)
{
    int length = MultiByteToWideChar(CP_UTF8, 0, str.data(), int(str.size()), nullptr, 0);
    std::wstring out(size_t(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.data(), int(str.size()), out.data(), length);
    return out;
}
#endif

unsigned long GetProcessNumber()
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<unsigned long>(getpid());
#endif
}

// Replaces the target in a single step. The paths are UTF-8, and have to be in the same directory.
bool MoveOverFile(const std::string& source, const std::string& target)
{
#ifdef _WIN32
    return MoveFileExW(ToWide(source).c_str(), ToWide(target).c_str(), MOVEFILE_REPLACE_EXISTING);
#else
    return rename(source.c_str(), target.c_str()) == 0;
#endif
}

void RemoveFile(const std::string& path)
{
#ifdef _WIN32
    DeleteFileW(ToWide(path).c_str());
#else
    unlink(path.c_str());
#endif
}

// Unless specified otherwise, the output of a failed Vulkan call is undefined. This makes
// sure that cleaning up after it is safe.
template<typename T>
VkResult Created(VkResult res, T& handle)
{
    if (res != VK_SUCCESS)
        handle = VK_NULL_HANDLE;
    return res;
}

// The instance extension which creates surfaces for this type of window, null if there is none.
const char* GetSurfaceExtension(WindowInfo::Type type)
{
    switch (type)
    {
#ifdef _WIN32
        case WindowInfo::Type::Win32: return VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
#else
        case WindowInfo::Type::X11: return VK_KHR_XLIB_SURFACE_EXTENSION_NAME;
#ifdef WAYLAND_ENABLED
        case WindowInfo::Type::Wayland: return VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME;
#endif
#endif
        default: return nullptr;
    }
}

// F is the type of the function with this name. It's only available if its extension was enabled,
// which isn't the case if the instance was created for another type of window.
template<typename F, typename Info>
VkResult CreateSurface(VkInstance instance, const char* name, const Info& info, VkSurfaceKHR& surface)
{
    auto create = reinterpret_cast<F>(GetLoader().vkGetInstanceProcAddr(instance, name));
    if (!create)
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    return Created(create(instance, &info, nullptr, &surface), surface);
}

// Device extensions which can be used to measure or reduce latency, for diagnostics. Each of the
// features has a structure which consists of a single VkBool32.
struct LatencyExtension
{
    const char* name;
    VkStructureType feature; // VK_STRUCTURE_TYPE_MAX_ENUM if there is none
};

constexpr LatencyExtension kLatencyExtensions[] =
{
    {"VK_KHR_swapchain_maintenance1", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT},
    {"VK_EXT_swapchain_maintenance1", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT},
    {"VK_KHR_present_id", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR},
    {"VK_KHR_present_wait", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR},
#ifdef VK_KHR_present_id2
    {"VK_KHR_present_id2", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR},
#endif
#ifdef VK_KHR_present_wait2
    {"VK_KHR_present_wait2", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR},
#endif
    {"VK_NV_low_latency2", VK_STRUCTURE_TYPE_MAX_ENUM},
#ifdef VK_AMD_anti_lag
    {"VK_AMD_anti_lag", VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD},
#endif
};

bool HasExtension(const std::vector<VkExtensionProperties>& extensions, const char* name)
{
    return std::any_of(extensions.begin(), extensions.end(),
        [&](const VkExtensionProperties& ext) { return !strcmp(ext.extensionName, name); });
}

VKAPI_ATTR VkBool32 VKAPI_CALL OnDebugMessage(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
    const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
    bool error = severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    Log(error ? LogLevel::Error : LogLevel::Warn, "Vulkan validation %s: %s\n",
        error ? "error" : "warning", data->pMessage);
    return VK_FALSE;
}

// Filtering straight alpha would bleed the color of transparent pixels into the
// visible ones, so convert to premultiplied alpha first.
void CopyPremultiplied(uint32_t* __restrict dst, const uint32_t* __restrict src, size_t count)
{
    for (size_t i = 0; i < count; i++)
    {
        uint32_t c = src[i];
        uint32_t a = c >> 24;

        // x * a / 255, rounded to nearest
        uint32_t rb = (c & 0x00FF00FF) * a + 0x00800080;
        rb = ((rb + ((rb >> 8) & 0x00FF00FF)) >> 8) & 0x00FF00FF;
        uint32_t g = ((c >> 8) & 0xFF) * a + 0x80;
        g = (g + (g >> 8)) & 0x0000FF00;

        dst[i] = (a << 24) | rb | g;
    }
}

}

struct VulkanPresenter::Device
{
    struct Pipelines
    {
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkPipeline opaque = VK_NULL_HANDLE;
        VkPipeline blended = VK_NULL_HANDLE;
    };

    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT vkDestroyDebugUtilsMessengerEXT = nullptr;
    bool surfaceMaintenanceKHR = false;
    bool surfaceMaintenanceEXT = false;

    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memoryProperties {};
    uint32_t maxTextureSize = 0;

    VkDevice device = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkQueueFamilyProperties queueProperties {};
    VkQueue queue = VK_NULL_HANDLE;

    // Nanoseconds per tick
    float timestampPeriod = 0.f;

    // Not needed for presenting. Compilers make use of it when targeting Vulkan 1.3, for
    // compute shaders in particular.
    bool hasMaintenance4 = false;

    // VK_KHR_swapchain_maintenance1 or the EXT version of it. Without this there is no
    // direct way to tell when a present is done with its semaphore.
    bool hasPresentFences = false;

    bool lost = false;

    VkSampler nearestSampler = VK_NULL_HANDLE;
    VkSampler linearSampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkShaderModule vertexShader = VK_NULL_HANDLE;
    VkShaderModule fragmentShader = VK_NULL_HANDLE;

    // One entry per swapchain format, which is nearly always a single one.
    std::vector<Pipelines> pipelines;

    // Null if it couldn't be created, everything works without it.
    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    PipelineCacheHeader pipelineCacheHeader;
    std::string pipelineCachePath;

    // Display the windows one after the other instead of all at once. A combined present for
    // two windows was measured to return about 4 ms later than one for just the primary one.
    bool serialPresents = true;

    // Only used during presentBatch(), these are here to avoid allocating every frame.
    std::vector<BatchItem*> submitted, deferred;
    std::vector<VkSemaphore> presentSemaphores;
    std::vector<VkSwapchainKHR> presentSwapchains;
    std::vector<uint32_t> presentImages;
    std::vector<VkFence> presentFences;
    std::vector<VkResult> presentResults;

#define X(name) PFN_##name name = nullptr;
    VULKAN_INSTANCE_FUNCTIONS(X)
    VULKAN_DEVICE_FUNCTIONS(X)
#undef X

    // Presenters which were closed, but whose resources were still in use at that point.
    std::vector<std::unique_ptr<Impl>> orphans;

    Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    ~Device();

    // Destroys the orphans which are no longer in use.
    void releaseOrphans(uint64_t timeout);

    // Windows which share the device have to be of the same type.
    bool createInstance(WindowInfo::Type windowType);
    bool createDevice(VkSurfaceKHR surface);

    // Returns the queue family to use, or -1 if the device isn't suitable.
    int findQueueFamily(VkPhysicalDevice candidate, VkSurfaceKHR surface, VkQueueFamilyProperties& familyProperties);

    void logLatencyExtensions(const std::vector<VkExtensionProperties>& available,
        const std::vector<const char*>& enabled) const;

    void createPipelineCache(const VkPhysicalDeviceProperties& properties);
    std::vector<uint8_t> loadPipelineCache() const;
    void savePipelineCache() const;

    // Returns null on failure.
    const Pipelines* getPipelines(VkFormat format);
    VkPipeline createPipeline(VkFormat format, bool blended);

    VkResult allocateMemory(const VkMemoryRequirements& requirements,
        VkMemoryPropertyFlags properties, VkDeviceMemory* memory);

    bool check(VkResult res, const char* what)
    {
        if (res == VK_SUCCESS)
            return true;

        Log(LogLevel::Error, "Vulkan: %s failed: %s (%d)\n", what, ResultName(res), int(res));
        if (res == VK_ERROR_DEVICE_LOST)
            lost = true;
        return false;
    }
};

bool VulkanPresenter::Device::createInstance(WindowInfo::Type windowType)
{
    const char* surfaceExtension = GetSurfaceExtension(windowType);
    if (!surfaceExtension)
    {
        Log(LogLevel::Warn, "Vulkan: windows of type %d are not supported\n", int(windowType));
        return false;
    }

    const Loader& loader = GetLoader();
    uint32_t version = 0;
    if (!loader.valid() || loader.vkEnumerateInstanceVersion(&version) != VK_SUCCESS
        || version < VK_API_VERSION_1_3)
    {
        Log(LogLevel::Warn, "Vulkan: no loader with support for Vulkan 1.3 found\n");
        return false;
    }

    std::vector<VkExtensionProperties> available;
    VkResult res = Enumerate(available, [&](uint32_t* count, VkExtensionProperties* out)
        { return loader.vkEnumerateInstanceExtensionProperties(nullptr, count, out); });
    if (!check(res, "vkEnumerateInstanceExtensionProperties"))
        return false;

    std::vector<const char*> extensions = {VK_KHR_SURFACE_EXTENSION_NAME, surfaceExtension};
    for (const char* name : extensions)
    {
        if (!HasExtension(available, name))
        {
            Log(LogLevel::Warn, "Vulkan: %s is not supported\n", name);
            return false;
        }
    }

    // Both are requirements of the device extension of the same name.
    if (HasExtension(available, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME))
    {
        surfaceMaintenanceKHR = HasExtension(available, "VK_KHR_surface_maintenance1");
        surfaceMaintenanceEXT = HasExtension(available, "VK_EXT_surface_maintenance1");
        if (surfaceMaintenanceKHR || surfaceMaintenanceEXT)
            extensions.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
        if (surfaceMaintenanceKHR)
            extensions.push_back("VK_KHR_surface_maintenance1");
        if (surfaceMaintenanceEXT)
            extensions.push_back("VK_EXT_surface_maintenance1");
    }

    std::vector<const char*> layers;
    const char* validation = getenv("MELONDS_VULKAN_VALIDATION");
    bool debugMessages = false;
    if (validation && validation[0] && strcmp(validation, "0"))
    {
        const char* layerName = "VK_LAYER_KHRONOS_validation";
        std::vector<VkLayerProperties> availableLayers;
        Enumerate(availableLayers, loader.vkEnumerateInstanceLayerProperties);

        if (std::any_of(availableLayers.begin(), availableLayers.end(),
            [&](const VkLayerProperties& layer) { return !strcmp(layer.layerName, layerName); }))
        {
            layers.push_back(layerName);

            // The extension may come from either the loader or the layer.
            std::vector<VkExtensionProperties> layerExtensions;
            Enumerate(layerExtensions, [&](uint32_t* count, VkExtensionProperties* out)
                { return loader.vkEnumerateInstanceExtensionProperties(layerName, count, out); });
            debugMessages = HasExtension(available, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)
                || HasExtension(layerExtensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            if (debugMessages)
                extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            Log(LogLevel::Info, "Vulkan: validation enabled\n");
        }
        else
            Log(LogLevel::Warn, "Vulkan: validation was requested, but the layer is not installed\n");
    }

    VkApplicationInfo appInfo {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName = "melonDS";
    appInfo.pEngineName = "melonDS";
    appInfo.apiVersion = VK_API_VERSION_1_3;

    VkDebugUtilsMessengerCreateInfoEXT messengerInfo {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    messengerInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
        | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    messengerInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
        | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    messengerInfo.pfnUserCallback = OnDebugMessage;

    VkInstanceCreateInfo info {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pNext = debugMessages ? &messengerInfo : nullptr;
    info.pApplicationInfo = &appInfo;
    info.enabledLayerCount = uint32_t(layers.size());
    info.ppEnabledLayerNames = layers.data();
    info.enabledExtensionCount = uint32_t(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();

    if (!check(Created(loader.vkCreateInstance(&info, nullptr, &instance), instance), "vkCreateInstance"))
        return false;

    bool complete = true;
#define X(name) \
    name = reinterpret_cast<PFN_##name>(loader.vkGetInstanceProcAddr(instance, #name)); \
    complete = complete && name;
    VULKAN_INSTANCE_FUNCTIONS(X)
#undef X
    if (!complete)
    {
        Log(LogLevel::Error, "Vulkan: the instance is missing required functions\n");
        return false;
    }

    if (debugMessages)
    {
        auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            loader.vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
        vkDestroyDebugUtilsMessengerEXT = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            loader.vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (create && vkDestroyDebugUtilsMessengerEXT)
            Created(create(instance, &messengerInfo, nullptr, &messenger), messenger);
    }

    return true;
}

int VulkanPresenter::Device::findQueueFamily(VkPhysicalDevice candidate, VkSurfaceKHR surface,
    VkQueueFamilyProperties& familyProperties)
{
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(candidate, &properties);
    if (properties.apiVersion < VK_API_VERSION_1_3)
        return -1;

    std::vector<VkExtensionProperties> extensions;
    Enumerate(extensions, [&](uint32_t* count, VkExtensionProperties* out)
        { return vkEnumerateDeviceExtensionProperties(candidate, nullptr, count, out); });
    if (!HasExtension(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
        return -1;

    VkPhysicalDeviceVulkan13Features features13 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features features12 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &features13};
    VkPhysicalDeviceFeatures2 features {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features12};
    vkGetPhysicalDeviceFeatures2(candidate, &features);
    if (!features12.timelineSemaphore || !features13.synchronization2 || !features13.dynamicRendering)
        return -1;

    VkFormatProperties format;
    vkGetPhysicalDeviceFormatProperties(candidate, VK_FORMAT_B8G8R8A8_UNORM, &format);
    constexpr VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
        | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((format.optimalTilingFeatures & needed) != needed)
        return -1;

    std::vector<VkQueueFamilyProperties> families;
    Enumerate(families, [&](uint32_t* count, VkQueueFamilyProperties* out)
    {
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, count, out);
        return VK_SUCCESS;
    });

    // Compute is only needed by renderers which share the device. Any device with graphics
    // support has a family with both, but nothing guarantees that it can present.
    for (VkQueueFlags flags : {VkQueueFlags(VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT), VkQueueFlags(VK_QUEUE_GRAPHICS_BIT)})
    {
        for (uint32_t i = 0; i < families.size(); i++)
        {
            // With Wayland, Mesa claims that every device supports the surface. If the compositor
            // can't use images of this one, that's only noticeable by not getting any formats.
            VkBool32 supported = VK_FALSE;
            uint32_t formatCount = 0;
            if ((families[i].queueFlags & flags) == flags
                && vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface, &supported) == VK_SUCCESS
                && supported
                && vkGetPhysicalDeviceSurfaceFormatsKHR(candidate, surface, &formatCount, nullptr) == VK_SUCCESS
                && formatCount)
            {
                familyProperties = families[i];
                return int(i);
            }
        }
    }

    return -1;
}

bool VulkanPresenter::Device::createDevice(VkSurfaceKHR surface)
{
    std::vector<VkPhysicalDevice> candidates;
    VkResult res = Enumerate(candidates, [&](uint32_t* count, VkPhysicalDevice* out)
        { return vkEnumeratePhysicalDevices(instance, count, out); });
    if (!check(res, "vkEnumeratePhysicalDevices"))
        return false;

    int bestScore = -1;
    for (VkPhysicalDevice candidate : candidates)
    {
        VkQueueFamilyProperties familyProperties {};
        int family = findQueueFamily(candidate, surface, familyProperties);
        if (family < 0)
            continue;

        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(candidate, &properties);

        int score;
        switch (properties.deviceType)
        {
            case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: score = 3; break;
            case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: score = 2; break;
            case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: score = 1; break;
            default: score = 0; break;
        }

        if (score > bestScore)
        {
            bestScore = score;
            physicalDevice = candidate;
            queueFamily = uint32_t(family);
            queueProperties = familyProperties;
        }
    }

    if (!physicalDevice)
    {
        Log(LogLevel::Warn, "Vulkan: none of the %d devices supports Vulkan 1.3 and presenting to this window\n",
            int(candidates.size()));
        return false;
    }

    VkPhysicalDeviceDriverProperties driver {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    vkGetPhysicalDeviceProperties2(physicalDevice, &properties);
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memoryProperties);
    maxTextureSize = properties.properties.limits.maxImageDimension2D;
    timestampPeriod = properties.properties.limits.timestampPeriod;

    std::vector<VkExtensionProperties> available;
    Enumerate(available, [&](uint32_t* count, VkExtensionProperties* out)
        { return vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, count, out); });

    std::vector<const char*> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    const char* maintenance = nullptr;
    if (surfaceMaintenanceKHR && HasExtension(available, "VK_KHR_swapchain_maintenance1"))
        maintenance = "VK_KHR_swapchain_maintenance1";
    else if (surfaceMaintenanceEXT && HasExtension(available, "VK_EXT_swapchain_maintenance1"))
        maintenance = "VK_EXT_swapchain_maintenance1";

    // The structures of the KHR and EXT versions are identical.
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenanceFeatures
        {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
    if (maintenance)
    {
        VkPhysicalDeviceFeatures2 features {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &maintenanceFeatures};
        vkGetPhysicalDeviceFeatures2(physicalDevice, &features);
        hasPresentFences = maintenanceFeatures.swapchainMaintenance1;
        if (hasPresentFences)
            extensions.push_back(maintenance);
    }

    // Vulkan 1.3 requires this, so it should always be there.
    VkPhysicalDeviceVulkan13Features supported13 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 supported {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &supported13};
    vkGetPhysicalDeviceFeatures2(physicalDevice, &supported);
    hasMaintenance4 = supported13.maintenance4;

    VkPhysicalDeviceVulkan13Features features13 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    features13.pNext = hasPresentFences ? &maintenanceFeatures : nullptr;
    features13.synchronization2 = VK_TRUE;
    features13.dynamicRendering = VK_TRUE;
    features13.maintenance4 = hasMaintenance4;
    VkPhysicalDeviceVulkan12Features features12 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &features13};
    features12.timelineSemaphore = VK_TRUE;

    float priority = 1.f;
    VkDeviceQueueCreateInfo queueInfo {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queueInfo.queueFamilyIndex = queueFamily;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;

    VkDeviceCreateInfo info {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features12};
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queueInfo;
    info.enabledExtensionCount = uint32_t(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();

    VkDevice newDevice = VK_NULL_HANDLE;
    if (!check(vkCreateDevice(physicalDevice, &info, nullptr, &newDevice), "vkCreateDevice"))
        return false;

    bool complete = true;
#define X(name) \
    name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(newDevice, #name)); \
    complete = complete && name;
    VULKAN_DEVICE_FUNCTIONS(X)
#undef X
    if (!complete)
    {
        // Should be impossible, everything here is part of Vulkan 1.3 or VK_KHR_swapchain.
        Log(LogLevel::Error, "Vulkan: the device is missing required functions\n");
        if (vkDestroyDevice)
            vkDestroyDevice(newDevice, nullptr);
        else
            vkDestroyInstance = nullptr; // the instance has to outlive the device
        return false;
    }
    device = newDevice;
    vkGetDeviceQueue(device, queueFamily, 0, &queue);

    uint32_t version = properties.properties.apiVersion;
    Log(LogLevel::Info, "Vulkan: using %s, driver %s %s, Vulkan %u.%u.%u, queue family %u, present fences: %s\n",
        properties.properties.deviceName, driver.driverName, driver.driverInfo,
        VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version), VK_API_VERSION_PATCH(version),
        queueFamily, hasPresentFences ? maintenance : "no");
    logLatencyExtensions(available, extensions);

    const char* serial = getenv("MELONDS_VULKAN_SERIAL_PRESENT");
    serialPresents = !serial || strcmp(serial, "0");
    Log(LogLevel::Info, "Vulkan: multi-window present: %s\n",
        serialPresents ? "serial, primary first" : "batch (MELONDS_VULKAN_SERIAL_PRESENT=0)");

    createPipelineCache(properties.properties);

    VkSamplerCreateInfo samplerInfo {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_NEAREST;
    if (!check(Created(vkCreateSampler(device, &samplerInfo, nullptr, &nearestSampler), nearestSampler), "vkCreateSampler"))
        return false;
    samplerInfo.magFilter = samplerInfo.minFilter = VK_FILTER_LINEAR;
    if (!check(Created(vkCreateSampler(device, &samplerInfo, nullptr, &linearSampler), linearSampler), "vkCreateSampler"))
        return false;

    const VkDescriptorSetLayoutBinding bindings[] =
    {
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &nearestSampler},
        {2, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &linearSampler},
    };
    VkDescriptorSetLayoutCreateInfo setLayoutInfo {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    setLayoutInfo.bindingCount = uint32_t(std::size(bindings));
    setLayoutInfo.pBindings = bindings;
    if (!check(Created(vkCreateDescriptorSetLayout(device, &setLayoutInfo, nullptr, &setLayout), setLayout), "vkCreateDescriptorSetLayout"))
        return false;

    const VkPushConstantRange range =
        {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushConstants)};
    VkPipelineLayoutCreateInfo layoutInfo {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &setLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &range;
    if (!check(Created(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &pipelineLayout), pipelineLayout), "vkCreatePipelineLayout"))
        return false;

    VkShaderModuleCreateInfo shaderInfo {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    shaderInfo.codeSize = sizeof(kVulkanPresenterVert);
    shaderInfo.pCode = kVulkanPresenterVert;
    if (!check(Created(vkCreateShaderModule(device, &shaderInfo, nullptr, &vertexShader), vertexShader), "vkCreateShaderModule"))
        return false;
    shaderInfo.codeSize = sizeof(kVulkanPresenterFrag);
    shaderInfo.pCode = kVulkanPresenterFrag;
    return check(Created(vkCreateShaderModule(device, &shaderInfo, nullptr, &fragmentShader), fragmentShader), "vkCreateShaderModule");
}

// This only covers the device. Some of these also depend on what the surface supports.
void VulkanPresenter::Device::logLatencyExtensions(const std::vector<VkExtensionProperties>& available,
    const std::vector<const char*>& enabled) const
{
    std::string text;
    for (const LatencyExtension& extension : kLatencyExtensions)
    {
        const char* state = "unavailable";
        if (std::any_of(enabled.begin(), enabled.end(), [&](const char* name) { return !strcmp(name, extension.name); }))
            state = "enabled";
        else if (HasExtension(available, extension.name))
        {
            struct { VkStructureType sType; void* pNext; VkBool32 supported; } feature {extension.feature, nullptr, VK_TRUE};
            static_assert(sizeof(feature) == sizeof(VkPhysicalDevicePresentIdFeaturesKHR));
            if (extension.feature != VK_STRUCTURE_TYPE_MAX_ENUM)
            {
                feature.supported = VK_FALSE;
                VkPhysicalDeviceFeatures2 features {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &feature};
                vkGetPhysicalDeviceFeatures2(physicalDevice, &features);
            }
            state = feature.supported ? "supported" : "feature missing";
        }

        text += text.empty() ? "" : ", ";
        text += extension.name;
        text += "=";
        text += state;
    }
    Log(LogLevel::Info, "Vulkan: latency extensions: %s\n", text.c_str());
}

void VulkanPresenter::Device::createPipelineCache(const VkPhysicalDeviceProperties& properties)
{
    PipelineCacheHeader& header = pipelineCacheHeader;
    header.vendorID = properties.vendorID;
    header.deviceID = properties.deviceID;
    header.driverVersion = properties.driverVersion;
    memcpy(header.uuid, properties.pipelineCacheUUID, sizeof(header.uuid));

    // The driver isn't part of the name, so that updating it replaces the old file.
    char name[64];
    snprintf(name, sizeof(name), "vulkan-pipelines-%04x-%04x.bin", header.vendorID, header.deviceID);
    pipelineCachePath = Platform::GetLocalFilePath(name);

    std::vector<uint8_t> data = loadPipelineCache();
    VkPipelineCacheCreateInfo info {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    info.initialDataSize = data.size();
    info.pInitialData = data.data();
    VkResult res = Created(vkCreatePipelineCache(device, &info, nullptr, &pipelineCache), pipelineCache);
    if (res == VK_SUCCESS && !data.empty())
    {
        header.size = data.size();
        header.hash = XXH3_64bits(data.data(), data.size());
    }
    else if (res != VK_SUCCESS && !data.empty())
    {
        info.initialDataSize = 0;
        info.pInitialData = nullptr;
        res = Created(vkCreatePipelineCache(device, &info, nullptr, &pipelineCache), pipelineCache);
    }

    if (res != VK_SUCCESS)
        Log(LogLevel::Warn, "Vulkan: continuing without a pipeline cache: %s (%d)\n", ResultName(res), int(res));
    else
        Log(LogLevel::Info, "Vulkan: loaded %u bytes of cached pipelines\n", unsigned(header.size));
}

// Returns nothing if there is no file, or if it's damaged or from another device or driver.
std::vector<uint8_t> VulkanPresenter::Device::loadPipelineCache() const
{
    if (!Platform::FileExists(pipelineCachePath))
        return {};
    Platform::FileHandle* file = Platform::OpenFile(pipelineCachePath, Platform::FileMode::Read);
    if (!file)
        return {};

    const PipelineCacheHeader& expected = pipelineCacheHeader;
    PipelineCacheHeader header;
    std::vector<uint8_t> data;

    uint64_t length = Platform::FileLength(file);
    bool valid = length > sizeof(header) && length <= sizeof(header) + kMaxPipelineCacheSize
        && Platform::FileRead(&header, sizeof(header), 1, file) == 1
        && !memcmp(&header, &expected, offsetof(PipelineCacheHeader, size))
        && header.size == length - sizeof(header);
    if (valid)
    {
        data.resize(size_t(header.size));
        valid = Platform::FileRead(data.data(), 1, data.size(), file) == data.size()
            && XXH3_64bits(data.data(), data.size()) == header.hash;
    }
    Platform::CloseFile(file);

    // Vulkan's own header has to fit as well.
    VkPipelineCacheHeaderVersionOne vulkanHeader {};
    if (valid && data.size() >= sizeof(vulkanHeader))
        memcpy(&vulkanHeader, data.data(), sizeof(vulkanHeader));
    valid = valid && vulkanHeader.headerSize >= sizeof(vulkanHeader) && vulkanHeader.headerSize <= data.size()
        && vulkanHeader.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE
        && vulkanHeader.vendorID == expected.vendorID && vulkanHeader.deviceID == expected.deviceID
        && !memcmp(vulkanHeader.pipelineCacheUUID, expected.uuid, sizeof(expected.uuid));

    if (!valid)
    {
        Log(LogLevel::Info, "Vulkan: ignoring the pipeline cache, it's damaged or from another driver\n");
        return {};
    }
    return data;
}

void VulkanPresenter::Device::savePipelineCache() const
{
    size_t size = 0;
    if (!pipelineCache || lost || vkGetPipelineCacheData(device, pipelineCache, &size, nullptr) != VK_SUCCESS
        || !size || size > kMaxPipelineCacheSize)
        return;

    std::vector<uint8_t> data(size);
    if (vkGetPipelineCacheData(device, pipelineCache, &size, data.data()) != VK_SUCCESS || !size)
        return;
    data.resize(size);

    PipelineCacheHeader header = pipelineCacheHeader;
    header.size = size;
    header.hash = XXH3_64bits(data.data(), size);
    if (header.size == pipelineCacheHeader.size && header.hash == pipelineCacheHeader.hash)
        return; // nothing was added

    // Other instances may be reading or writing this file, or this one might get killed. So
    // write a separate file, and only replace the old one once it's complete.
    static std::atomic<unsigned> counter {0};
    std::string path = pipelineCachePath + "." + std::to_string(GetProcessNumber())
        + "-" + std::to_string(counter++) + ".tmp";
    Platform::FileHandle* file = Platform::OpenFile(path, Platform::FileMode::Write);
    if (!file)
        return; // this already logs the error

    bool written = Platform::FileWrite(&header, sizeof(header), 1, file) == 1
        && Platform::FileWrite(data.data(), 1, size, file) == size
        && Platform::FileFlush(file);
    Platform::CloseFile(file);

    if (!written || !MoveOverFile(path, pipelineCachePath))
    {
        Log(LogLevel::Warn, "Vulkan: failed to save the pipeline cache\n");
        RemoveFile(path);
    }
}

const VulkanPresenter::Device::Pipelines* VulkanPresenter::Device::getPipelines(VkFormat format)
{
    for (const Pipelines& entry : pipelines)
    {
        if (entry.format == format)
            return &entry;
    }

    Pipelines entry;
    entry.format = format;
    entry.opaque = createPipeline(format, false);
    entry.blended = createPipeline(format, true);
    if (!entry.opaque || !entry.blended)
    {
        vkDestroyPipeline(device, entry.opaque, nullptr);
        vkDestroyPipeline(device, entry.blended, nullptr);
        return nullptr;
    }

    pipelines.push_back(entry);
    return &pipelines.back();
}

VkPipeline VulkanPresenter::Device::createPipeline(VkFormat format, bool blended)
{
    VkPipelineShaderStageCreateInfo stages[2] {};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertexShader;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragmentShader;
    stages[1].pName = "main";

    // The vertices are generated by the shader.
    VkPipelineVertexInputStateCreateInfo vertexInput {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};

    VkPipelineInputAssemblyStateCreateInfo inputAssembly {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

    VkPipelineViewportStateCreateInfo viewport {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;

    // The transform may mirror the image, so don't cull anything.
    VkPipelineRasterizationStateCreateInfo rasterization {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterization.polygonMode = VK_POLYGON_MODE_FILL;
    rasterization.cullMode = VK_CULL_MODE_NONE;
    rasterization.lineWidth = 1.f;

    VkPipelineMultisampleStateCreateInfo multisample {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    // Premultiplied alpha. The output's own alpha stays at 1, as it was cleared.
    VkPipelineColorBlendAttachmentState attachment {};
    attachment.blendEnable = blended;
    attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    attachment.colorBlendOp = VK_BLEND_OP_ADD;
    attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;

    VkPipelineColorBlendStateCreateInfo colorBlend {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &attachment;

    const VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = uint32_t(std::size(dynamicStates));
    dynamic.pDynamicStates = dynamicStates;

    VkPipelineRenderingCreateInfo rendering {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &format;

    VkGraphicsPipelineCreateInfo info {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertexInput;
    info.pInputAssemblyState = &inputAssembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &rasterization;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &colorBlend;
    info.pDynamicState = &dynamic;
    info.layout = pipelineLayout;

    VkPipeline pipeline = VK_NULL_HANDLE;
    if (!check(vkCreateGraphicsPipelines(device, pipelineCache, 1, &info, nullptr, &pipeline), "vkCreateGraphicsPipelines"))
        return VK_NULL_HANDLE;
    return pipeline;
}

VkResult VulkanPresenter::Device::allocateMemory(const VkMemoryRequirements& requirements,
    VkMemoryPropertyFlags properties, VkDeviceMemory* memory)
{
    for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; i++)
    {
        if (!(requirements.memoryTypeBits & (1u << i))
            || (memoryProperties.memoryTypes[i].propertyFlags & properties) != properties)
            continue;

        VkMemoryAllocateInfo info {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        info.allocationSize = requirements.size;
        info.memoryTypeIndex = i;
        return Created(vkAllocateMemory(device, &info, nullptr, memory), *memory);
    }

    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

struct VulkanPresenter::Impl
{
    enum class Status
    {
        Ok,
        Retry,
        Failed,

        // Would take too long while another window is waiting to be displayed.
        Deferred,
    };

    struct Texture
    {
        uint32_t width = 0, height = 0;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
        VkDescriptorSet descriptorSet = VK_NULL_HANDLE;

        // Frames since this was last needed.
        int age = 0;
    };

    struct HostBuffer
    {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        uint8_t* data = nullptr;
    };

    // Everything used by one submission. There is only one of these, so that no more than one
    // frame can be queued up. It can be reused once the timeline semaphore has reached its value.
    struct FrameSlot
    {
        // Set until it's known that the GPU is done with this.
        bool inFlight = false;
        uint64_t value = 0;

        VkCommandPool commandPool = VK_NULL_HANDLE;
        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;

        HostBuffer staging;
        std::vector<Texture> textures;

        // Keeps the images this copies from alive while it's in flight.
        std::vector<std::shared_ptr<const void>> sources;

        // Only used if tracing is enabled. The label is set if this frame is being timed.
        VkQueryPool queryPool = VK_NULL_HANDLE;
        const char* timeLabel = nullptr;
        LatencyTrace::FrameId traceFrame = 0;
    };

    struct SwapchainImage
    {
        VkImage image = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;

        // Signaled by the submission, waited on by the present. This belongs to the
        // image and not to the frame slot, because the submission finishing says nothing
        // about the present. Getting the same image back does.
        VkSemaphore rendered = VK_NULL_HANDLE;
    };

    struct PresentFence
    {
        VkFence fence = VK_NULL_HANDLE;
        bool pending = false;
    };

    struct Swapchain
    {
        VkSwapchainKHR handle = VK_NULL_HANDLE;
        std::vector<SwapchainImage> images;
        std::vector<PresentFence> fences;

        // These are set when it's retired. The surface only if it was lost, in which case
        // it's destroyed along with the last swapchain that was created for it.
        uint64_t lastValue = 0;
        bool marked = false; // see markRetiredSwapchains()
        VkSurfaceKHR surface = VK_NULL_HANDLE;
    };

    // One texture, and where its contents come from. Can be drawn by several layers.
    struct Upload
    {
        // Of the texture. For an image, this is larger than the layer if it's scaled.
        uint32_t width, height;
        bool opaque;
        size_t texture;

        // Either an image, or pixels and their place in the staging buffer
        const VulkanFrameSource* source;
        uint32_t sourceLayer;
        const void* pixels;
        VkDeviceSize offset;
    };

    struct Draw
    {
        const Layer* layer;
        size_t texture;
    };

    // If this is orphaned, the device owns it instead of the other way around.
    std::shared_ptr<Device> owner;
    Device* device = nullptr;
    WindowInfo window;
    bool ok = false;

    VkSurfaceKHR surface = VK_NULL_HANDLE;
    bool surfaceLost = false;

    Swapchain swapchain;
    VkSwapchainCreateInfoKHR swapchainInfo {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    Device::Pipelines pipelines;

    // Oldest first. They're also destroyed in that order.
    std::vector<Swapchain> retiredSwapchains;

    // The swapchain can't be used anymore.
    bool swapchainInvalid = false;
    // The window might have changed its size.
    bool checkExtent = false;
    // It still works, but the driver has asked for a new one. Always set along with checkExtent.
    bool swapchainSuboptimal = false;
    // The swapchain has replaced a suboptimal one of the same size.
    bool suboptimalReplaced = false;
    // Whether anything was queued for display since the swapchain was created.
    bool swapchainShown = false;
    uint32_t requestedWidth = 0, requestedHeight = 0;
    int failures = 0;
    std::chrono::steady_clock::time_point firstFailure;

    // An acquire semaphore which is going to be signaled, but isn't waited on by anything.
    VkSemaphore abandonedAcquire = VK_NULL_HANDLE;

    VkSemaphore timeline = VK_NULL_HANDLE;
    uint64_t lastValue = 0;
    FrameSlot slot;

    // Set by submitFrame() for queuePresents().
    uint32_t imageIndex = 0;
    size_t fenceIndex = 0;

    // The image which there wasn't enough memory for. Doesn't keep it alive.
    std::weak_ptr<const void> rejectedSource;

    // Identifies the window in the latency trace.
    int traceWindow = 0;

    // Scale of the last image from the GPU, only for the log.
    uint32_t loggedScale = 0;

    // Only used during submitFrame(), these are here to avoid allocating every frame.
    std::vector<Upload> uploads;
    std::vector<Draw> draws;
    std::vector<VkImageMemoryBarrier2> barriers;

    bool init();

    // Destroys everything and returns true, unless something is still in use after the
    // timeout. In that case, this can be called again later.
    bool release(uint64_t timeout);
    static void close(std::unique_ptr<Impl>& impl);

    // Permanent, unlike the other two
    Status fail(VkResult res, const char* what);
    Status retry(VkResult res, const char* what);
    Status retryAcquired(VkResult res, const char* what);

    bool submitEmpty(VkSemaphore wait);
    bool consumeAbandonedAcquire();

    VkResult createSurface();
    bool chooseFormat(VkSurfaceFormatKHR& format, VkResult& res);
    Status prepareSwapchain();
    VkResult createSwapchainImages(VkFormat format);
    void retireSwapchain();
    void markRetiredSwapchains();
    bool destroyRetiredSwapchains(uint64_t timeout);
    bool isFinished(uint64_t value, uint64_t timeout);
    bool isUnused(const Swapchain& entry, uint64_t timeout);
    VkResult reservePresentFence(size_t& index);

    VkResult createTexture(uint32_t width, uint32_t height, Texture& texture);
    void destroyTexture(Texture& texture);
    bool destroyIdleTextures();
    VkResult reserveBuffer(HostBuffer& buffer, VkDeviceSize size, VkBufferUsageFlags usage);
    void destroyBuffer(HostBuffer& buffer);
    bool accepts(const VulkanFrameSource& source) const;
    const VulkanFrameSource* usableSource(const Layer& layer) const;
    VkResult upload(const Layer* layers, size_t count, bool allowCreating);

    void beginTiming();
    void readTiming();

    VkResult record(const SwapchainImage& target);

    // Checks if the previous frame is finished, and makes the slot available if so.
    Status reclaimFrame();
    Status prepareFrame();

    // Does everything up to submitting the frame. After Ok, it has to be displayed with
    // queuePresents(). Only returns Deferred if hurry is set.
    Status submitFrame(const BatchItem& item, bool hurry);
    void traceUploads(uint32_t scale, bool pixels);
    static void queuePresents(Device& d, BatchItem* const* items, size_t count);
    Status finishPresent(VkResult res);

    // Destroys what is no longer in use. This can take a while, so it's best done when
    // nothing is waiting to be displayed.
    void collectGarbage();

    static Result toResult(Status status);

#ifdef MELONDS_VULKAN_PROBE
    // A texture which is being read back, and its place in the buffer.
    struct Probe
    {
        uint32_t width, height;
        uint32_t sourceLayer;
        VkDeviceSize offset;
    };

    // These belong to the frame slot. The frames are the ones which were saved already.
    HostBuffer probeBuffer;
    std::vector<Probe> probes;
    uint64_t probeFrame = 0;
    std::vector<uint64_t> probedFrames;

    void recordProbes();
    void saveProbes();
#endif
};

bool VulkanPresenter::Impl::init()
{
    VkResult res = createSurface();
    if (!device->check(res, "creating the surface"))
        return false;

    if (!device->device && !device->createDevice(surface))
        return false;

    Device& d = *device;

    // A device which was created for another window might not work with this one.
    VkBool32 supported = VK_FALSE;
    res = d.vkGetPhysicalDeviceSurfaceSupportKHR(d.physicalDevice, d.queueFamily, surface, &supported);
    if (!d.check(res, "vkGetPhysicalDeviceSurfaceSupportKHR"))
        return false;
    if (!supported)
    {
        Log(LogLevel::Warn, "Vulkan: the device can't present to this window\n");
        return false;
    }

    // The swapchain is created when it's first needed, since the window might not be
    // visible yet. But do create the pipelines now, so that the first frame isn't delayed.
    VkSurfaceFormatKHR format;
    if (!chooseFormat(format, res))
        return d.check(res, "choosing a surface format");
    if (!d.getPipelines(format.format))
        return false;

    VkSemaphoreTypeCreateInfo typeInfo {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo timelineInfo {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &typeInfo};
    if (!d.check(Created(d.vkCreateSemaphore(d.device, &timelineInfo, nullptr, &timeline), timeline), "vkCreateSemaphore"))
        return false;

    VkCommandPoolCreateInfo poolInfo {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    poolInfo.queueFamilyIndex = d.queueFamily;
    if (!d.check(Created(d.vkCreateCommandPool(d.device, &poolInfo, nullptr, &slot.commandPool), slot.commandPool), "vkCreateCommandPool"))
        return false;

    VkCommandBufferAllocateInfo bufferInfo {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    bufferInfo.commandPool = slot.commandPool;
    bufferInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    bufferInfo.commandBufferCount = 1;
    if (!d.check(d.vkAllocateCommandBuffers(d.device, &bufferInfo, &slot.commandBuffer), "vkAllocateCommandBuffers"))
        return false;

    VkSemaphoreCreateInfo semaphoreInfo {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (!d.check(Created(d.vkCreateSemaphore(d.device, &semaphoreInfo, nullptr, &slot.acquired), slot.acquired), "vkCreateSemaphore"))
        return false;

    return true;
}

bool VulkanPresenter::Impl::release(uint64_t timeout)
{
    Device& d = *device;
    ok = false;

    if (d.device)
    {
        retireSwapchain();

        if (!consumeAbandonedAcquire())
            return false;
        if (timeline && !isFinished(lastValue, timeout))
            return false;
        if (!destroyRetiredSwapchains(timeout))
            return false;

#ifdef MELONDS_VULKAN_PROBE
        saveProbes();
        destroyBuffer(probeBuffer);
#endif
        for (Texture& texture : slot.textures)
            destroyTexture(texture);
        destroyBuffer(slot.staging);
        d.vkDestroyQueryPool(d.device, slot.queryPool, nullptr);
        d.vkDestroySemaphore(d.device, slot.acquired, nullptr);
        d.vkDestroyCommandPool(d.device, slot.commandPool, nullptr);
        slot = FrameSlot();

        d.vkDestroySemaphore(d.device, timeline, nullptr);
        timeline = VK_NULL_HANDLE;
    }

    d.vkDestroySurfaceKHR(d.instance, surface, nullptr);
    surface = VK_NULL_HANDLE;
    return true;
}

void VulkanPresenter::Impl::close(std::unique_ptr<Impl>& impl)
{
    if (!impl || !impl->device)
        return;

    // This might be the last reference, so it has to stay until everything is released.
    std::shared_ptr<Device> owner = std::move(impl->owner);
    if (impl->release(kTeardownTimeout))
    {
        impl->device = nullptr;
        return;
    }

    Log(LogLevel::Warn, "Vulkan: some resources are still in use, they will be destroyed later\n");
    owner->orphans.push_back(std::move(impl));
}

VulkanPresenter::Impl::Status VulkanPresenter::Impl::fail(VkResult res, const char* what)
{
    device->check(res, what);
    ok = false;
    return Status::Failed;
}

// For errors which might go away, like when the window is changing or memory is low.
VulkanPresenter::Impl::Status VulkanPresenter::Impl::retry(VkResult res, const char* what)
{
    auto now = std::chrono::steady_clock::now();
    if (failures++ == 0)
    {
        firstFailure = now;
        Log(LogLevel::Warn, "Vulkan: %s failed, will retry: %s (%d)\n", what, ResultName(res), int(res));
    }

    if (res == VK_ERROR_DEVICE_LOST || (failures > kMaxFailures && now - firstFailure > kFailureTimeout))
        return fail(res, what);

    // Running out of memory doesn't change anything about the swapchain.
    if (res == VK_ERROR_SURFACE_LOST_KHR)
        surfaceLost = true;
    if (!IsOutOfMemory(res))
        swapchainInvalid = true;
    return Status::Retry;
}

// For errors after acquiring an image. There is no way to give it back without presenting it,
// so the swapchain has to be replaced.
VulkanPresenter::Impl::Status VulkanPresenter::Impl::retryAcquired(VkResult res, const char* what)
{
    if (!slot.inFlight)
    {
        // The frame wasn't submitted, so nothing waits for the acquire either.
        abandonedAcquire = slot.acquired;
        slot.timeLabel = nullptr;
#ifdef MELONDS_VULKAN_PROBE
        probes.clear();
#endif
    }
    swapchainInvalid = true;
    return retry(res, what);
}

// Submits nothing, but signals the next value of the timeline after everything before it.
// Returns false if it has to be tried again later.
bool VulkanPresenter::Impl::submitEmpty(VkSemaphore wait)
{
    VkSemaphoreSubmitInfo waitInfo {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    waitInfo.semaphore = wait;
    waitInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

    VkSemaphoreSubmitInfo signalInfo {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signalInfo.semaphore = timeline;
    signalInfo.value = lastValue + 1;
    signalInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

    VkSubmitInfo2 submitInfo {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submitInfo.waitSemaphoreInfoCount = wait ? 1 : 0;
    submitInfo.pWaitSemaphoreInfos = &waitInfo;
    submitInfo.signalSemaphoreInfoCount = 1;
    submitInfo.pSignalSemaphoreInfos = &signalInfo;

    VkResult res = device->vkQueueSubmit2(device->queue, 1, &submitInfo, VK_NULL_HANDLE);
    if (res == VK_SUCCESS)
        lastValue++;
    else if (res == VK_ERROR_DEVICE_LOST)
        device->lost = true;
    return res == VK_SUCCESS || device->lost;
}

// The semaphore will be signaled at some point, and can't be used or destroyed before that. Wait
// for it with an empty submission, so that the timeline tells when that has happened. Returns
// whether there's nothing left to do.
bool VulkanPresenter::Impl::consumeAbandonedAcquire()
{
    if (!abandonedAcquire || device->lost)
        return true;
    if (!submitEmpty(abandonedAcquire))
        return false;

    abandonedAcquire = VK_NULL_HANDLE;
    slot.inFlight = true;
    slot.value = lastValue;
    return true;
}

VkResult VulkanPresenter::Impl::createSurface()
{
    switch (window.type)
    {
#ifdef _WIN32
        case WindowInfo::Type::Win32:
        {
            VkWin32SurfaceCreateInfoKHR info {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
            info.hinstance = GetModuleHandleW(nullptr);
            info.hwnd = static_cast<HWND>(window.window_handle);
            if (!IsWindow(info.hwnd))
                return VK_ERROR_SURFACE_LOST_KHR;
            return CreateSurface<PFN_vkCreateWin32SurfaceKHR>(
                device->instance, "vkCreateWin32SurfaceKHR", info, surface);
        }
#else
        case WindowInfo::Type::X11:
        {
            VkXlibSurfaceCreateInfoKHR info {VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR};
            info.dpy = static_cast<Display*>(window.display_connection);
            info.window = static_cast<Window>(reinterpret_cast<uintptr_t>(window.window_handle));
            if (!info.dpy || !info.window)
                return VK_ERROR_SURFACE_LOST_KHR;
            return CreateSurface<PFN_vkCreateXlibSurfaceKHR>(
                device->instance, "vkCreateXlibSurfaceKHR", info, surface);
        }
#ifdef WAYLAND_ENABLED
        case WindowInfo::Type::Wayland:
        {
            VkWaylandSurfaceCreateInfoKHR info {VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR};
            info.display = static_cast<wl_display*>(window.display_connection);
            info.surface = static_cast<wl_surface*>(window.window_handle);
            if (!info.display || !info.surface)
                return VK_ERROR_SURFACE_LOST_KHR;
            return CreateSurface<PFN_vkCreateWaylandSurfaceKHR>(
                device->instance, "vkCreateWaylandSurfaceKHR", info, surface);
        }
#endif
#endif
        default:
            return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
}

bool VulkanPresenter::Impl::chooseFormat(VkSurfaceFormatKHR& format, VkResult& res)
{
    std::vector<VkSurfaceFormatKHR> formats;
    res = Enumerate(formats, [&](uint32_t* count, VkSurfaceFormatKHR* out)
        { return device->vkGetPhysicalDeviceSurfaceFormatsKHR(device->physicalDevice, surface, count, out); });
    if (res != VK_SUCCESS)
        return false;

    // The colors are passed through as they are, so this can't be an _SRGB format.
    for (VkFormat wanted : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A8B8G8R8_UNORM_PACK32,
        VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32})
    {
        for (const VkSurfaceFormatKHR& candidate : formats)
        {
            if (candidate.format == wanted && candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            {
                format = candidate;
                return true;
            }
        }
    }

    res = VK_ERROR_FORMAT_NOT_SUPPORTED;
    return false;
}

// Makes sure there is a swapchain which matches the window.
VulkanPresenter::Impl::Status VulkanPresenter::Impl::prepareSwapchain()
{
    Device& d = *device;
    VkResult res;

    if (surfaceLost)
    {
        // The surface has to outlive its swapchains. If the last one already has a surface
        // to destroy, then none were created for the current one.
        retireSwapchain();
        if (!retiredSwapchains.empty() && !retiredSwapchains.back().surface)
            retiredSwapchains.back().surface = surface;
        else
            d.vkDestroySurfaceKHR(d.instance, surface, nullptr);
        surface = VK_NULL_HANDLE;
        bool released = destroyRetiredSwapchains(0);

        // A Wayland compositor may disconnect clients which attach the same extension to a
        // surface twice, so the old one has to be gone first.
        if (!released && window.type == WindowInfo::Type::Wayland)
            return retry(VK_ERROR_SURFACE_LOST_KHR, "releasing the lost surface");

        res = createSurface();
        if (res != VK_SUCCESS)
            return retry(res, "recreating the surface");

        VkBool32 supported = VK_FALSE;
        res = d.vkGetPhysicalDeviceSurfaceSupportKHR(d.physicalDevice, d.queueFamily, surface, &supported);
        if (res != VK_SUCCESS || !supported)
            return retry(res != VK_SUCCESS ? res : VK_ERROR_SURFACE_LOST_KHR, "recreating the surface");

        surfaceLost = false;
    }

    if (swapchain.handle && !swapchainInvalid && !checkExtent)
        return Status::Ok;

    VkSurfaceCapabilitiesKHR caps;
    res = d.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(d.physicalDevice, surface, &caps);
    if (res != VK_SUCCESS)
        return retry(res, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");

    // On Windows and X11, the swapchain always has to match the window exactly. A Wayland surface
    // has no size of its own, it gets the one of the swapchain.
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX)
    {
        extent.width = std::clamp(requestedWidth, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(requestedHeight, caps.minImageExtent.height, caps.maxImageExtent.height);
    }

    // This is the case for minimized windows. There is nothing to do until it's restored.
    if (!extent.width || !extent.height)
        return Status::Retry;

    checkExtent = false;
    const bool suboptimal = std::exchange(swapchainSuboptimal, false);
    bool replaceSuboptimal = false;
    if (swapchain.handle && !swapchainInvalid
        && extent.width == swapchainInfo.imageExtent.width && extent.height == swapchainInfo.imageExtent.height)
    {
        // With Mesa, a suboptimal swapchain stays like that. Apart from the size, the reason can
        // be that it can't be displayed directly, but a new one could. That's not certain though,
        // so if the new one turns out to be suboptimal as well, keep it.
        replaceSuboptimal = kReplaceSuboptimal && suboptimal && !suboptimalReplaced;
        if (!replaceSuboptimal)
            return Status::Ok;
    }
    swapchainInvalid = true; // until everything below has succeeded

    if (retiredSwapchains.size() >= kMaxRetiredSwapchains)
        destroyRetiredSwapchains(0);
    if (retiredSwapchains.size() >= kMaxRetiredSwapchains)
        return retry(VK_TIMEOUT, "waiting for replaced swapchains");

    VkSurfaceFormatKHR format;
    if (!chooseFormat(format, res))
        return retry(res, "choosing a surface format");

    const Device::Pipelines* newPipelines = d.getPipelines(format.format);
    if (!newPipelines)
    {
        ok = false;
        return Status::Failed;
    }

    std::vector<VkPresentModeKHR> modes;
    res = Enumerate(modes, [&](uint32_t* count, VkPresentModeKHR* out)
        { return d.vkGetPhysicalDeviceSurfacePresentModesKHR(d.physicalDevice, surface, count, out); });
    if (res != VK_SUCCESS)
        return retry(res, "vkGetPhysicalDeviceSurfacePresentModesKHR");

    // FIFO is always supported.
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    for (VkPresentModeKHR wanted : {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR})
    {
        if (std::find(modes.begin(), modes.end(), wanted) != modes.end())
        {
            mode = wanted;
            break;
        }
    }

    // OPAQUE is the lowest bit. If it isn't supported, use the first one which is. The
    // output has an alpha of 1 everywhere, so it makes no difference.
    uint32_t alpha = caps.supportedCompositeAlpha & (~caps.supportedCompositeAlpha + 1);

    uint32_t imageCount = caps.minImageCount + 1;
    if (caps.maxImageCount)
        imageCount = std::min(imageCount, caps.maxImageCount);

    VkSwapchainCreateInfoKHR info {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface;
    info.minImageCount = imageCount;
    info.imageFormat = format.format;
    info.imageColorSpace = format.colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VkCompositeAlphaFlagBitsKHR(alpha);
    info.presentMode = mode;
    info.clipped = VK_TRUE;
    info.oldSwapchain = swapchain.handle;

    VkSwapchainKHR newSwapchain = VK_NULL_HANDLE;
    res = Created(d.vkCreateSwapchainKHR(d.device, &info, nullptr, &newSwapchain), newSwapchain);

    // Even if this failed, the old one can't be used anymore.
    retireSwapchain();
    swapchain.handle = newSwapchain;
    swapchainShown = false;
    if (res != VK_SUCCESS)
        return retry(res, "vkCreateSwapchainKHR");

    res = createSwapchainImages(format.format);
    if (res != VK_SUCCESS)
        return retry(res, "setting up the swapchain images");

    // Don't log every step while the window is being resized.
    if (!swapchainInfo.surface || info.presentMode != swapchainInfo.presentMode
        || info.minImageCount != swapchainInfo.minImageCount || info.imageFormat != swapchainInfo.imageFormat
        || info.compositeAlpha != swapchainInfo.compositeAlpha)
    {
        std::string supported;
        for (VkPresentModeKHR m : modes)
            supported += std::string(supported.empty() ? "" : ", ") + PresentModeName(m);

        Log(LogLevel::Info, "Vulkan: presenting with %s (supported: %s), %ux%u, %d images (surface minimum %u, maximum %u), "
            "format %d, color space %d, composite alpha 0x%x\n",
            PresentModeName(mode), supported.c_str(), extent.width, extent.height, int(swapchain.images.size()),
            caps.minImageCount, caps.maxImageCount, int(format.format), int(format.colorSpace), alpha);
    }

    swapchainInfo = info;
    pipelines = *newPipelines;
    swapchainInvalid = false;
    suboptimalReplaced = replaceSuboptimal;
    return Status::Ok;
}

VkResult VulkanPresenter::Impl::createSwapchainImages(VkFormat format)
{
    Device& d = *device;

    std::vector<VkImage> images;
    VkResult res = Enumerate(images, [&](uint32_t* count, VkImage* out)
        { return d.vkGetSwapchainImagesKHR(d.device, swapchain.handle, count, out); });
    if (res != VK_SUCCESS)
        return res;

    for (VkImage image : images)
    {
        // Anything which was created is cleaned up along with the swapchain.
        SwapchainImage& entry = swapchain.images.emplace_back();
        entry.image = image;

        VkImageViewCreateInfo viewInfo {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = format;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        res = Created(d.vkCreateImageView(d.device, &viewInfo, nullptr, &entry.view), entry.view);
        if (res != VK_SUCCESS)
            return res;

        VkSemaphoreCreateInfo semaphoreInfo {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        res = Created(d.vkCreateSemaphore(d.device, &semaphoreInfo, nullptr, &entry.rendered), entry.rendered);
        if (res != VK_SUCCESS)
            return res;
    }

    return VK_SUCCESS;
}

// The swapchain can't be destroyed right away, since the GPU and the display may not be
// done with it yet.
void VulkanPresenter::Impl::retireSwapchain()
{
    if (!swapchain.handle)
        return;

    swapchain.lastValue = lastValue;
    retiredSwapchains.push_back(std::move(swapchain));
    swapchain = Swapchain();
}

// Without present fences, Vulkan has no direct way to tell when a present is done with its
// semaphore. The established alternative is vkQueueWaitIdle, which is defined as waiting for a
// fence signaled by the last submission. An empty submission after the last present is
// equivalent to that, but can be polled and doesn't wait for any later work of the renderer.
//
// This is done in addition to present fences as well. A signaled one is enough to destroy the
// semaphore, but the validation layer (1.3.275) can still be busy with its own state of that
// present on another thread, and then reports the semaphore as in use. It does catch up when
// waiting for a later submission. There's only one of these for each replaced swapchain.
void VulkanPresenter::Impl::markRetiredSwapchains()
{
    if (device->lost || retiredSwapchains.empty() || retiredSwapchains.back().marked)
        return;
    if (!submitEmpty(VK_NULL_HANDLE))
        return; // without present fences, they stay around until this has worked

    for (Swapchain& entry : retiredSwapchains)
    {
        if (!entry.marked)
        {
            entry.marked = true;
            entry.lastValue = lastValue;
        }
    }
}

// Returns whether all of them were destroyed.
bool VulkanPresenter::Impl::destroyRetiredSwapchains(uint64_t timeout)
{
    Device& d = *device;
    markRetiredSwapchains();

    while (!retiredSwapchains.empty() && isUnused(retiredSwapchains.front(), timeout))
    {
        Swapchain& entry = retiredSwapchains.front();
        for (SwapchainImage& image : entry.images)
        {
            d.vkDestroyImageView(d.device, image.view, nullptr);
            d.vkDestroySemaphore(d.device, image.rendered, nullptr);
        }
        d.vkDestroySwapchainKHR(d.device, entry.handle, nullptr);
        for (PresentFence& fence : entry.fences)
            d.vkDestroyFence(d.device, fence.fence, nullptr);
        d.vkDestroySurfaceKHR(d.instance, entry.surface, nullptr);

        retiredSwapchains.erase(retiredSwapchains.begin());
    }

    return retiredSwapchains.empty();
}

// Returns whether the GPU has finished the submission with this value.
bool VulkanPresenter::Impl::isFinished(uint64_t value, uint64_t timeout)
{
    Device& d = *device;

    // Losing the device ends everything that was pending.
    if (d.lost)
        return true;

    VkSemaphoreWaitInfo info {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    info.semaphoreCount = 1;
    info.pSemaphores = &timeline;
    info.pValues = &value;
    VkResult res = d.vkWaitSemaphores(d.device, &info, timeout);
    if (res == VK_ERROR_DEVICE_LOST)
        d.lost = true;
    return res == VK_SUCCESS || d.lost;
}

// Returns whether neither the GPU nor the display use the swapchain or its semaphores.
bool VulkanPresenter::Impl::isUnused(const Swapchain& entry, uint64_t timeout)
{
    Device& d = *device;

    if (!isFinished(entry.lastValue, timeout))
        return false;
    if (d.lost)
        return true;
    if (!d.hasPresentFences)
        return entry.marked;

    std::vector<VkFence> pending;
    for (const PresentFence& fence : entry.fences)
    {
        if (fence.pending)
            pending.push_back(fence.fence);
    }
    if (pending.empty())
        return true;

    VkResult res = d.vkWaitForFences(d.device, uint32_t(pending.size()), pending.data(), VK_TRUE, timeout);
    if (res == VK_ERROR_DEVICE_LOST)
        d.lost = true;
    return res == VK_SUCCESS || d.lost;
}

// Finds or creates a fence for the next present. It only becomes pending with the present.
VkResult VulkanPresenter::Impl::reservePresentFence(size_t& index)
{
    Device& d = *device;
    std::vector<PresentFence>& fences = swapchain.fences;

    for (index = 0; index < fences.size(); index++)
    {
        PresentFence& entry = fences[index];
        if (entry.pending && d.vkGetFenceStatus(d.device, entry.fence) == VK_SUCCESS
            && d.vkResetFences(d.device, 1, &entry.fence) == VK_SUCCESS)
            entry.pending = false;
        if (!entry.pending)
            return VK_SUCCESS;
    }

    if (fences.size() >= kMaxPresentFences)
        return VK_TIMEOUT;

    PresentFence entry;
    VkFenceCreateInfo info {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkResult res = Created(d.vkCreateFence(d.device, &info, nullptr, &entry.fence), entry.fence);
    if (res == VK_SUCCESS)
        fences.push_back(entry);
    return res;
}

// On failure, the caller has to destroy whatever was created.
VkResult VulkanPresenter::Impl::createTexture(uint32_t width, uint32_t height, Texture& texture)
{
    Device& d = *device;
    texture.width = width;
    texture.height = height;

    VkImageCreateInfo imageInfo {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_B8G8R8A8_UNORM;
    imageInfo.extent = {width, height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
#ifdef MELONDS_VULKAN_PROBE
    imageInfo.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
#endif
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult res = Created(d.vkCreateImage(d.device, &imageInfo, nullptr, &texture.image), texture.image);
    if (res != VK_SUCCESS)
        return res;

    VkMemoryRequirements requirements;
    d.vkGetImageMemoryRequirements(d.device, texture.image, &requirements);
    res = d.allocateMemory(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &texture.memory);
    if (res != VK_SUCCESS)
        return res;
    res = d.vkBindImageMemory(d.device, texture.image, texture.memory, 0);
    if (res != VK_SUCCESS)
        return res;

    VkImageViewCreateInfo viewInfo {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = texture.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = imageInfo.format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    res = Created(d.vkCreateImageView(d.device, &viewInfo, nullptr, &texture.view), texture.view);
    if (res != VK_SUCCESS)
        return res;

    // There are only a few textures, but no fixed limit for them. Giving each one its
    // own pool is simpler than managing a shared one.
    const VkDescriptorPoolSize poolSizes[] =
    {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 2},
    };
    VkDescriptorPoolCreateInfo poolInfo {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = uint32_t(std::size(poolSizes));
    poolInfo.pPoolSizes = poolSizes;
    res = Created(d.vkCreateDescriptorPool(d.device, &poolInfo, nullptr, &texture.descriptorPool), texture.descriptorPool);
    if (res != VK_SUCCESS)
        return res;

    VkDescriptorSetAllocateInfo setInfo {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    setInfo.descriptorPool = texture.descriptorPool;
    setInfo.descriptorSetCount = 1;
    setInfo.pSetLayouts = &d.setLayout;
    res = d.vkAllocateDescriptorSets(d.device, &setInfo, &texture.descriptorSet);
    if (res != VK_SUCCESS)
        return res;

    VkDescriptorImageInfo descriptor {VK_NULL_HANDLE, texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = texture.descriptorSet;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    write.pImageInfo = &descriptor;
    d.vkUpdateDescriptorSets(d.device, 1, &write, 0, nullptr);

    return VK_SUCCESS;
}

void VulkanPresenter::Impl::destroyTexture(Texture& texture)
{
    Device& d = *device;
    d.vkDestroyDescriptorPool(d.device, texture.descriptorPool, nullptr);
    d.vkDestroyImageView(d.device, texture.view, nullptr);
    d.vkDestroyImage(d.device, texture.image, nullptr);
    d.vkFreeMemory(d.device, texture.memory, nullptr);
    texture = Texture();
}

// Frees all textures which the current frame hasn't asked for so far. They leave empty entries
// behind, since uploads refer to textures by index. Returns whether there were any.
bool VulkanPresenter::Impl::destroyIdleTextures()
{
    bool found = false;
    for (Texture& texture : slot.textures)
    {
        if (texture.age > 0 && texture.image)
        {
            destroyTexture(texture);
            found = true;
        }
    }
    return found;
}

VkResult VulkanPresenter::Impl::reserveBuffer(HostBuffer& buffer, VkDeviceSize size, VkBufferUsageFlags usage)
{
    if (size <= buffer.size)
        return VK_SUCCESS;

    Device& d = *device;
    destroyBuffer(buffer);

    VkBufferCreateInfo info {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = std::max<VkDeviceSize>(size, 1024 * 1024);
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult res = Created(d.vkCreateBuffer(d.device, &info, nullptr, &buffer.buffer), buffer.buffer);
    if (res != VK_SUCCESS)
        return res;

    VkMemoryRequirements requirements;
    d.vkGetBufferMemoryRequirements(d.device, buffer.buffer, &requirements);
    res = d.allocateMemory(requirements,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &buffer.memory);
    if (res != VK_SUCCESS)
        return res;
    res = d.vkBindBufferMemory(d.device, buffer.buffer, buffer.memory, 0);
    if (res != VK_SUCCESS)
        return res;

    void* data;
    res = d.vkMapMemory(d.device, buffer.memory, 0, VK_WHOLE_SIZE, 0, &data);
    if (res != VK_SUCCESS)
        return res;

    buffer.data = static_cast<uint8_t*>(data);
    buffer.size = info.size;
    return VK_SUCCESS;
}

void VulkanPresenter::Impl::destroyBuffer(HostBuffer& buffer)
{
    Device& d = *device;
    d.vkDestroyBuffer(d.device, buffer.buffer, nullptr);
    d.vkFreeMemory(d.device, buffer.memory, nullptr); // also unmaps it
    buffer = HostBuffer();
}

bool VulkanPresenter::Impl::accepts(const VulkanFrameSource& source) const
{
    static_assert(VulkanFrameSource::Width >= VulkanFrameSource::Height);
    return source.device == device->device && source.image && source.owner
        && source.scale && source.scale <= device->maxTextureSize / VulkanFrameSource::Width
        && source.owner != rejectedSource.lock();
}

// Returns the layer's source, or null if it can't be used and the pixels are needed instead.
const VulkanFrameSource* VulkanPresenter::Impl::usableSource(const Layer& layer) const
{
    bool usable = layer.source && layer.opaque
        && layer.width == VulkanFrameSource::Width && layer.height == VulkanFrameSource::Height
        && layer.sourceLayer < VulkanFrameSource::Layers && accepts(*layer.source);
    return usable ? layer.source : nullptr;
}

// Copies CPU-side layers to the staging buffer, and sets up uploads and draws. Returns
// VK_NOT_READY if it needs to create something, but isn't allowed to.
VkResult VulkanPresenter::Impl::upload(const Layer* layers, size_t count, bool allowCreating)
{
    uploads.clear();
    draws.clear();
    for (Texture& texture : slot.textures)
        texture.age++;

    VkDeviceSize size = 0;
    for (size_t i = 0; i < count; i++)
    {
        const Layer& layer = layers[i];
        const VulkanFrameSource* source = usableSource(layer);
        if ((!source && !layer.pixels) || !layer.width || !layer.height
            || layer.width > device->maxTextureSize || layer.height > device->maxTextureSize)
            continue;

        const uint32_t width = layer.width * (source ? source->scale : 1);
        const uint32_t height = layer.height * (source ? source->scale : 1);

        // Some layouts show the same screen twice.
        auto existing = std::find_if(uploads.begin(), uploads.end(), [&](const Upload& other)
        {
            bool same = source
                ? other.source && other.source->image == source->image && other.sourceLayer == layer.sourceLayer
                : !other.source && other.pixels == layer.pixels;
            return same && other.width == width && other.height == height && other.opaque == layer.opaque;
        });
        if (existing != uploads.end())
        {
            draws.push_back({&layer, existing->texture});
            continue;
        }

        // An age of 0 means that it's already taken by another layer of this frame.
        size_t index = 0;
        while (index < slot.textures.size() && (slot.textures[index].age == 0
            || slot.textures[index].width != width || slot.textures[index].height != height))
            index++;

        if (index == slot.textures.size())
        {
            if (!allowCreating)
                return VK_NOT_READY;

            Texture texture;
            VkResult res = createTexture(width, height, texture);
            if (IsOutOfMemory(res) && destroyIdleTextures())
            {
                // This includes the old ones if the scale has just changed.
                destroyTexture(texture);
                res = createTexture(width, height, texture);
            }
            if (res != VK_SUCCESS)
            {
                destroyTexture(texture);
                if (source && source->scale > 1 && res != VK_ERROR_DEVICE_LOST)
                {
                    // Don't fail over and over again. Native pixels need a lot less.
                    rejectedSource = source->owner;
                    Log(LogLevel::Warn, "Vulkan: window %d can't display images of %ux%u\n",
                        traceWindow, width, height);
                }
                return res;
            }
            slot.textures.push_back(texture);
        }
        slot.textures[index].age = 0;

        uploads.push_back({width, height, layer.opaque, index, source, layer.sourceLayer, layer.pixels, size});
        draws.push_back({&layer, index});
        if (!source)
            size += VkDeviceSize(width) * height * 4;
    }

    if (!allowCreating && size > slot.staging.size)
        return VK_NOT_READY;
    VkResult res = reserveBuffer(slot.staging, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (res != VK_SUCCESS)
        return res;

    for (const Upload& upload : uploads)
    {
        if (upload.source)
            continue;

        size_t pixels = size_t(upload.width) * upload.height;
        uint8_t* dst = slot.staging.data + upload.offset;
        if (upload.opaque)
            memcpy(dst, upload.pixels, pixels * 4);
        else
            CopyPremultiplied(reinterpret_cast<uint32_t*>(dst), static_cast<const uint32_t*>(upload.pixels), pixels);
    }

    return VK_SUCCESS;
}

// Measures the GPU time of the frame. This starts when the GPU gets to it, so it includes
// waiting for the display to release the image, and anything else running at the same time.
void VulkanPresenter::Impl::beginTiming()
{
    Device& d = *device;
    slot.timeLabel = nullptr;
    slot.traceFrame = LatencyTrace::CurrentFrame();
    if (!LatencyTrace::Enabled() || !d.queueProperties.timestampValidBits
        || size_t(traceWindow) >= std::size(kGpuTimeLabels))
        return;

    if (!slot.queryPool)
    {
        VkQueryPoolCreateInfo info {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = 2;
        if (Created(d.vkCreateQueryPool(d.device, &info, nullptr, &slot.queryPool), slot.queryPool) != VK_SUCCESS)
            return;
    }

    d.vkCmdResetQueryPool(slot.commandBuffer, slot.queryPool, 0, 2);
    d.vkCmdWriteTimestamp2(slot.commandBuffer, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, slot.queryPool, 0);
    slot.timeLabel = kGpuTimeLabels[traceWindow];
}

void VulkanPresenter::Impl::readTiming()
{
    Device& d = *device;
    if (!slot.timeLabel)
        return;
    const char* label = slot.timeLabel;
    slot.timeLabel = nullptr;

    uint64_t ticks[2];
    if (d.vkGetQueryPoolResults(d.device, slot.queryPool, 0, 2, sizeof(ticks), ticks, sizeof(ticks[0]),
        VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;

    // The timer may have wrapped around.
    uint64_t elapsed = (ticks[1] - ticks[0]) & (~uint64_t(0) >> (64 - d.queueProperties.timestampValidBits));
    LatencyTrace::Mark(label, LatencyTrace::Detail::Context.Instance, slot.traceFrame,
        int64_t(double(elapsed) * d.timestampPeriod));
}

VkResult VulkanPresenter::Impl::record(const SwapchainImage& target)
{
    Device& d = *device;
    VkCommandBuffer cmd = slot.commandBuffer;
    const VkExtent2D extent = swapchainInfo.imageExtent;

    // If prepareFrame() has already done this, there is nothing left to reset.
    VkResult res = d.vkResetCommandPool(d.device, slot.commandPool, 0);
    if (res != VK_SUCCESS)
        return res;

    VkCommandBufferBeginInfo beginInfo {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    res = d.vkBeginCommandBuffer(cmd, &beginInfo);
    if (res != VK_SUCCESS)
        return res;
    beginTiming();

    auto submitBarriers = [&]()
    {
        VkDependencyInfo dependency {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = uint32_t(barriers.size());
        dependency.pImageMemoryBarriers = barriers.data();
        d.vkCmdPipelineBarrier2(cmd, &dependency);
        barriers.clear();
    };
    auto addBarrier = [&](VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
        VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
        VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess)
    {
        VkImageMemoryBarrier2 barrier {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = srcStage;
        barrier.srcAccessMask = srcAccess;
        barrier.dstStageMask = dstStage;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barriers.push_back(barrier);
    };
    barriers.clear();

    // The previous use of these textures is known to be finished, and their old contents
    // aren't needed.
    for (const Upload& upload : uploads)
        addBarrier(slot.textures[upload.texture].image,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (!uploads.empty())
        submitBarriers();

    for (const Upload& upload : uploads)
    {
        if (upload.source)
        {
            // This copies the bits as they are, and the packed value has the same layout as
            // BGRA8 in memory. Whoever wrote the image has already made it ready for this.
            VkImageCopy region {};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, upload.sourceLayer, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.extent = {upload.width, upload.height, 1};
            d.vkCmdCopyImage(cmd, upload.source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                slot.textures[upload.texture].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            continue;
        }

        VkBufferImageCopy region {};
        region.bufferOffset = upload.offset;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {upload.width, upload.height, 1};
        d.vkCmdCopyBufferToImage(cmd, slot.staging.buffer, slot.textures[upload.texture].image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }

    for (const Upload& upload : uploads)
        addBarrier(slot.textures[upload.texture].image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    // The submission waits for the acquire semaphore at the color output stage, so the
    // transition has to happen after that.
    addBarrier(target.image,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_NONE,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    submitBarriers();

    VkRenderingAttachmentInfo attachment {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    attachment.imageView = target.view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.clearValue.color = {{0.f, 0.f, 0.f, 1.f}};

    VkRenderingInfo rendering {VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, extent};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    d.vkCmdBeginRendering(cmd, &rendering);

    // If the window was just resized, the swapchain can briefly be a different size than
    // the one the layout was made for. Keep physical pixels at 1:1 instead of stretching.
    const VkViewport viewport {0.f, 0.f, float(extent.width), float(extent.height), 0.f, 1.f};
    const VkRect2D scissor {{0, 0}, extent};
    d.vkCmdSetViewport(cmd, 0, 1, &viewport);
    d.vkCmdSetScissor(cmd, 0, 1, &scissor);

    VkPipeline boundPipeline = VK_NULL_HANDLE;
    for (const Draw& draw : draws)
    {
        const Layer& layer = *draw.layer;

        VkPipeline pipeline = layer.opaque ? pipelines.opaque : pipelines.blended;
        if (pipeline != boundPipeline)
        {
            d.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            boundPipeline = pipeline;
        }

        d.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.pipelineLayout, 0, 1,
            &slot.textures[draw.texture].descriptorSet, 0, nullptr);

        PushConstants constants;
        memcpy(constants.matrix, &layer.transform[0], sizeof(constants.matrix));
        memcpy(constants.translation, &layer.transform[4], sizeof(constants.translation));
        constants.sourceSize[0] = float(layer.width);
        constants.sourceSize[1] = float(layer.height);
        constants.outputScale[0] = 2.f / float(extent.width);
        constants.outputScale[1] = 2.f / float(extent.height);
        constants.linear = layer.linear;
        d.vkCmdPushConstants(cmd, d.pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            0, sizeof(constants), &constants);

        d.vkCmdDraw(cmd, 4, 1, 0, 0);
    }

    d.vkCmdEndRendering(cmd);

    // The semaphore signaled by the submission takes care of the present.
    addBarrier(target.image,
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE);
    submitBarriers();

    if (slot.timeLabel)
        d.vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, slot.queryPool, 1);
#ifdef MELONDS_VULKAN_PROBE
    recordProbes();
#endif
    return d.vkEndCommandBuffer(cmd);
}

VulkanPresenter::Result VulkanPresenter::Impl::toResult(Status status)
{
    switch (status)
    {
        case Status::Ok: return Result::Presented;
        case Status::Failed: return Result::Failed;
        default: return Result::Skipped;
    }
}

void VulkanPresenter::Impl::collectGarbage()
{
    if (!retiredSwapchains.empty())
        destroyRetiredSwapchains(0);
    if (!device->orphans.empty())
        device->releaseOrphans(0);
}

VulkanPresenter::Impl::Status VulkanPresenter::Impl::reclaimFrame()
{
    Device& d = *device;

    if (!consumeAbandonedAcquire())
        return retry(VK_ERROR_OUT_OF_DEVICE_MEMORY, "vkQueueSubmit2");
    if (!slot.inFlight)
        return Status::Ok;

    // Never wait for the GPU here. If it can't keep up, drop the new frame instead.
    uint64_t finished = 0;
    VkResult res = d.vkGetSemaphoreCounterValue(d.device, timeline, &finished);
    if (res != VK_SUCCESS)
        return retry(res, "vkGetSemaphoreCounterValue");
    if (finished < slot.value)
        return Status::Retry;

    slot.inFlight = false;
    if (!slot.sources.empty())
        LatencyTrace::Mark("vk_gpu_source_done", LatencyTrace::Detail::Context.Instance, slot.traceFrame, traceWindow);
    slot.sources.clear();
    readTiming();
#ifdef MELONDS_VULKAN_PROBE
    saveProbes();
#endif

    for (size_t i = slot.textures.size(); i-- > 0;)
    {
        if (slot.textures[i].age > kMaxTextureAge)
        {
            destroyTexture(slot.textures[i]);
            slot.textures.erase(slot.textures.begin() + i);
        }
    }

    return Status::Ok;
}

VulkanPresenter::Impl::Status VulkanPresenter::Impl::prepareFrame()
{
    collectGarbage();

    Status status = reclaimFrame();
    if (status != Status::Ok)
        return status;

    VkResult res = device->vkResetCommandPool(device->device, slot.commandPool, 0);
    if (res != VK_SUCCESS)
        return retry(res, "vkResetCommandPool");

    // If it's already known that the swapchain is outdated, don't leave that for later. The
    // first one is only created once there is something to display.
    if (swapchainInfo.surface && (surfaceLost || swapchainInvalid || checkExtent))
        return prepareSwapchain();
    return Status::Ok;
}

VulkanPresenter::Impl::Status VulkanPresenter::Impl::submitFrame(const BatchItem& item, bool hurry)
{
    // Never display a frame which is missing one of the DS screens as if nothing was wrong.
    for (size_t i = 0; i < item.count; i++)
    {
        const Layer& layer = item.layers[i];
        if ((layer.opaque || layer.source) && !layer.pixels && !usableSource(layer))
        {
            Log(LogLevel::Error, "Vulkan: layer %d has no pixels and %s\n", int(i),
                !layer.source ? "no GPU image" : accepts(*layer.source)
                    ? "doesn't fit its GPU image" : "its GPU image is not usable");
            ok = false;
            return Status::Failed;
        }
    }

    if (!item.width || !item.height)
        return Status::Retry;

    if (item.width != requestedWidth || item.height != requestedHeight)
    {
        requestedWidth = item.width;
        requestedHeight = item.height;
        checkExtent = true;
    }

    Device& d = *device;

    Status status = reclaimFrame();
    if (status != Status::Ok)
        return status;

    // Replacing a swapchain can take several milliseconds.
    if (hurry && (!swapchain.handle || surfaceLost || swapchainInvalid || checkExtent))
        return Status::Deferred;
    status = prepareSwapchain();
    if (status != Status::Ok)
        return status;

    // Do everything else which could fail before acquiring an image, since there is no
    // way to give one back without presenting it.
    VkResult res = upload(item.layers, item.count, !hurry);
    if (res == VK_NOT_READY)
        return Status::Deferred;
    if (res != VK_SUCCESS)
        return retry(res, "uploading the layers");

    for (int attempt = 0; ; attempt++)
    {
        if (d.hasPresentFences)
        {
            res = reservePresentFence(fenceIndex);
            if (res == VK_TIMEOUT)
                return fail(res, "waiting for a present fence");
            if (res != VK_SUCCESS)
                return retry(res, "getting a present fence");
        }

        LatencyTrace::Mark("vk_acquire_begin", traceWindow);
        res = d.vkAcquireNextImageKHR(d.device, swapchain.handle, 0, slot.acquired, VK_NULL_HANDLE, &imageIndex);
        LatencyTrace::Mark("vk_acquire_end", traceWindow);

        if (res != VK_ERROR_OUT_OF_DATE_KHR)
            break;

        swapchainInvalid = true;
        if (hurry)
            return Status::Deferred;
        if (attempt > 0)
            return Status::Retry;

        // The window was resized. Try to still show this frame.
        status = prepareSwapchain();
        if (status != Status::Ok)
            return status;
    }

    // All images are still in use by the display.
    if (res == VK_NOT_READY || res == VK_TIMEOUT)
        return Status::Retry;
    if (res == VK_SUBOPTIMAL_KHR)
        checkExtent = swapchainSuboptimal = true;
    else if (res != VK_SUCCESS)
        return retry(res, "vkAcquireNextImageKHR");

    const SwapchainImage& target = swapchain.images[imageIndex];
    res = record(target);
    if (res != VK_SUCCESS)
        return retryAcquired(res, "recording the command buffer");

    VkSemaphoreSubmitInfo waitInfo {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    waitInfo.semaphore = slot.acquired;
    waitInfo.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

    VkSemaphoreSubmitInfo signalInfos[2] {};
    signalInfos[0].sType = signalInfos[1].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    signalInfos[0].semaphore = target.rendered;
    signalInfos[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    signalInfos[1].semaphore = timeline;
    signalInfos[1].value = lastValue + 1;
    signalInfos[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

    VkCommandBufferSubmitInfo commandInfo {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    commandInfo.commandBuffer = slot.commandBuffer;

    VkSubmitInfo2 submitInfo {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submitInfo.waitSemaphoreInfoCount = 1;
    submitInfo.pWaitSemaphoreInfos = &waitInfo;
    submitInfo.commandBufferInfoCount = 1;
    submitInfo.pCommandBufferInfos = &commandInfo;
    submitInfo.signalSemaphoreInfoCount = 2;
    submitInfo.pSignalSemaphoreInfos = signalInfos;

    LatencyTrace::Mark("vk_submit_begin", traceWindow);
    res = d.vkQueueSubmit2(d.queue, 1, &submitInfo, VK_NULL_HANDLE);
    LatencyTrace::Mark("vk_submit_end", traceWindow);
    if (res != VK_SUCCESS)
        return retryAcquired(res, "vkQueueSubmit2");

    slot.inFlight = true;
    slot.value = ++lastValue;
    uint32_t scale = 0;
    bool pixels = false;
    for (const Upload& upload : uploads)
    {
        if (!upload.source)
        {
            pixels |= upload.opaque;
            continue;
        }
        slot.sources.push_back(upload.source->owner);
        scale = upload.width / VulkanFrameSource::Width;
    }

    if (scale && scale != loggedScale)
    {
        loggedScale = scale;
        Log(LogLevel::Info, "Vulkan: window %d displays %ux%u images from the GPU\n", traceWindow,
            VulkanFrameSource::Width * scale, VulkanFrameSource::Height * scale);
    }
    if (LatencyTrace::Enabled())
        traceUploads(scale, pixels);
    return Status::Ok;
}

void VulkanPresenter::Impl::traceUploads(uint32_t scale, bool pixels)
{
    if (pixels)
        LatencyTrace::Mark("vk_cpu_screen", traceWindow);
    if (!scale)
        return;

    LatencyTrace::Mark("vk_gpu_source", traceWindow);
    LatencyTrace::Mark("vk_gpu_source_scale", scale);
    if (size_t(traceWindow) >= std::size(kGpuCopyLabels))
        return;
    for (const Upload& upload : uploads)
    {
        // This is what the texture was created with, and not what was asked for.
        const Texture& texture = slot.textures[upload.texture];
        if (upload.source)
            LatencyTrace::Mark(kGpuCopyLabels[traceWindow][upload.sourceLayer ? 1 : 0],
                int64_t(texture.width) * 1'000'000 + texture.height);
    }
}

// Displays the submitted frames of all these windows with a single operation.
void VulkanPresenter::Impl::queuePresents(Device& d, BatchItem* const* items, size_t count)
{
    if (!count)
        return;

    d.presentSemaphores.clear();
    d.presentSwapchains.clear();
    d.presentImages.clear();
    d.presentFences.clear();
    for (size_t i = 0; i < count; i++)
    {
        const Impl& impl = *items[i]->presenter->impl;
        d.presentSemaphores.push_back(impl.swapchain.images[impl.imageIndex].rendered);
        d.presentSwapchains.push_back(impl.swapchain.handle);
        d.presentImages.push_back(impl.imageIndex);
        if (d.hasPresentFences)
            d.presentFences.push_back(impl.swapchain.fences[impl.fenceIndex].fence);
    }
    d.presentResults.assign(count, VK_RESULT_MAX_ENUM);

    VkPresentInfoKHR info {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    info.waitSemaphoreCount = uint32_t(count);
    info.pWaitSemaphores = d.presentSemaphores.data();
    info.swapchainCount = uint32_t(count);
    info.pSwapchains = d.presentSwapchains.data();
    info.pImageIndices = d.presentImages.data();
    info.pResults = d.presentResults.data();

    VkSwapchainPresentFenceInfoEXT fenceInfo {VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT};
    if (d.hasPresentFences)
    {
        fenceInfo.swapchainCount = uint32_t(count);
        fenceInfo.pFences = d.presentFences.data();
        info.pNext = &fenceInfo;
    }

    // The time of a combined present belongs to all of its windows, so it's only recorded once.
    const bool combined = count > 1;
    const int64_t traceValue = combined ? int64_t(count) : items[0]->presenter->impl->traceWindow;
    LatencyTrace::Mark(combined ? "vk_present_batch_begin" : "vk_present_begin", traceValue);
    VkResult res = d.vkQueuePresentKHR(d.queue, &info);
    LatencyTrace::Mark(combined ? "vk_present_batch_end" : "vk_present_end", traceValue);

    // In this case nothing was queued for any of the windows. There might be enough memory
    // to display some of them.
    if (combined && IsOutOfMemory(res))
    {
        for (size_t i = 0; i < count; i++)
            queuePresents(d, &items[i], 1);
        return;
    }

    // Each window has its own result, unless the whole operation has failed.
    bool separate;
    switch (res)
    {
        case VK_SUCCESS:
        case VK_SUBOPTIMAL_KHR:
        case VK_ERROR_OUT_OF_DATE_KHR:
        case VK_ERROR_SURFACE_LOST_KHR:
        case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:
            separate = combined;
            break;
        default:
            separate = false;
            break;
    }
    for (size_t i = 0; i < count; i++)
    {
        VkResult own = separate && d.presentResults[i] != VK_RESULT_MAX_ENUM ? d.presentResults[i] : res;
        items[i]->result = toResult(items[i]->presenter->impl->finishPresent(own));
    }
}

VulkanPresenter::Impl::Status VulkanPresenter::Impl::finishPresent(VkResult res)
{
    // Running out of memory is the only error which means that nothing was queued. After
    // any other one, the semaphore and the fence are in use just like after a success.
    if (device->hasPresentFences)
        swapchain.fences[fenceIndex].pending = !IsOutOfMemory(res);

    switch (res)
    {
        case VK_SUBOPTIMAL_KHR:
            checkExtent = swapchainSuboptimal = true;
            [[fallthrough]];
        case VK_SUCCESS:
            failures = 0;
            swapchainShown = true;
            return Status::Ok;

        case VK_ERROR_OUT_OF_DATE_KHR:
            swapchainInvalid = true;
            return Status::Retry;
        case VK_ERROR_SURFACE_LOST_KHR:
        case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:
            return retry(res, "vkQueuePresentKHR");
        case VK_ERROR_OUT_OF_HOST_MEMORY:
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
            return retryAcquired(res, "vkQueuePresentKHR");

        default:
            return fail(res, "vkQueuePresentKHR");
    }
}

VulkanPresenter::Device::Device() = default;

VulkanPresenter::Device::~Device()
{
    savePipelineCache();

    // Nothing else is going to check on these after this.
    releaseOrphans(kTeardownTimeout);
    if (!orphans.empty())
    {
        // Destroying what is still in use isn't allowed, and waiting for longer might hang.
        // This should never happen with a working driver.
        Log(LogLevel::Error, "Vulkan: some resources are still in use, giving up on destroying the device\n");
        for (std::unique_ptr<Impl>& orphan : orphans)
            (void)orphan.release(); // it might hold references to images which are in use as well
        return;
    }

    if (device)
    {
        for (const Pipelines& entry : pipelines)
        {
            vkDestroyPipeline(device, entry.opaque, nullptr);
            vkDestroyPipeline(device, entry.blended, nullptr);
        }
        vkDestroyShaderModule(device, vertexShader, nullptr);
        vkDestroyShaderModule(device, fragmentShader, nullptr);
        vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
        vkDestroySampler(device, nearestSampler, nullptr);
        vkDestroySampler(device, linearSampler, nullptr);
        vkDestroyPipelineCache(device, pipelineCache, nullptr);

        vkDestroyDevice(device, nullptr);
    }

    if (messenger)
        vkDestroyDebugUtilsMessengerEXT(instance, messenger, nullptr);
    if (instance && vkDestroyInstance)
        vkDestroyInstance(instance, nullptr);
}

void VulkanPresenter::Device::releaseOrphans(uint64_t timeout)
{
    for (size_t i = orphans.size(); i-- > 0;)
    {
        if (orphans[i]->release(timeout))
            orphans.erase(orphans.begin() + i);
    }
}

VulkanPresenter::VulkanPresenter(std::shared_ptr<Device>& device, const WindowInfo& window) : impl(std::make_unique<Impl>())
{
    std::shared_ptr<Device> newDevice = device;
    if (!newDevice || newDevice->lost)
    {
        newDevice = std::make_shared<Device>();
        if (!newDevice->createInstance(window.type))
            return;
    }

    newDevice->releaseOrphans(0);

    impl->owner = newDevice;
    impl->device = newDevice.get();
    impl->window = window;
    impl->ok = impl->init();

    if (impl->ok)
        device = std::move(newDevice);
    else
        Impl::close(impl); // don't keep the window occupied, something else might want to use it
}

VulkanPresenter::~VulkanPresenter()
{
    Impl::close(impl);
}

bool VulkanPresenter::valid() const
{
    // The device could have been lost while presenting to another window.
    return impl && impl->ok && !impl->device->lost;
}

bool VulkanPresenter::accepts(const VulkanFrameSource& source) const
{
    return impl && impl->device && impl->accepts(source);
}

bool VulkanPresenter::needsPresent() const
{
    return !valid() || !impl->swapchainShown || impl->surfaceLost || impl->swapchainInvalid || impl->checkExtent;
}

VulkanPresenter::Result VulkanPresenter::prepareFrame()
{
    return valid() ? Impl::toResult(impl->prepareFrame()) : Result::Failed;
}

VulkanPresenter::Result VulkanPresenter::present(uint32_t width, uint32_t height, const Layer* layers, size_t count)
{
    BatchItem item {this, width, height, layers, count, Result::Failed};
    presentBatch(&item, 1);
    return item.result;
}

void VulkanPresenter::presentBatch(BatchItem* items, size_t count)
{
    Device* device = nullptr;

    for (size_t i = 0; i < count; i++)
    {
        BatchItem& item = items[i];
        item.result = Result::Failed;
        if (!item.presenter || !item.presenter->valid())
            continue;

        Impl& impl = *item.presenter->impl;
        if (!device)
        {
            device = impl.device;
            device->submitted.clear();
            device->deferred.clear();
        }

        // When combining presents, nothing may delay displaying a frame once it's submitted.
        // Windows of another device can't be combined at all, so they always come last.
        Impl::Status status = Impl::Status::Deferred;
        if (impl.device == device)
            status = impl.submitFrame(item, !device->submitted.empty());
        if (status == Impl::Status::Deferred)
            device->deferred.push_back(&item);
        else if (status != Impl::Status::Ok)
            item.result = Impl::toResult(status);
        else if (device->serialPresents)
        {
            BatchItem* single = &item;
            Impl::queuePresents(*device, &single, 1);
        }
        else
            device->submitted.push_back(&item);
    }
    if (!device)
        return;

    Impl::queuePresents(*device, device->submitted.data(), device->submitted.size());

    for (BatchItem* item : device->deferred)
    {
        // The device might have been lost in the meantime.
        if (!item->presenter->valid())
            continue;

        Impl& impl = *item->presenter->impl;
        Impl::Status status = impl.submitFrame(*item, false);
        if (status == Impl::Status::Ok)
            Impl::queuePresents(*impl.device, &item, 1);
        else
            item->result = Impl::toResult(status);
    }

    for (size_t i = 0; i < count; i++)
    {
        if (items[i].presenter && items[i].presenter->valid())
            items[i].presenter->impl->collectGarbage();
    }
}

void VulkanPresenter::setTraceWindow(int window)
{
    if (impl)
        impl->traceWindow = window;
}

#ifdef MELONDS_VULKAN_PROBE
namespace
{

struct ProbeSettings
{
    std::filesystem::path prefix;
    std::vector<uint64_t> frames;

    ProbeSettings()
    {
#ifdef _WIN32
        const wchar_t* path = _wgetenv(L"MELONDS_VULKAN_PROBE");
#else
        const char* path = getenv("MELONDS_VULKAN_PROBE");
#endif
        const char* list = getenv("MELONDS_VULKAN_PROBE_FRAMES");
        if (!path || !*path || !list)
            return;

        prefix = path;
        while (*list)
        {
            char* end;
            uint64_t frame = strtoull(list, &end, 10);
            if (end != list)
                frames.push_back(frame);
            list = *end ? end + 1 : end;
        }
        Log(LogLevel::Warn, "Vulkan: test build, saving the screen textures of %d guest frames\n", int(frames.size()));
    }
};

const ProbeSettings& GetProbeSettings()
{
    static const ProbeSettings settings;
    return settings;
}

// Presents of an instance are always made by the thread which has set this.
thread_local uint64_t currentProbeFrame = 0;

}

void SetVulkanProbeFrame(uint64_t guestFrame)
{
    currentProbeFrame = guestFrame;
}

// Called at the end of the command buffer. If this fails, the frame isn't saved.
void VulkanPresenter::Impl::recordProbes()
{
    Device& d = *device;
    probes.clear();
    probeFrame = currentProbeFrame;

    const std::vector<uint64_t>& wanted = GetProbeSettings().frames;
    if (std::find(wanted.begin(), wanted.end(), probeFrame) == wanted.end()
        || std::find(probedFrames.begin(), probedFrames.end(), probeFrame) != probedFrames.end())
        return;

    VkDeviceSize size = 0;
    for (const Upload& upload : uploads)
    {
        if (upload.source)
            size += VkDeviceSize(upload.width) * upload.height * 4;
    }
    if (!size)
        return;

    auto vkCmdCopyImageToBuffer = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(
        d.vkGetDeviceProcAddr(d.device, "vkCmdCopyImageToBuffer"));
    if (!vkCmdCopyImageToBuffer || reserveBuffer(probeBuffer, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT) != VK_SUCCESS)
    {
        Log(LogLevel::Error, "Vulkan: guest frame %llu can't be read back\n", static_cast<unsigned long long>(probeFrame));
        return;
    }

    size = 0;
    for (const Upload& upload : uploads)
    {
        if (!upload.source)
            continue;
        const Texture& texture = slot.textures[upload.texture];

        // The next use of the texture discards its contents, so it can stay in this layout.
        VkImageMemoryBarrier2 barrier {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = texture.image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo dependency {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        d.vkCmdPipelineBarrier2(slot.commandBuffer, &dependency);

        VkBufferImageCopy region {};
        region.bufferOffset = size;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {texture.width, texture.height, 1};
        vkCmdCopyImageToBuffer(slot.commandBuffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            probeBuffer.buffer, 1, &region);

        probes.push_back({texture.width, texture.height, upload.sourceLayer, size});
        size += VkDeviceSize(texture.width) * texture.height * 4;
    }

    VkMemoryBarrier2 barrier {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo dependency {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    d.vkCmdPipelineBarrier2(slot.commandBuffer, &dependency);
}

// Called once the GPU is done with the frame slot.
void VulkanPresenter::Impl::saveProbes()
{
    if (probes.empty() || device->lost)
        return;
    probedFrames.push_back(probeFrame);

    // BITMAPFILEHEADER and BITMAPINFOHEADER
#pragma pack(push, 1)
    struct Header
    {
        char type[2] = {'B', 'M'};
        uint32_t fileSize = 0;
        uint32_t reserved = 0;
        uint32_t dataOffset = sizeof(Header);

        uint32_t infoSize = 40;
        int32_t width = 0, height = 0;
        uint16_t planes = 1, bitCount = 32;
        uint32_t compression = 0; // BI_RGB
        uint32_t imageSize = 0;
        int32_t horizontalResolution = 0, verticalResolution = 0;
        uint32_t colorsUsed = 0, colorsImportant = 0;
    };
#pragma pack(pop)
    static_assert(sizeof(Header) == 54);

    std::vector<uint32_t> pixels;
    for (const Probe& probe : probes)
    {
        // The memory might not be cached, so only read it once.
        pixels.resize(size_t(probe.width) * probe.height);
        memcpy(pixels.data(), probeBuffer.data + probe.offset, pixels.size() * 4);

        const uint32_t scale = probe.width / VulkanFrameSource::Width;
        int detail = 0;
        for (uint32_t y = 0; y < probe.height; y += scale)
        {
            for (uint32_t x = 0; x < probe.width; x += scale)
            {
                const uint32_t* cell = &pixels[size_t(y) * probe.width + x];
                bool same = true;
                for (uint32_t i = 0; i < scale * scale && same; i++)
                    same = !((cell[size_t(i / scale) * probe.width + i % scale] ^ cell[0]) & 0xFFFFFF);
                detail += !same;
            }
        }
        LatencyTrace::Mark("vk_probe_detail", LatencyTrace::Detail::Context.Instance, slot.traceFrame, detail);

        const char* screen = probe.sourceLayer ? "bottom" : "top";
        std::filesystem::path path = GetProbeSettings().prefix;
        path += "-w" + std::to_string(traceWindow) + "-f" + std::to_string(probeFrame) + "-" + screen + "-"
            + std::to_string(probe.width) + "x" + std::to_string(probe.height) + ".bmp";

        Header header;
        header.fileSize = uint32_t(sizeof(header) + pixels.size() * 4);
        header.width = int32_t(probe.width);
        header.height = -int32_t(probe.height); // from top to bottom
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(&header), sizeof(header));
        file.write(reinterpret_cast<const char*>(pixels.data()), std::streamsize(pixels.size() * 4));
        file.close();

        Log(file ? LogLevel::Info : LogLevel::Error,
            "Vulkan: probe of window %d, guest frame %llu, %s screen, %ux%u: %d of %u native pixels have more detail, hash %016llx%s\n",
            traceWindow, static_cast<unsigned long long>(probeFrame), screen, probe.width, probe.height, detail,
            VulkanFrameSource::Width * VulkanFrameSource::Height,
            static_cast<unsigned long long>(XXH3_64bits(pixels.data(), pixels.size() * 4)),
            file ? "" : ", but it couldn't be saved");
    }
    probes.clear();
}
#endif

bool GetVulkanDeviceView(const std::shared_ptr<VulkanPresenter::Device>& device, VulkanDeviceView& view)
{
    if (!device || !device->device || device->lost || !device->hasMaintenance4
        || !(device->queueProperties.queueFlags & VK_QUEUE_COMPUTE_BIT))
        return false;

    view.owner = device;
    view.instance = device->instance;
    view.physicalDevice = device->physicalDevice;
    view.device = device->device;
    view.queue = device->queue;
    view.queueFamily = device->queueFamily;
    view.getInstanceProcAddr = GetLoader().vkGetInstanceProcAddr;
    view.getDeviceProcAddr = device->vkGetDeviceProcAddr;
    view.pipelineCache = device->pipelineCache;
    return true;
}
