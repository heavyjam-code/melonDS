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

#include <algorithm>
#include <limits>

#include "GPU3D.h"

namespace melonDS::Vulkan3DSpan
{
// std430 layouts and slope arithmetic from GPU3D_Compute.
// Keep the DS reciprocal and coverage rounding, even on the CPU setup path.
constexpr u32 Width = 256, Height = 192;
constexpr u32 MaxPolygons = 2048;
constexpr u32 MaxIndices = MaxPolygons * Height;
// Two starting edges and at most one change per vertex on the two chains.
constexpr u32 MaxYSpans = MaxPolygons * 12;

constexpr bool IsValidScale(u32 scale)
{
    return scale == 1 || scale == 2 || scale == 4 || scale == 8;
}

inline u32 RGB6(u32 color)
{
    const u32 r = (color << 1) & 0x3E;
    const u32 g = (color >> 4) & 0x3E;
    const u32 b = (color >> 9) & 0x3E;
    return (r + (r != 0)) | ((g + (g != 0)) << 8) | ((b + (b != 0)) << 16);
}

inline u32 RGBA(u32 color)
{
    return RGB6(color) | ((color & 0x1F0000) << 8);
}

// The 9-bit BG0 offset selects a 256-pixel window on a 512-pixel
// line. The second half is transparent and scroll is latched per line.
inline u32* ScrollLine(u32* row, u32* scratch, u32 xpos)
{
    xpos &= 0x1FF;
    if (!xpos)
        return row;
    const u32 src = xpos < Width ? xpos : 0;
    const u32 dst = xpos < Width ? 0 : 512 - xpos;
    std::fill_n(scratch, Width, 0u);
    std::copy_n(row + src, Width - src - dst, scratch + dst);
    return scratch;
}

struct SpanSetupY
{
    // Attributes
    s32 Z0, Z1, W0, W1;
    s32 ColorR0, ColorG0, ColorB0;
    s32 ColorR1, ColorG1, ColorB1;
    s32 TexcoordU0, TexcoordV0;
    s32 TexcoordU1, TexcoordV1;

    // Interpolator
    s32 I0, I1;
    s32 Linear;
    s32 IRecip;
    s32 W0n, W0d, W1d;

    // Slope
    s32 Increment;

    s32 X0, X1, Y0, Y1;
    s32 XMin, XMax;
    s32 DxInitial;

    s32 XCovIncr;
    u32 IsDummy;
};
struct SpanSetupX
{
    s32 X0, X1;

    s32 EdgeLenL, EdgeLenR, EdgeCovL, EdgeCovR;

    s32 XRecip;

    u32 Flags;

    s32 Z0, Z1, W0, W1;
    s32 ColorR0, ColorG0, ColorB0;
    s32 ColorR1, ColorG1, ColorB1;
    s32 TexcoordU0, TexcoordV0;
    s32 TexcoordU1, TexcoordV1;

    s32 CovLInitial, CovRInitial;
};
struct SetupIndices
{
    u32 PolySpanL, SpanRY;
};
struct RenderPolygon
{
    u32 FirstXSpan;
    s32 YTop, YBot;

    s32 XMin, XMax;
    s32 XMinY, XMaxY;

    u32 Variant;
    u32 Attr;

