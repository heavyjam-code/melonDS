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

#ifndef SOFTWAREFRAME_H
#define SOFTWAREFRAME_H

#include "types.h"

namespace melonDS
{

// A view of both screens after the software renderer's end-of-frame swap.
// A successful handoff makes both planes ready for CPU reads.
// Each plane is tightly packed, top-to-bottom BGRA8 (u32 0xAARRGGBB). Ignore alpha.
// The renderer owns the pixels. Consume or copy them on the emulation thread
// before advancing emulation, loading a savestate or altering the renderer.
struct SoftwareFrame
{
    static constexpr u32 Width = 256;
    static constexpr u32 Height = 192;
    static constexpr u32 StrideBytes = Width * sizeof(u32);

    const u32* planes[2] {}; // Physical top and bottom screens, respectively.
    u64 id = 0; // Each completed pair has a new ID within the GPU's lifetime.
};

}

#endif // SOFTWAREFRAME_H
