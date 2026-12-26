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

#ifndef SCREENDISPLAYBACKEND_H
#define SCREENDISPLAYBACKEND_H

#include "Config.h"
#include "EmuInstance.h"

enum class ScreenDisplayBackend
{
    Native,
    OpenGL,
    Vulkan,
};

inline ScreenDisplayBackend GetScreenDisplayBackend(Config::Table& config)
{
    if (config.GetInt("3D.Renderer") != renderer3D_Software)
        return ScreenDisplayBackend::OpenGL;

#ifdef VULKAN_ENABLED
    if (config.GetBool("Screen.UseVulkan"))
        return ScreenDisplayBackend::Vulkan;
#endif

    return config.GetBool("Screen.UseGL") ? ScreenDisplayBackend::OpenGL : ScreenDisplayBackend::Native;
}

#endif // SCREENDISPLAYBACKEND_H
