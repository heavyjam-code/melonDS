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

// Build with a C++17 compiler, assertions enabled and src in the include path. This test
// needs neither Qt nor Vulkan.
//   g++ -std=c++17 -Isrc tools/duplicate-frame-test.cpp -o duplicate-frame-test
#include "../src/frontend/qt_sdl/DuplicateFramePolicy.h"
#include "../src/frontend/qt_sdl/Vulkan2DChanges.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <functional>
#include <memory>
#include <random>
#include <vector>

#ifdef NDEBUG
#error "This test relies on assert()"
#endif

using namespace melonDS;
using namespace melonDS::Vulkan2D;
using Policy = DuplicateFramePolicy;
using Decision = Policy::Decision;

namespace
{
constexpr unsigned Top = 1, Bottom = 2, Both = 3;

// What a game does in one guest frame. The policy only sees versions and flags, but this
// also keeps track of what is on the display, to check what the player gets to see.
struct Input
{
    unsigned changes = 0; // Screens with new contents
    unsigned live3D = Top;
    bool sceneFollows = false;
    bool presentWorks = true;
    bool force = false;
    bool layoutChange = false;
    unsigned visible = Both;
};

struct Game
{
    Policy policy;
    Policy::Frame frame;
    unsigned index = 0;
    unsigned stale[2] {}; // Frames for which an update has been missing
    unsigned maxStale[2] {};
    unsigned skippedInARow = 0;
    ContentVersion displayed[2] {};
    std::vector<unsigned> presents, holds, duplicates;

    Game() { frame.screens[0] = NextContentVersion(); frame.screens[1] = NextContentVersion(); }

    Decision Run(const Input& input)
    {
        for (unsigned i = 0; i < 2; ++i)
        {
            if (input.changes & (1u << i))
                frame.screens[i] = NextContentVersion();
        }
        frame.window += input.layoutChange;
        frame.visible = input.visible;
        frame.live3D = input.live3D;
        frame.sceneFollows = input.sceneFollows;
        frame.force = input.force;
        const auto decision = policy.Consider(frame);
        if (decision == Decision::Present)
        {
            policy.Finish(input.presentWorks);
            if (input.presentWorks)
            {
                presents.push_back(index);
                std::copy(frame.screens, frame.screens + 2, displayed);
                skippedInARow = 0;
            }
        }
        else
        {
            (decision == Decision::Deferred ? holds : duplicates).push_back(index);
            ++skippedInARow;
        }
        for (unsigned i = 0; i < 2; ++i)
        {
            const bool missing = (input.visible & (1u << i)) && frame.screens[i] != displayed[i];
            stale[i] = missing ? stale[i] + 1 : 0;
            maxStale[i] = std::max(maxStale[i], stale[i]);
        }
        ++index;
        return decision;
    }

