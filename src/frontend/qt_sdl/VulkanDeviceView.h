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

#ifndef VULKANDEVICEVIEW_H
#define VULKANDEVICEVIEW_H

#include <cstdint>
#include <memory>

// There is no import library of the Vulkan loader, functions have to be looked up with the
// getters below. This header doesn't include any platform headers.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include "VulkanPresenter.h"

// Access to the presenter's device, for renderers which share it.
//
// The device is Vulkan 1.3 or newer. The only enabled features are timelineSemaphore,
// synchronization2, dynamicRendering and maintenance4. Limits, formats and memory types have to
// be queried from the physical device, using getInstanceProcAddr with the instance.
//
// Threading: the queue is the one used by all presenters of this device. Submitting to it has
// to be serialized with them, and with closing them, by the caller. The pipeline cache is
// internally synchronized, so pipelines can be created on any thread.
//
// Lifetime: everything here is valid for as long as owner is held. Whoever creates objects with
// the device has to destroy them before releasing it. None of these handles may be destroyed.
struct VulkanDeviceView
{
    std::shared_ptr<VulkanPresenter::Device> owner;

    VkInstance instance;
    VkPhysicalDevice physicalDevice;
    VkDevice device;

    // Supports graphics, compute and transfers.
    VkQueue queue;
    uint32_t queueFamily;

    PFN_vkGetInstanceProcAddr getInstanceProcAddr;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr;

    // Saved to disk when the device is destroyed. Can be VK_NULL_HANDLE, which is valid to pass
    // when creating pipelines.
    VkPipelineCache pipelineCache;
};

// Both DS screens as an image on the presenter's device, which VulkanPresenter::Layer can use
// instead of CPU-side pixels. The presenter copies from it on the queue and never writes to it.
//
// Format: VK_FORMAT_R32_UINT with one packed 0xAARRGGBB value per pixel, using mip level 0. The
// size is exactly Width * scale by Height * scale, with the top screen in array layer 0 and the
// bottom one in layer 1. It needs VK_IMAGE_USAGE_TRANSFER_SRC_BIT and VK_SHARING_MODE_EXCLUSIVE.
//
// Synchronization: whatever writes the image has to be submitted to the queue before the frame
// is presented, but doesn't have to be finished. It has to end with a barrier which makes the
// contents available to VK_ACCESS_TRANSFER_READ_BIT in VK_PIPELINE_STAGE_TRANSFER_BIT, and
// leaves the image in VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL. The presenter doesn't change the
// layout. Before writing to the image again, a barrier with VK_PIPELINE_STAGE_TRANSFER_BIT in
// its source stages is needed, so that this happens after all copies which are still queued.
//
// Lifetime: this struct only has to exist until presenting returns. For each window where the
// frame was submitted, the presenter keeps a reference to owner until the GPU is done with it.
// The last reference can go away on any thread which is allowed to call the presenter, but
// always before the device is destroyed. Owner itself must not hold a reference to the device
// (neither VulkanPresenter::Device nor VulkanDeviceView), or it might never be destroyed.
// Changing the scale takes a new image with its own owner, since the old one can still be in use.
// Presenters also rely on that to notice when an image which they ran out of memory for is gone.
struct VulkanFrameSource
{
    // The size at a scale of 1
    static constexpr uint32_t Width = 256;
    static constexpr uint32_t Height = 192;
    static constexpr uint32_t Layers = 2;

    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;

    // Destroys the image and its memory along with the last reference.
    std::shared_ptr<const void> owner;

    // The resolution which the image was created with, as a multiple of the native one: 1, 2, 4
    // or 8. This has to be the actual one, even if a higher one was asked for. It doesn't
    // affect where anything is drawn. See VulkanPresenter::accepts() for what can be displayed.
    uint32_t scale = 1;
};

// Returns false and leaves view as it is if there is no device, it was lost, or it doesn't
// support compute or maintenance4. Presenting still works without those two.
bool GetVulkanDeviceView(const std::shared_ptr<VulkanPresenter::Device>& device, VulkanDeviceView& view);

#endif // VULKANDEVICEVIEW_H
