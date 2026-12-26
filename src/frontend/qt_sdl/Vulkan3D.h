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

struct VulkanDeviceView;

namespace melonDS
{
class GPU3D;
class Renderer3D;

// Returns a fully initialized native-resolution compute renderer, or nullptr.
// The caller serializes submissions with all other users of the presenter's queue.
std::unique_ptr<Renderer3D> CreateVulkan3D(GPU3D& gpu, const VulkanDeviceView& view);

// Check after RenderFrame, FinishRendering and GetLine. A failed renderer must
// be replaced before its output is used, even if the next scene is identical.
bool Vulkan3DHasFailed(const Renderer3D& renderer) noexcept;

// Lifetime counters for checking dispatch and cache behavior on the emulation thread.
struct Vulkan3DStats
{
    std::uint64_t submitted {}, reused {}, textureHits {}, textureUploads {};
};
bool GetVulkan3DStats(const Renderer3D& renderer, Vulkan3DStats& stats) noexcept;


}