    float TextureLayer;
};

static_assert(sizeof(RenderPolygon) == 40 && sizeof(SpanSetupY) == 124);
static_assert(sizeof(SpanSetupX) == 96 && sizeof(SetupIndices) == 8);
static_assert(MaxYSpans <= std::numeric_limits<u16>::max());

inline void SetupAttrs(SpanSetupY* span, const Polygon* poly, int from, int to)
{
    span->Z0 = poly->FinalZ[from];
    span->W0 = poly->FinalW[from];
    span->Z1 = poly->FinalZ[to];
    span->W1 = poly->FinalW[to];
    span->ColorR0 = poly->Vertices[from]->FinalColor[0];
    span->ColorG0 = poly->Vertices[from]->FinalColor[1];
    span->ColorB0 = poly->Vertices[from]->FinalColor[2];
    span->ColorR1 = poly->Vertices[to]->FinalColor[0];
    span->ColorG1 = poly->Vertices[to]->FinalColor[1];
    span->ColorB1 = poly->Vertices[to]->FinalColor[2];
    span->TexcoordU0 = poly->Vertices[from]->TexCoords[0];
    span->TexcoordV0 = poly->Vertices[from]->TexCoords[1];
    span->TexcoordU1 = poly->Vertices[to]->TexCoords[0];
    span->TexcoordV1 = poly->Vertices[to]->TexCoords[1];
}

using Positions = s32[10][2];

inline void SetupYSpanDummy(RenderPolygon* rp, SpanSetupY* span, const Polygon* poly, int vertex, int side,
                            const Positions& positions)
{
    s32 x0 = positions[vertex][0];
    if (side)
    {
        span->DxInitial = -0x40000;
        x0--;
    }
    else
    {
        span->DxInitial = 0;
    }

    span->X0 = span->X1 = x0;
    span->XMin = x0;
    span->XMax = x0;
    span->Y0 = span->Y1 = positions[vertex][1];

    if (span->XMin < rp->XMin)
    {
        rp->XMin = span->XMin;
        rp->XMinY = span->Y0;
    }
    if (span->XMax > rp->XMax)
    {
        rp->XMax = span->XMax;
        rp->XMaxY = span->Y0;
    }

    span->Increment = 0;

    span->I0 = span->I1 = span->IRecip = 0;
    span->Linear = true;
    span->W0n = span->W0d = span->W1d = 0;

    span->XCovIncr = 0;

    span->IsDummy = true;

    SetupAttrs(span, poly, vertex, vertex);
}

inline void SetupYSpan(RenderPolygon* rp, SpanSetupY* span, const Polygon* poly, int from, int to, int side,
                       const Positions& positions)
{
    span->X0 = positions[from][0];
    span->X1 = positions[to][0];
    span->Y0 = positions[from][1];
    span->Y1 = positions[to][1];

    SetupAttrs(span, poly, from, to);

    s32 minXY, maxXY;
    bool negative = false;
    if (span->X1 > span->X0)
    {
        span->XMin = span->X0;
        span->XMax = span->X1-1;

        minXY = span->Y0;
        maxXY = span->Y1;
    }
    else if (span->X1 < span->X0)
    {
        span->XMin = span->X1;
        span->XMax = span->X0-1;
        negative = true;

        minXY = span->Y1;
        maxXY = span->Y0;
    }
    else
    {
        span->XMin = span->X0;
        if (side) span->XMin--;
        span->XMax = span->XMin;

        // doesn't matter for completely vertical slope
        minXY = span->Y0;
        maxXY = span->Y0;
    }

    if (span->XMin < rp->XMin)
    {
        rp->XMin = span->XMin;
        rp->XMinY = minXY;
    }
    if (span->XMax > rp->XMax)
    {
        rp->XMax = span->XMax;
        rp->XMaxY = maxXY;
    }

    span->IsDummy = false;

    s32 xlen = span->XMax+1 - span->XMin;
    s32 ylen = span->Y1 - span->Y0;

    // slope increment has a 18-bit fractional part
    // note: for some reason, x/y isn't calculated directly,
    // instead, 1/y is calculated and then multiplied by x
    // TODO: this is still not perfect (see for example x=169 y=33)
    if (ylen == 0)
    {
        span->Increment = 0;
    }
    else if (ylen == xlen)
    {
        span->Increment = 0x40000;
    }
    else
    {
        s32 yrecip = (1<<18) / ylen;
        span->Increment = (span->X1-span->X0) * yrecip;
        if (span->Increment < 0) span->Increment = -span->Increment;
    }

    bool xMajor = (span->Increment > 0x40000);

    if (side)
    {
        // right

        if (xMajor)
            span->DxInitial = negative ? (0x20000 + 0x40000) : (span->Increment - 0x20000);
        else if (span->Increment != 0)
            span->DxInitial = negative ? 0x40000 : 0;
        else
            span->DxInitial = -0x40000;
    }
    else
    {
        // left

        if (xMajor)
            span->DxInitial = negative ? ((span->Increment - 0x20000) + 0x40000) : 0x20000;
        else if (span->Increment != 0)
            span->DxInitial = negative ? 0x40000 : 0;
        else
            span->DxInitial = 0;
    }

    if (xMajor)
    {
        if (side)
        {
            span->I0 = span->X0 - 1;
            span->I1 = span->X1 - 1;
        }
        else
        {
            span->I0 = span->X0;
            span->I1 = span->X1;
        }

        // used for calculating AA coverage
        span->XCovIncr = (ylen * 1024) / xlen;
    }
    else
    {
        span->I0 = span->Y0;
        span->I1 = span->Y1;
        span->XCovIncr = 0;
    }

    if (span->I0 != span->I1)
        span->IRecip = (1<<30) / (span->I1 - span->I0);
    else
        span->IRecip = 0;

    span->Linear = (span->W0 == span->W1) && !(span->W0 & 0x7E) && !(span->W1 & 0x7E);

    if ((span->W0 & 0x1) && !(span->W1 & 0x1))
    {
        span->W0n = (span->W0 - 1) >> 1;
        span->W0d = (span->W0 + 1) >> 1;
        span->W1d = span->W1 >> 1;
    }
    else
    {
        span->W0n = span->W0 >> 1;
        span->W0d = span->W0 >> 1;
        span->W1d = span->W1 >> 1;
    }
}

// One entry per polygon scanline. The shader decodes each uvec2 into
// four 16-bit indices, preserving the ordering of the GL texture buffer.
struct Builder
{
    SpanSetupY* Spans;
    SetupIndices* Indices;
    s32 Scale = 1;
    u32 NumSpans = 0;
    u32 NumIndices = 0;
    u32 IndexCapacity = MaxIndices * Scale;