    // Distances between presents, without the ones before the cadence is known
    std::vector<unsigned> Gaps(unsigned from) const
    {
        std::vector<unsigned> gaps;
        for (std::size_t i = 1; i < presents.size(); ++i)
        {
            if (presents[i - 1] >= from)
                gaps.push_back(presents[i] - presents[i - 1]);
        }
        return gaps;
    }
    bool Even(unsigned gap, unsigned from = 4) const
    {
        const auto gaps = Gaps(from);
        return !gaps.empty() && std::all_of(gaps.begin(), gaps.end(), [=](unsigned g) { return g == gap; });
    }
};

Game Play(unsigned frames, const std::function<Input(unsigned)>& script)
{
    Game game;
    for (unsigned i = 0; i < frames; ++i)
        game.Run(script(i));
    return game;
}

void TestMixedCadence()
{
    // 3D at half the refresh rate, and the other screen in the opposite phase. The two
    // screens are never repeated together, so a comparison of whole frames finds nothing.
    for (unsigned scene : {Top, Bottom})
    {
        const auto game = Play(600, [&](unsigned i) {
            Input in;
            in.live3D = scene;
            in.changes = i % 2 ? Both ^ scene : scene;
            in.sceneFollows = i % 2;
            return in;
        });
        assert(game.Even(2, 0) && game.presents.size() == 300 && game.presents[0] == 0);
        assert(game.holds.size() == 300 && game.duplicates.empty());
        assert(game.maxStale[scene == Top ? 0 : 1] == 0 && game.maxStale[scene == Top ? 1 : 0] == 1);
    }

    // The same with an animation at the full rate on the other screen, and with a static one.
    auto game = Play(600, [](unsigned i) { return Input {i % 2 ? Bottom : Both, Top, i % 2 == 1}; });
    assert(game.Even(2) && game.maxStale[0] == 0 && game.maxStale[1] == 1);
    game = Play(600, [](unsigned i) { return Input {i % 2 ? 0 : Top, Top, i % 2 == 1}; });
    assert(game.Even(2) && game.holds.empty() && game.maxStale[0] == 0);

    // One dropped game frame changes the phase, but not the spacing after that.
    game = Play(601, [](unsigned i) {
        const bool scene = i < 300 ? i % 2 == 0 : i % 2 == 1;
        const bool next = i + 1 < 300 ? i % 2 == 1 : i % 2 == 0;
        return Input {scene ? Top : Bottom, Top, next};
    });
    assert(game.maxStale[0] == 0 && game.maxStale[1] <= 1);
    const auto gaps = game.Gaps(0);
    assert(std::count_if(gaps.begin(), gaps.end(), [](unsigned gap) { return gap != 2; }) <= 2);
}

void TestOtherRates()
{
    auto game = Play(300, [](unsigned) { return Input {Top, Top, true}; });
    assert(game.presents.size() == 300);

    game = Play(300, [](unsigned i) { return Input {i % 3 ? 0 : Top, Top, i % 3 == 2}; });
    assert(game.Even(3) && game.maxStale[0] == 0);

    // Holding for a single frame can't align this one. Both screens still are up to date.
    game = Play(300, [](unsigned i) { return Input {i % 3 ? Bottom : Both, Top, i % 3 == 2}; });
    assert(game.presents.size() >= 200 && game.maxStale[0] == 0 && game.maxStale[1] == 1);

    // A movie without 3D, at a quarter of the refresh rate
    game = Play(400, [](unsigned i) { return Input {i % 4 ? 0 : Both, 0, false}; });
    assert(game.Even(4) && game.presents.size() == 100 && game.maxStale[0] == 0);

    // Nothing moves. Keep presenting at a low rate.
    game = Play(400, [](unsigned) { return Input {}; });
    assert(game.Even(Policy::MaxDuplicates + 1) && game.duplicates.size() == 300);
}

void TestFluent2D()
{
    // 2D menus at the full rate never lose a frame, with or without a static 3D scene.
    for (unsigned live3D : {0u, Top, Bottom, Both})
    {
        for (unsigned changes : {Top, Bottom, Both})
        {
            const auto game = Play(240, [&](unsigned) { return Input {changes, live3D, false}; });
            assert(game.presents.size() == 240);
        }
    }

    // A 2D layer on top of the 3D scene is part of the same screen.
    auto game = Play(240, [](unsigned i) { return Input {Top, Top, i % 2 == 1}; });
    assert(game.presents.size() == 240);

    // The game renders each frame, but the image stays the same. After the first broken
    // promise, the other screen isn't held anymore.
    game = Play(240, [](unsigned i) { return Input {i ? Bottom : Both, Top, true}; });
    assert(game.holds.size() <= 1 && game.presents.size() >= 239 && game.maxStale[1] <= 1);
    game = Play(240, [](unsigned i) { return Input {i == 20 ? Both : Bottom, Top, true}; });
    assert(game.holds == (std::vector<unsigned> {1, 21}) && game.maxStale[1] == 1);
    // It recovers with the next real change.
    game = Play(240, [](unsigned i) {
        return i < 60 ? Input {Bottom, Top, true} : Input {i % 2 ? Bottom : Top, Top, i % 2 == 1};
    });
    assert(game.Even(2, 62));
}

void TestScreens()
{
    // 3D on both screens, by alternating the LCDs. Every frame has a new image.
    auto game = Play(240, [](unsigned i) { const unsigned s = i % 2 ? Top : Bottom; return Input {s, s, true}; });
    assert(game.presents.size() == 240);
    game = Play(240, [](unsigned i) { return Input {Both, i % 2 ? Top : Bottom, true}; });
    assert(game.presents.size() == 240);

    // Swapping the LCDs changes both
    game = Play(9, [](unsigned i) {
        const unsigned scene = i < 5 ? Top : Bottom;
        return Input {i == 5 ? Both : i % 2 ? Both ^ scene : scene, scene, i % 2 == 1};
    });
    assert(std::count(game.presents.begin(), game.presents.end(), 5u) == 1);

    // Only one of the screens is visible. The hidden one never causes or delays a present.
    game = Play(240, [](unsigned i) {
        Input in {i % 2 ? Bottom : Top, Top, i % 2 == 1};
        in.visible = Top;
        return in;
    });
    assert(game.Even(2, 0) && game.holds.empty() && game.maxStale[0] == 0);
    game = Play(240, [](unsigned i) {
        Input in {i % 2 ? Bottom : Top, Top, i % 2 == 1};
        in.visible = Bottom;
        return in;
    });
    assert(game.Even(2) && game.holds.empty() && game.maxStale[1] == 0);
    game = Play(240, [](unsigned i) {
        Input in {i % 2 ? Bottom : Both, Top, i % 2 == 1};
        in.visible = Bottom;
        return in;
    });
    assert(game.presents.size() == 240);
}

void TestWindow()
{
    // Layout, size and OSD changes show up at once, also in place of a skip or a hold.
    for (unsigned at = 40; at < 44; ++at)
    {
        for (bool layout : {false, true})
        {
            const auto game = Play(80, [&](unsigned i) {
                Input in {i % 2 ? Bottom : Top, Top, i % 2 == 1};
                (layout ? in.layoutChange : in.force) = i == at;
                return in;
            });
            assert(std::count(game.presents.begin(), game.presents.end(), at) == 1);
            assert(game.maxStale[0] == 0 && game.maxStale[1] <= 1 && game.Even(2, 46));
        }
        const auto still = Play(80, [&](unsigned i) { Input in; in.layoutChange = i == at; return in; });
        assert(std::count(still.presents.begin(), still.presents.end(), at) == 1);
    }

    // A frame which was presented without asking, like while paused, says nothing about
    // its contents. The next one is always displayed.
    Game game;
    game.Run({});
    assert(game.Run({}) == Decision::Duplicate);
    game.policy.Finish(true);
    assert(game.Run({}) == Decision::Present);
    assert(game.Run({}) == Decision::Duplicate);

    // So are frames with unknown contents.
    game.frame.screens[0] = 0;
    assert(game.Run({}) == Decision::Present);
    assert(game.Run({}) == Decision::Present);
    game.frame.screens[0] = NextContentVersion();
    assert(game.Run({}) == Decision::Present);
    assert(game.Run({}) == Decision::Duplicate);
}

void TestFailedPresents()
{
    Input busy;
    busy.presentWorks = false;

    // Never count something as displayed if it wasn't.
    Game game;
    game.Run({});
    busy.changes = Top;
    assert(game.Run(busy) == Decision::Present);
    busy.changes = 0;
    assert(game.Run(busy) == Decision::Present);
    assert(game.Run({}) == Decision::Present);
    assert(game.Run({}) == Decision::Duplicate);

    // The early attempt and the retry at the end of the frame see the same frame.
    game.frame.screens[0] = NextContentVersion();
    assert(game.policy.Consider(game.frame) == Decision::Present);
    game.policy.Finish(false);
    assert(game.policy.Consider(game.frame) == Decision::Present);
    game.policy.Finish(true);
    assert(game.policy.Consider(game.frame) == Decision::Duplicate);

    // An overlay which couldn't be displayed is still due.
    busy.layoutChange = true;
    assert(game.Run(busy) == Decision::Present);
    busy.layoutChange = false;
    assert(game.Run(busy) == Decision::Present);
    assert(game.Run({}) == Decision::Present);

    // A held update isn't held again because of a failed present.
    Game held;
    held.Run({Both, Top, false});
    held.Run({Top, Top, false});
    assert(held.Run({Bottom, Top, true}) == Decision::Deferred);
    Input failed {Top, Top, false, false};
    assert(held.Run(failed) == Decision::Present);
    assert(held.Run({Bottom, Top, true}) == Decision::Present);

    // The repeats of a static image are retried as well, for example after a window was
    // minimized.
    Game still;
    still.Run({});
    for (unsigned i = 0; i < Policy::MaxDuplicates; ++i)
        assert(still.Run({}) == Decision::Duplicate);
    for (unsigned i = 0; i < 5; ++i)
        assert(still.Run(busy) == Decision::Present);
    assert(still.Run({}) == Decision::Present);
    assert(still.Run({}) == Decision::Duplicate);
}

// Whatever a game does, new contents of a 3D screen are never delayed, everything else for
// one frame at most, and skipping doesn't go on forever.
void TestAnything()
{
    std::mt19937 random(7);
    for (unsigned round = 0; round < 400; ++round)
    {
        Game game;
        const unsigned density = 1 + random() % 6;
        const bool failures = round % 4 == 0;
        for (unsigned i = 0; i < 500; ++i)
        {
            Input in;
            in.changes = (random() % density == 0 ? Top : 0) | (random() % density == 0 ? Bottom : 0);
            in.live3D = random() % 8 ? Top : random() % 4;
            in.sceneFollows = random() % 2;
            in.layoutChange = random() % 50 == 0;
            in.force = random() % 50 == 0;
            in.presentWorks = !failures || random() % 5;
            const auto decision = game.Run(in);
            const unsigned missing = (game.stale[0] ? Top : 0) | (game.stale[1] ? Bottom : 0);
            assert(!(in.layoutChange || in.force) || decision == Decision::Present);
            if (decision == Decision::Duplicate)
                assert(!missing);
            if (decision == Decision::Deferred)
                assert(in.sceneFollows && in.live3D && missing && !(missing & in.live3D));
            if (!failures)
                assert(game.stale[0] <= 1 && game.stale[1] <= 1);
            assert(game.skippedInARow <= Policy::MaxDuplicates + 1);
        }
    }
}

void TestPixels()
{
    std::vector<std::uint32_t> pixels(256 * 192);
    PixelVersions versions;
    const auto bytes = pixels.size() * sizeof(pixels[0]);
    const auto first = versions.Update(0, pixels.data(), bytes);
    const auto other = versions.Update(1, pixels.data(), bytes);
    assert(first && other && first != other);
    auto copy = pixels;
    assert(versions.Update(0, copy.data(), bytes) == first);
    pixels.back() ^= 1;
    const auto second = versions.Update(0, pixels.data(), bytes);
    assert(second != first && versions.Update(1, copy.data(), bytes) == other);
    assert(versions.Update(0, copy.data(), bytes) != first);
}

// A frame of compositor inputs, similar to what the renderer records for a 3D game.
struct Compositor
{
    static constexpr u32 BGPages = 1024;
    std::unique_ptr<ScreenChanges> changes = std::make_unique<ScreenChanges>();
    std::vector<Scanline2D> lines = std::vector<Scanline2D>(384);
    std::vector<u8> vram[2] = {std::vector<u8>(512 * 1024), std::vector<u8>(128 * 1024)};
    std::vector<u8> bgPalette = std::vector<u8>(32 * 1024), objPalette = std::vector<u8>(8 * 1024);
    u64 scene = 1;
    ContentVersion last[2] {};
    // Called before each row, to change something in the middle of the frame.
    std::function<void(u32 row)> hblank;
    int writtenPage = -1; // page of engine A's background VRAM written by hblank

