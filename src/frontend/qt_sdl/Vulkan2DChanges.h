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

#include "DuplicateFramePolicy.h"
#include "NonStupidBitfield.h"
#include "SoftwareFrame.h"
#include "Vulkan2DState.h"

#include <array>
#include <cstring>
#include <vector>

namespace melonDS::Vulkan2D
{

// Determines from the compositor's inputs whether a screen could look different from the
// previous frame, without waiting for the GPU or reading anything back.
//
// Each recorded line is reduced to the values which Vulkan2D.comp uses for its pixels, and
// compared with the same line of the previous frame. This has to be kept in sync with the
// shader. An input which isn't used can be left out, but has no effect other than missing
// an identical frame if it stays. Leaving out one which is used would skip a new frame.
//
// VRAM and 3D scenes are represented by versions. VRAM is compared by contents, so writing
// the same data again isn't a change.
class ScreenChanges
{
public:
    enum Region { Background, BackgroundPalette, ObjectPalette, RegionCount };

    // Allocates everything, so that nothing can fail later on.
    ScreenChanges()
    {
        for (u32 engine = 0; engine < 2; ++engine)
        {
            Memory[engine][Background].seen.resize(engine ? 128 * 1024 : 512 * 1024);
            Memory[engine][BackgroundPalette].seen.resize(32 * 1024);
            Memory[engine][ObjectPalette].seen.resize(8 * 1024);
        }
    }

    // Call before recording a line which could depend on the changes. The dirty pages are
    // enough within a batch, but between them another renderer may have consumed some.
    template<u32 Size>
    void UpdateVRAM(u32 engine, Region region, const u8* flat, NonStupidBitField<Size>& dirty, bool all) noexcept
    {
        auto& memory = Memory[engine][region];
        constexpr u32 bytes = Size * VK2D_PAGE_BYTES;
        bool changed = !memory.version;
        if (all || changed)
        {
            changed = changed || std::memcmp(memory.seen.data(), flat, bytes) != 0;
            if (changed)
                std::memcpy(memory.seen.data(), flat, bytes);
        }
        else
        {
            for (auto it = dirty.Begin(); it != dirty.End(); ++it)
            {
                const u32 offset = *it * VK2D_PAGE_BYTES;
                if (std::memcmp(memory.seen.data() + offset, flat + offset, VK2D_PAGE_BYTES) == 0)
                    continue;
                std::memcpy(memory.seen.data() + offset, flat + offset, VK2D_PAGE_BYTES);
                changed = true;
            }
        }
        if (changed)
            memory.version = ++LastMemoryVersion;
    }

    // Identifies the scene which lines with VK2D_SCENE_DIRECT refer to.
    void SetScene(u64 id) noexcept { Scene = id; }

    // Both engines for each row, in order.
    void Record(u32 engine, const Scanline2D& line) noexcept
    {
        if (engine == 0 && line.row == 0)
            Rows = 0;
        if (engine == 1)
            Rows = line.row == Rows ? Rows + 1 : Incomplete;

        Length = 0;
        BuildKey(engine, line);
        auto& seen = Lines[line.screen][line.row];
        if (seen.length == Length && std::memcmp(seen.words.data(), Key.data(), Length * sizeof(u32)) == 0)
            return;
        std::memcpy(seen.words.data(), Key.data(), Length * sizeof(u32));
        seen.length = Length;
        Changed[line.screen] = true;
    }

    // At VBlank. The changes of an incomplete frame count for the next complete one.
    void Seal(bool complete) noexcept
    {
        Sealed = complete && Rows == SoftwareFrame::Height;
        if (!Sealed)
            return;
        for (u32 screen = 0; screen < 2; ++screen)
        {
            if (Changed[screen])
                Versions[screen] = NextContentVersion();
            Changed[screen] = false;
        }
    }

    bool GetVersions(ContentVersion (&versions)[2]) const noexcept
    {
        if (!Sealed)
            return false;
        versions[0] = Versions[0];
        versions[1] = Versions[1];
        return true;
    }

private:
    static constexpr u32 Incomplete = SoftwareFrame::Height + 1;
    static constexpr u32 MaxKey = 64 + 3 * 256;

    enum Kind { Black, White, Memory16, EngineOff, Blank, Layers };

