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


#pragma once

#include <cstdint>
#include <memory>
#include "VulkanPresenter.h"

struct VulkanFrameSource;

namespace melonDS
{
class Renderer;
class NDS;
struct Vulkan3DStats;

// Submission, presentation and destruction on this device must be serialized.
// A missing compute-3D pipeline can fall back independently of the 2D pipeline.
// The core's SetRenderer calls Init after retiring the previous renderer.
// Query the effective level and scale after installation. The software frame
// and guest capture still use the native 256x192 resolve.
std::unique_ptr<Renderer> CreateVulkanRenderer(
    NDS& nds, const std::shared_ptr<VulkanPresenter::Device>& device, bool compute3D,
    std::uint32_t scale = 1);

/// 0 for software, 1 for Vulkan 2D, 2 for Vulkan 2D and 3D.
int VulkanRendererLevel(const Renderer& renderer) noexcept;
bool GetVulkan3DStats(const Renderer& renderer, Vulkan3DStats& stats) noexcept;

// A sealed pair on the presenter's queue. Fall back to the CPU view if the
// current frame is incomplete, belongs to another backend or cannot be shared.
bool GetVulkanFrameSource(const Renderer& renderer, VulkanFrameSource& frame) noexcept;

// Compare the inputs of each frame with the previous one, for GetVulkanContentVersions.
// Off by default. Takes effect with the next frame, and does nothing for other renderers.
void SetVulkanChangeTracking(Renderer& renderer, bool enabled) noexcept;

// What the top and bottom layers of GetVulkanFrameSource show, see ContentVersion. This is
// known as soon as the pair is sealed, before the GPU has drawn it. Returns false if it
// isn't known for this frame, which could then show anything.
bool GetVulkanContentVersions(const Renderer& renderer, std::uint64_t (&versions)[2]) noexcept;
}
