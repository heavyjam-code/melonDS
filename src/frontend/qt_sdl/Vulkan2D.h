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

#include <memory>
#include "VulkanPresenter.h"

namespace melonDS
{
class Renderer;
class NDS;

// Submission, presentation and destruction on this device must be serialized.
// This implementation always uses the native software 3D reference.
std::unique_ptr<Renderer> CreateVulkanRenderer(
    NDS& nds, const std::shared_ptr<VulkanPresenter::Device>& device, bool compute3D);

/// 0 for software, 1 for Vulkan 2D.
int VulkanRendererLevel(const Renderer& renderer) noexcept;
}
