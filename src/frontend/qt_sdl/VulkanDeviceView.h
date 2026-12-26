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

// Returns false and leaves view as it is if there is no device, it was lost, or it doesn't
// support compute or maintenance4. Presenting still works without those two.
bool GetVulkanDeviceView(const std::shared_ptr<VulkanPresenter::Device>& device, VulkanDeviceView& view);

#endif // VULKANDEVICEVIEW_H
