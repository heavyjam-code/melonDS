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


// Shared std430 layout. All fields are 32-bit scalars, including array elements.
// Each page table entry is a word offset into a batch's immutable VRAM data.
#ifdef __cplusplus
#pragma once
#include <cstdint>
namespace melonDS::Vulkan2D
{
using uint = std::uint32_t;
#endif

#define VK2D_BG_PALETTE_PAGE 1024
#define VK2D_OBJ_PALETTE_PAGE 1088
#define VK2D_PAGE_COUNT 1104
#define VK2D_PAGE_BYTES 512
#define VK2D_LINES 384
#define VK2D_BANK_WORDS 32768
#define VK2D_SCENE_DIRECT 512
#define VK2D_SCENE_ABORT 1024

struct Scanline2D
{
    uint row;
    uint vcount;
    uint screen;
    uint display;
    uint enabled;
    uint forcedBlank;
    uint layers;
    uint brightness;
    uint scene;   // X scroll and direct/abort flags
    uint capture; // DISPCAPCNT for a GPU-mirrored line, otherwise zero
    uint blend;
    uint eva;
    uint evb;
    uint evy;
    uint bgMosaicX;
    uint bgMosaicLine;
    uint windows[2]; // x1, x2, initial latch state, in consecutive bytes
    uint winMasks;
    uint bgCnt[4];
    uint bgX[4];
    uint bgY[4];
    uint refX[2];
    uint refY[2];
    uint rotA[2];
    uint rotC[2];

    uint palette[256]; // 256 BG and 256 OBJ entries, packed RGB555
    uint obj[256];     // indexed/bitmap OBJ, bit 21 denotes an OBJ-window hit
    uint source[256];  // 3D RGBA6665, or 256 packed RGB555 VRAM/FIFO samples
    uint pages[VK2D_PAGE_COUNT];
};

#ifdef __cplusplus
static_assert(sizeof(Scanline2D) == (39 + 3 * 256 + VK2D_PAGE_COUNT) * sizeof(uint));
}
#endif