    void Put(u32 value) noexcept { Key[Length++] = value; }

    void Put(const u32* values, u32 count) noexcept
    {
        std::memcpy(Key.data() + Length, values, count * sizeof(u32));
        Length += count;
    }

    void PutVersion(u64 version) noexcept
    {
        Put(static_cast<u32>(version));
        Put(static_cast<u32>(version >> 32));
    }

    void BuildKey(u32 engine, const Scanline2D& line) noexcept
    {
        const u32 mode = (line.display >> 16) & (engine ? 1u : 3u);
        if (!(line.enabled & 2u) || !mode)
        {
            Put(line.enabled & 2u ? White : Black);
            return;
        }

        const u32 direction = (line.brightness >> 14) & 3u;
        u32 factor = line.brightness & 31u;
        factor = direction == 1 || direction == 2 ? (factor > 16u ? 16u : factor) : 0u;
        const u32 output = factor ? (direction << 8) | (factor << 16) : 0u;
        if (mode != 1)
        {
            Put(Memory16 | output);
            Put(line.source, 128);
            return;
        }
        if (!(line.enabled & 1u))
        {
            Put(EngineOff | output | (engine << 4));
            return;
        }
        if (line.forcedBlank)
        {
            Put(Blank | output);
            return;
        }

        const u32 bgMode = line.display & 7u;
        const bool use3D = !engine && (line.display & 8u);
        u32 bgs = line.layers & 15u;
        if (bgMode == 6)
            bgs &= use3D ? 5u : 4u;
        if (bgMode == 7)
            bgs &= 3u;
        const bool scene = use3D && (bgs & 1u);
        const u32 textured = scene ? bgs & ~1u : bgs;
        const bool objects = line.layers & 16u;

        Put(Layers | output | (engine << 4));
        Put(line.display & 0x7f00e00fu);
        Put(bgs | (objects ? 16u : 0u));
        Put(line.blend);
        Put(line.eva);
        Put(line.evb);
        Put(line.evy);
        if (line.display & 0xe000u)
        {
            Put(line.winMasks);
            for (u32 i = 0; i < 2; ++i)
                Put((line.display & (0x2000u << i)) && (line.windows[i] & 0x10000u) ? line.windows[i] : 0u);
        }

        if (scene)
        {
            Put(line.bgCnt[0] & 3u);
            Put(line.scene);
            if (line.scene & VK2D_SCENE_DIRECT)
                PutVersion(Scene);
            else
                Put(line.source, 256);
        }
        for (u32 bg = 0; bg < 4; ++bg)
        {
            if (!(textured & (1u << bg)))
                continue;
            Put(line.bgCnt[bg]);
            Put(line.bgX[bg]);
            Put(line.bgY[bg]);
            if (line.bgCnt[bg] & 64u)
            {
                Put(line.bgMosaicX);
                Put(line.bgMosaicLine);
            }
            if (bg >= 2)
            {
                Put(line.refX[bg - 2]);
                Put(line.refY[bg - 2]);
                Put(line.rotA[bg - 2]);
                Put(line.rotC[bg - 2]);
            }
        }
        if (textured)
        {
            Put(line.palette, 128);
            PutVersion(Memory[engine][Background].version);
            if (line.display & 0x40000000u)
                PutVersion(Memory[engine][BackgroundPalette].version);
        }
        else
            Put(line.palette[0] & 0xffffu); // backdrop

        if (objects || (line.display & 0x8000u))
            Put(line.obj, 256);
        if (objects)
        {
            Put(line.palette + 128, 128);
            PutVersion(Memory[engine][ObjectPalette].version);
        }
    }

    struct Line
    {
        u32 length = 0;
        std::array<u32, MaxKey> words;
    };
    struct
    {
        std::vector<u8> seen;
        u64 version = 0; // Shared numbering, so that swapped engines never match
    } Memory[2][RegionCount];

    std::array<std::array<Line, SoftwareFrame::Height>, 2> Lines;
    std::array<u32, MaxKey> Key;
    u32 Length = 0;
    u32 Rows = Incomplete;
    u64 LastMemoryVersion = 0;
    u64 Scene = 0;
    ContentVersion Versions[2] {};
    bool Changed[2] {};
    bool Sealed = false;
};

}
