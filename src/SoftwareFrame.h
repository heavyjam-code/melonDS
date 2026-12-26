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

// A view of both screens, ready for CPU reads. The same ID identifies the
// pair at the optional VBlank callback and after its end-of-frame swap.
// Each plane is tightly packed, top-to-bottom BGRA8 (u32 0xAARRGGBB). Ignore alpha.
// The renderer owns the pixels. Consume or copy them on the emulation thread,
// during the callback for an early view or before emulation advances for a
// completed view. Reset, stop, savestate load and renderer changes invalidate views.
struct SoftwareFrame
{
    static constexpr u32 Width = 256;
    static constexpr u32 Height = 192;
    static constexpr u32 StrideBytes = Width * sizeof(u32);

    const u32* planes[2] {}; // Physical top and bottom screens, respectively.
    u64 id = 0; // Each completed pair has a new ID within the GPU's lifetime.
};

namespace detail
{

// A publication needs every physical row of the current frame in order, with
// the corresponding guest VCOUNT, followed by the normal VBlank boundary.
class SoftwareFrameProgress
{
public:
    void Begin(bool eligible) noexcept
    {
        Publishing = false;
        DrawingId = 0;
        NextLine = eligible ? 0 : Inactive;
    }

    void Cancel() noexcept { NextLine = Inactive; }

    void DrawnScanline(u32 line, u32 vcount) noexcept
    {
        if (line == NextLine && line == vcount && line < SoftwareFrame::Height)
            ++NextLine;
        else
            Cancel();
    }

    bool Seal(u32 line, bool eligible) noexcept
    {
        bool ready = eligible && line == SoftwareFrame::Height && NextLine == line;
        Cancel();
        return ready;
    }

    u64 BeginPublication() noexcept
    {
        DrawingId = ++LastId;
        Publishing = true;
        return DrawingId;
    }

    void EndPublication() noexcept { Publishing = false; }
    bool IsPublishing() const noexcept { return Publishing; }
    u64 PresentationId() const noexcept { return Publishing ? DrawingId : CompletedId; }
    u64 GetCompletedId() const noexcept { return CompletedId; }

    void Finish() noexcept
    {
        CompletedId = DrawingId ? DrawingId : ++LastId;
        Publishing = false;
        DrawingId = 0;
        Cancel();
    }

    void Invalidate() noexcept
    {
        Publishing = false;
        DrawingId = 0;
        CompletedId = 0;
        Cancel();
    }

private:
    static constexpr u32 Inactive = SoftwareFrame::Height + 1;
    u64 LastId = 0;
    u64 DrawingId = 0;
    u64 CompletedId = 0;
    u32 NextLine = Inactive;
    bool Publishing = false;
};

}

}

#endif // SOFTWAREFRAME_H
