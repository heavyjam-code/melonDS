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
struct VkDescriptorBufferInfo;

namespace melonDS
{
class GPU3D;
class Renderer;
class Renderer3D;

// A valid MELONDS_VULKAN_3D_SCALE overrides the configured scale.
std::uint32_t Vulkan3DRequestedScale(std::uint32_t configured) noexcept;

// Returns a fully initialized compute renderer with native output, or nullptr.
// The caller serializes submissions with all other users of the presenter's queue.
std::unique_ptr<Renderer3D> CreateVulkan3D(GPU3D& gpu, const VulkanDeviceView& view);
// Explicit 1x, 2x, 4x or 8x scale, bypassing the environment. Initialization
// retries at successively lower scales before falling back to software.
std::unique_ptr<Renderer3D> CreateVulkan3D(GPU3D& gpu, const VulkanDeviceView& view, std::uint32_t scale);

// Check after RenderFrame, FinishRendering and GetLine. A failed renderer must
// be replaced before its output is used, even if the next scene is identical.
bool Vulkan3DHasFailed(const Renderer3D& renderer) noexcept;

// Read-only native output, stable until the renderer is destroyed. The
// consumer must finish the scene, synchronize compute writes before reads
// and retire all reads before destroying or resetting the renderer.
bool Vulkan3DOutput(const Renderer3D& renderer, VkDescriptorBufferInfo& output) noexcept;

// Stable descriptor for packed R6 G6 B6 A5 pixels, 256*scale by 192*scale,
// aliasing the native output at 1x. Available for binding before the first
// scene. Check Vulkan3DOutput for readiness before reading either buffer.
bool Vulkan3DScaledOutput(const Renderer3D& renderer, VkDescriptorBufferInfo& output,
                          std::uint32_t& scale) noexcept;

// Lifetime counters for checking dispatch and cache behavior on the emulation thread.
struct Vulkan3DStats
{
    std::uint64_t submitted {}, reused {}, textureHits {}, textureUploads {};
    std::uint64_t captureCopies {}, captureMisses {};
    std::uint32_t scale = 1;
    std::uint32_t requestedScale = 1;
    std::uint32_t spanCapacity {}, workTileCapacity {}, peakSpans {}, peakWorkTiles {};
    // VkDeviceMemory for buffers (including staging), excluding texture images.
    std::uint64_t bufferBytes {}, peakBufferBytes {};
};
bool GetVulkan3DStats(const Renderer3D& renderer, Vulkan3DStats& stats) noexcept;

// Optional source for direct-colour cache misses. The provider guarantees
// that the entire requested texture matches the coherent VRAM snapshot and
// remains valid through the next 3D fence, in packed R6 G6 B6 A5 bytes.
using VulkanCaptureSource = bool (*)(const Renderer&, std::uint32_t, VkDescriptorBufferInfo&) noexcept;
void Vulkan3DSetCaptureSource(Renderer3D& renderer, const Renderer& source, VulkanCaptureSource lookup) noexcept;
}
