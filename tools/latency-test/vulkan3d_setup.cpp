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

// Standalone CPU checks for the native Vulkan compute inputs. No Vulkan,
// window, Qt, or ROM needed. From the repository root, using a C and C++ compiler:
//   cc -c src/xxhash/xxhash.c -o xxhash.o
//   c++ -std=c++17 -Isrc tools/latency-test/vulkan3d_setup.cpp xxhash.o -o vulkan3d_setup

#include <cstdlib>
#include <cstdio>
#include <vector>
#include "frontend/qt_sdl/Vulkan3DSpan.h"
#include "GPU3D_Texcache.h"

using namespace melonDS;
using namespace melonDS::Vulkan3DSpan;

#define CHECK(expression) do { if (!(expression)) { \
    std::fprintf(stderr, "Check failed at line %d: %s\n", __LINE__, #expression); \
    std::exit(1); \
} } while (0)

static void CheckPixels()
{
    u32 row[Width], scratch[Width];
    for (u32 i = 0; i < Width; ++i)
        row[i] = i + 1;
    for (u32 offset = 0; offset < 512; ++offset)
    {
        const auto* result = ScrollLine(row, scratch, offset);
        for (u32 x = 0; x < Width; ++x)
        {
            const u32 src = (x + offset) & 511;
            CHECK(result[x] == (src < Width ? row[src] : 0));
        }
    }
    const auto expand = [](u32 v) { return v ? 2 * v + 1 : 0; };
    for (u32 i = 0; i < 0x8000; ++i)
    {
        const u32 r = expand(i & 31), g = expand((i >> 5) & 31), b = expand(i >> 10);
        for (u32 alpha = 0; alpha < 32; ++alpha)
        {
            // Polygon ID and fog bits must never bleed into the packed colour.
            const u32 color = i | (alpha << 16) | 0x3F008000;
            CHECK(RGBA(color) == (r | (g << 8) | (b << 16) | (alpha << 24)));
        }
    }
}

static void CheckSpans()
{
    std::vector<SpanSetupY> spans(MaxYSpans);
    std::vector<SetupIndices> indices(MaxIndices);
    Builder builder {spans.data(), indices.data()};
    Vertex vertices[4] {};
    Polygon polygon {};
    polygon.NumVertices = 4;
    polygon.VTop = 0;
    polygon.VBottom = 2;
    polygon.FacingView = true;
    for (u32 i = 0; i < polygon.NumVertices; ++i)
    {
        polygon.Vertices[i] = &vertices[i];
        polygon.FinalW[i] = 0x100;
        vertices[i].FinalPosition[0] = i >= 2 ? 256 : 0;
        vertices[i].FinalPosition[1] = i == 1 || i == 2 ? 192 : 0;
        vertices[i].HiresPosition[0] = vertices[i].FinalPosition[0] * 16;
        vertices[i].HiresPosition[1] = vertices[i].FinalPosition[1] * 16;
    }

    for (u32 i = 0; i < MaxPolygons; ++i)
    {
        RenderPolygon rp {};
        CHECK(builder.Add(polygon, i, rp));
        CHECK(rp.FirstXSpan == i * Height && rp.YTop == 0 && rp.YBot == Height);
        CHECK(rp.XMin == 0 && rp.XMax == 255);
        for (u32 y = 0; y < Height; ++y)
        {
            const auto& setup = indices[i * Height + y];
            CHECK((setup.PolySpanL & 0xFFFF) == i);
            CHECK((setup.SpanRY >> 16) == y);
            CHECK(spans[setup.PolySpanL >> 16].X0 == 0);
            CHECK(spans[setup.SpanRY & 0xFFFF].X0 == 256);
        }
    }
    CHECK(builder.NumIndices == MaxIndices);
    RenderPolygon rp {};
    CHECK(!builder.Add(polygon, 0, rp));

    // Every polygon has Scale times as many interpolation rows and the
    // packed setup still reaches the last scaled row at maximum capacity.
    for (u32 scale : {2u, 4u, 8u})
    {
        indices.resize(scale * MaxIndices);
        builder = {spans.data(), indices.data(), s32(scale)};
        for (u32 i = 0; i < MaxPolygons; ++i)
        {
            CHECK(builder.Add(polygon, i, rp));
            CHECK(rp.FirstXSpan == i * scale * Height && rp.YBot == scale * Height);
            CHECK(rp.XMin == 0 && rp.XMax == scale * Width - 1);
            CHECK((indices[builder.NumIndices - 1].SpanRY >> 16) == scale * Height - 1);
        }
        CHECK(builder.NumIndices == MaxIndices * scale);
        CHECK(!builder.Add(polygon, 0, rp));
    }

    builder = {spans.data(), indices.data()};
    std::swap(polygon.Vertices[1], polygon.Vertices[3]);
    polygon.FacingView = false;
    CHECK(builder.Add(polygon, 0, rp));
    CHECK(spans[indices[0].PolySpanL >> 16].X0 == 0);
    CHECK(spans[indices[0].SpanRY & 0xFFFF].X0 == 256);

    for (auto& v : vertices)
        v.FinalPosition[1] = 55;
    CHECK(builder.Add(polygon, 1, rp));
    CHECK(rp.YTop == 55 && rp.YBot == 56);
    CHECK(spans[indices[Height].PolySpanL >> 16].IsDummy);
    CHECK(spans[indices[Height].SpanRY & 0xFFFF].X0 == 255);
    polygon.VBottom = 4;
    CHECK(!builder.Add(polygon, 2, rp));
    polygon.VBottom = 2;
    vertices[2].FinalPosition[1] = 255;
    CHECK(!builder.Add(polygon, 2, rp));
}

static void CheckWrappedTextures()
{
    using Cache = Texcache<int, int>;
    for (const u32 bytes : {128u * 1024, 512u * 1024})
    {
        std::vector<u8> vram(bytes, 0);
        std::vector<u64> dirty(bytes / (64 * VRAMDirtyGranularity), 0);
        for (const u32 size : {8u, 16u, 65536u, 2u * 1024 * 1024})
        {
            const u32 start = bytes - 8;
            const u64 hash = Cache::MaskedHash(vram.data(), bytes, start, size);
            CHECK(Cache::MaskedHash(vram.data(), bytes, start + 2 * bytes, size) == hash);
            dirty.front() = 1;
            CHECK(!Cache::CheckInvalid(start, size, hash, dirty.data(), vram.data(), bytes));
            vram.front() = 1;
            CHECK(Cache::CheckInvalid(start, size, hash, dirty.data(), vram.data(), bytes) == (size > 8));
            vram.front() = 0;
            dirty.front() = 0;
            dirty.back() = 1ull << 63;
            vram.back() = 1;
            CHECK(Cache::CheckInvalid(start, size, hash, dirty.data(), vram.data(), bytes));
            vram.back() = 0;
            dirty.back() = 0;
        }
    }
}

int main()
{
    CheckPixels();
    CheckSpans();
    CheckWrappedTextures();
    std::puts("Native Vulkan 3D setup checks passed.");
}