    Compositor()
    {
        std::mt19937 random(3);
        for (u32 i = 0; i < 384; ++i)
        {
            auto& line = lines[i];
            auto* words = reinterpret_cast<u32*>(&line);
            std::generate(words, words + sizeof(line) / sizeof(u32), [&] { return u32(random()); });
            line.row = line.vcount = i / 2;
            line.screen = i % 2;
            line.enabled = 3;
            line.forcedBlank = 0;
            line.brightness = 0;
            line.capture = 0;
            line.windows[0] = line.windows[1] = 0;
            line.display = 0x10000 | (i % 2 ? 0 : 8);
            line.layers = 0x1f;
            for (auto& control : line.bgCnt) control &= ~64u; // mosaic
            line.scene = i % 2 ? 0 : VK2D_SCENE_DIRECT;
        }
    }

    // Returns the screens which might look different from the last frame.
    unsigned Draw(bool complete = true, u32 rows = 192)
    {
        NonStupidBitField<1024> pagesA;
        NonStupidBitField<256> pagesB;
        NonStupidBitField<64> bgPages;
        NonStupidBitField<16> objPages;
        changes->SetScene(scene);
        for (u32 row = 0; row < rows; ++row)
        {
            pagesA.Clear();
            if (hblank) hblank(row);
            if (writtenPage >= 0) pagesA[writtenPage] = true;
            writtenPage = -1;
            for (u32 engine = 0; engine < 2; ++engine)
            {
                const bool all = row == 0;
                if (engine) changes->UpdateVRAM(1, ScreenChanges::Background, vram[1].data(), pagesB, all);
                else changes->UpdateVRAM(0, ScreenChanges::Background, vram[0].data(), pagesA, all);
                changes->UpdateVRAM(engine, ScreenChanges::BackgroundPalette, bgPalette.data(), bgPages, all);
                changes->UpdateVRAM(engine, ScreenChanges::ObjectPalette, objPalette.data(), objPages, all);
                changes->Record(engine, lines[2 * row + engine]);
            }
        }
        changes->Seal(complete);
        ContentVersion now[2] {};
        if (!changes->GetVersions(now))
            return ~0u;
        const unsigned changed = (now[0] != last[0] ? Top : 0) | (now[1] != last[1] ? Bottom : 0);
        std::copy(now, now + 2, last);
        return changed;
    }