    bool Add(const Polygon& poly, u32 index, RenderPolygon& rp)
    {
        const u32 n = poly.NumVertices;
        if (!IsValidScale(Scale) || n < 2 || n > 10 || poly.VTop >= n ||
            poly.VBottom >= n || index >= MaxPolygons)
            return false;

        rp.FirstXSpan = NumIndices;
        rp.Attr = poly.Attr;
        rp.XMin = Width * Scale;
        rp.XMax = 0;
        Positions positions;
        for (u32 i = 0; i < n; ++i)
        {
            if (!poly.Vertices[i])
                return false;
            const auto& v = *poly.Vertices[i];
            if (u32(v.FinalPosition[0]) > 511 || u32(v.FinalPosition[1]) > Height)
                return false;
            if (Scale == 1)
            {
                positions[i][0] = v.FinalPosition[0];
                positions[i][1] = v.FinalPosition[1];
            }
            else
            {
                // Use the same four fractional viewport bits as GL Compute.
                if (u32(v.HiresPosition[0]) > 0x1FFF || u32(v.HiresPosition[1]) > 0xFFF)
                    return false;
                positions[i][0] = (v.HiresPosition[0] * Scale) >> 4;
                positions[i][1] = (v.HiresPosition[1] * Scale) >> 4;
            }
        }

        // Native ties can separate at higher precision. Keep the DS-selected
        // endpoints on ties, but walk from the actual highest to lowest row.
        u32 top = poly.VTop, bottom = poly.VBottom;
        for (u32 i = 0; i < n; ++i)
        {
            if (positions[i][1] < positions[top][1]) top = i;
            if (positions[i][1] > positions[bottom][1]) bottom = i;
        }
        // A vertex on native row 192 can have a fractional component. Clip
        // the emitted rows only, retaining the original slope and attributes.
        rp.YTop = std::min<s32>(positions[top][1], Height * Scale);
        rp.YBot = std::min<s32>(positions[bottom][1], Height * Scale);

        u32 span[2] {};
        const auto emit = [&](u32 y) {
            Indices[NumIndices++] = {index | (span[0] << 16), span[1] | (y << 16)};
        };
        const u32 lines = std::max(1, rp.YBot - rp.YTop);
        if (NumIndices + lines > IndexCapacity || NumSpans + n + 2 > MaxYSpans)
            return false;

        if (rp.YTop == rp.YBot)
        {
            ++rp.YBot;
            u32 left = 0, right = 0;
            for (u32 i : {1u, n - 1})
            {
                if (positions[i][0] < positions[left][0])
                    left = i;
                if (positions[i][0] > positions[right][0])
                    right = i;
            }
            span[0] = NumSpans++;
            span[1] = NumSpans++;
            SetupYSpanDummy(&rp, &Spans[span[0]], &poly, left, 0, positions);
            SetupYSpanDummy(&rp, &Spans[span[1]], &poly, right, 1, positions);
            emit(rp.YTop);
            return true;
        }

        // Walk the two chains in opposite directions and skip horizontal
        // edges before emitting each row. The bottom vertex ends both walks.
        u32 current[2] = {top, top};
        u32 next[2] {};
        const auto advance = [&](u32 i, int side) {
            return (i + (poly.FacingView != bool(side) ? 1 : n - 1)) % n;
        };
        const auto setup = [&](int side) {
            span[side] = NumSpans++;
            SetupYSpan(&rp, &Spans[span[side]], &poly, current[side], next[side], side, positions);
        };
        for (int side = 0; side < 2; ++side)
        {
            next[side] = advance(current[side], side);
            setup(side);
        }
        for (s32 y = rp.YTop; y < rp.YBot; ++y)
        {
            for (int side = 0; side < 2; ++side)
            {
                const u32 previous = current[side];
                while (current[side] != bottom && y >= positions[next[side]][1])
                {
                    current[side] = next[side];
                    next[side] = advance(current[side], side);
                }
                if (previous != current[side])
                    setup(side);
            }
            emit(y);
        }
        return true;
    }
};
}