    // The change must be noticed once, and the frame after it has to match again.
    void Expect(unsigned screens, const std::function<void()>& change, int caller = __builtin_LINE())
    {
        change();
        const unsigned changed = Draw(), repeated = Draw();
        if (changed != screens || repeated)
            std::fprintf(stderr, "Line %d: expected %u and 0, got %u and %u\n", caller, screens, changed, repeated);
        assert(changed == screens && !repeated);
    }
    void ExpectField(unsigned screens, u32 index, u32 Scanline2D::* field, u32 mask = 1, int caller = __builtin_LINE())
    {
        Expect(screens, [&] { lines[index].*field ^= mask; }, caller);
    }
};

void TestCompositorInputs()
{
    Compositor c;
    assert(c.Draw() == Both);
    assert(c.Draw() == 0);

    // Line 100 of engine A (top) and B (bottom)
    const u32 a = 200, b = 201;
    c.Expect(Top, [&] { ++c.scene; });
    c.ExpectField(Top, a, &Scanline2D::scene); // X scroll
    c.ExpectField(Top, a, &Scanline2D::brightness, 0x4005);
    c.ExpectField(Bottom, b, &Scanline2D::brightness, 0x8005);
    c.ExpectField(Top, a, &Scanline2D::blend, 0x40);
    c.ExpectField(Top, a, &Scanline2D::eva);
    c.ExpectField(Bottom, b, &Scanline2D::evb);
    c.ExpectField(Bottom, b, &Scanline2D::evy);
    c.Expect(Bottom, [&] { c.lines[b].bgX[1] ^= 1; });
    c.Expect(Bottom, [&] { c.lines[b].bgY[0] ^= 1; });
    c.Expect(Top, [&] { c.lines[a].bgCnt[0] ^= 1; }); // priority of the 3D layer
    c.Expect(Bottom, [&] { c.lines[b].refX[1] ^= 256; });
    c.Expect(Bottom, [&] { c.lines[b].rotC[0] ^= 1; });
    c.Expect(Top, [&] { c.lines[a].palette[3] ^= 1; });
    c.Expect(Bottom, [&] { c.lines[b].palette[255] ^= 0x10000; });
    c.Expect(Bottom, [&] { c.lines[b].obj[17] ^= 1; });
    c.Expect(Top, [&] { c.lines[a].obj[255] ^= 1u << 18; });
    c.ExpectField(Top, a, &Scanline2D::layers, 2);
    c.ExpectField(Bottom, b, &Scanline2D::forcedBlank);
    c.ExpectField(Bottom, b, &Scanline2D::forcedBlank);
    c.ExpectField(Top, 0, &Scanline2D::enabled, 2);
    c.ExpectField(Bottom, 383, &Scanline2D::enabled, 1);
    c.Expect(Top, [&] { c.lines[a].display |= 0x2000; c.lines[a].windows[0] = 0x14020; });
    c.Expect(Top, [&] { c.lines[a].windows[0] ^= 1; });
    c.Expect(Top, [&] { c.lines[a].winMasks ^= 1; });
    c.ExpectField(0, a, &Scanline2D::bgMosaicX);
    c.Expect(Top, [&] { c.lines[a].bgCnt[3] |= 64; });
    c.ExpectField(Top, a, &Scanline2D::bgMosaicX);
    c.ExpectField(Top, a, &Scanline2D::bgMosaicLine);

    // None of these are visible.
    c.ExpectField(0, a, &Scanline2D::capture);
    c.ExpectField(0, a, &Scanline2D::display, 0x00f01000); // OBJ mapping, already part of the sprites
    c.ExpectField(0, 3, &Scanline2D::brightness, 0x000f); // neither up nor down
    c.Expect(0, [&] { c.lines[a].bgX[0] ^= 1; c.lines[a].bgY[0] ^= 1; }); // BG0 is the 3D layer
    c.Expect(0, [&] { c.lines[a].windows[1] = 0x1234; });
    c.Expect(0, [&] { c.lines[a].source[5] ^= 1; });
    c.Expect(0, [&] { c.lines[a].pages[5] ^= 1; }); // where VRAM is, not what it contains
    c.Expect(Bottom, [&] { c.lines[b].layers &= ~4u; });
    c.Expect(0, [&] { c.lines[b].bgX[2] ^= 1; c.lines[b].refX[0] ^= 256; });
    c.ExpectField(0, 193, &Scanline2D::scene);

    // Fields which weren't written for a blank line keep their old values.
    c.Expect(Top, [&] { c.lines[a].forcedBlank = 1; });
    c.Expect(0, [&] { c.lines[a].palette[0] ^= 1; c.lines[a].obj[0] ^= 1; c.lines[a].layers ^= 1; });
    c.ExpectField(Top, a, &Scanline2D::brightness, 0x8007);

    // Without the 3D layer, a new scene isn't visible.
    c.Expect(Top, [&] { for (u32 i = 0; i < 384; i += 2) c.lines[i].layers &= ~1u; });
    c.Expect(0, [&] { ++c.scene; });
    c.Expect(Top, [&] { c.lines[40].layers |= 1; });
    c.Expect(Top, [&] { ++c.scene; });

    // Software 3D is compared by pixels, and VRAM or FIFO display only by its 256 halfwords.
    c.Expect(Top, [&] { c.lines[40].scene = 0; });
    c.Expect(0, [&] { ++c.scene; });
    c.Expect(Top, [&] { c.lines[40].source[255] ^= 1; });
    c.Expect(Top, [&] { c.lines[40].display ^= 0x30000; });
    c.Expect(Top, [&] { c.lines[40].source[127] ^= 1; });
    c.Expect(0, [&] { c.lines[40].source[128] ^= 1; c.lines[40].palette[0] ^= 1; });
}

void TestCompositorMemory()
{
    Compositor c;
    c.Draw();
    assert(c.Draw() == 0);

    c.Expect(Top, [&] { c.vram[0][300000] ^= 1; });
    c.Expect(Bottom, [&] { c.vram[1][5] ^= 1; });
    c.Expect(Both, [&] { c.objPalette[5] ^= 1; });
    c.Expect(0, [&] { c.bgPalette[5] ^= 1; }); // extended palettes are off
    c.Expect(Bottom, [&] { c.lines[9].display |= 0x40000000; });
    c.Expect(Bottom, [&] { c.bgPalette[5] ^= 1; });

    // Writing the same data again isn't a change.
    c.hblank = [&](u32 row) { if (row == 50) c.writtenPage = 7; };
    assert(c.Draw() == 0);
    // A write in the middle of a frame affects that frame, and all rows of the next one.
    c.hblank = [&](u32 row) { if (row == 191) { c.vram[0][7 * 512] ^= 1; c.writtenPage = 7; } };
    assert(c.Draw() == Top);
    c.hblank = nullptr;
    assert(c.Draw() == Top);
    assert(c.Draw() == 0);
    // Contents which alternate within each frame are always reported.
    c.hblank = [&](u32 row) { if (row == 0 || row == 96) { c.vram[0][7 * 512] ^= 1; c.writtenPage = 7; } };
    for (int i = 0; i < 4; ++i)
        assert(c.Draw() & Top);
}

void TestCompositorFrames()
{
    Compositor c;
    c.Draw();
    c.Draw();
    // The engines trade places, with otherwise equal contents
    for (int i = 0; i < 3; ++i)
    {
        for (auto& line : c.lines) line.screen ^= 1;
        assert(c.Draw() == Both);
    }
    assert(c.Draw() == 0);

    // An incomplete frame has no version. What changed in it is reported afterwards, even
    // if the next frame is the same.
    c.lines[10].bgX[3] ^= 1;
    assert(c.Draw(false) == ~0u);
    assert(c.Draw() == (c.lines[10].screen ? Bottom : Top));
    assert(c.Draw() == 0);
    c.lines[10].bgX[3] ^= 1;
    assert(c.Draw(true, 100) == ~0u);
    assert(c.Draw() != 0);
    assert(c.Draw() == 0);

    // A different tracker never repeats a version.
    ContentVersion old[2] = {c.last[0], c.last[1]};
    Compositor d;
    d.Draw();
    assert(d.last[0] > std::max(old[0], old[1]) && d.last[1] > std::max(old[0], old[1]));
}

// The tracker and the policy together, for a game which renders at half the refresh rate.
void TestTogether()
{
    Compositor c;
    Policy policy;
    std::vector<unsigned> presents;
    for (unsigned i = 0; i < 240; ++i)
    {
        if (i % 2 == 0) ++c.scene;
        else for (u32 line = 1; line < 384; line += 2) ++c.lines[line].bgX[1];
        // Never displayed
        c.lines[0].pages[0] = c.lines[0].capture = i;
        c.Draw();
        Policy::Frame frame {1, {}, Both, Top, i % 2 == 1, false};
        assert(c.changes->GetVersions(frame.screens));
        if (policy.Consider(frame) != Decision::Present)
            continue;
        policy.Finish(true);
        presents.push_back(i);
    }
    assert(presents.size() == 120);
    for (unsigned i = 0; i < 120; ++i)
        assert(presents[i] == 2 * i);
}
}

int main()
{
    TestMixedCadence();
    TestOtherRates();
    TestFluent2D();
    TestScreens();
    TestWindow();
    TestFailedPresents();
    TestAnything();
    TestPixels();
    TestCompositorInputs();
    TestCompositorMemory();
    TestCompositorFrames();
    TestTogether();
    std::puts("PASS");
}
