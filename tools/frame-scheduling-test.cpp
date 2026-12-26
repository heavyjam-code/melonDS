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

// Build with a C++17 compiler and threads. This test needs neither Qt nor SDL.
#include "../src/frontend/qt_sdl/FramePacer.h"
#include "../src/frontend/qt_sdl/HostInputState.h"

#include <cassert>
#include <chrono>
#include <thread>

using melonDS::FramePacer;
using melonDS::HostInputState;
using namespace std::chrono_literals;

void TestFrameDeadlines()
{
    using Clock = FramePacer::Clock;
    const auto start = Clock::time_point {} + 1s;
    FramePacer pacer;

    const auto first = pacer.Advance(start, start + 5ms, 16ms, 60);
    assert(first.Deadline == start + 16ms);
    assert(first.RebaseLateness == 0ms);

    // Preserve the prior phase despite a late wake and a different guest line count.
    const auto shortFrame = pacer.Advance(start + 18ms, start + 22ms, 12ms, 60);
    assert(shortFrame.Deadline == start + 28ms);

    const auto mildLate = pacer.Advance(start + 28ms, start + 45ms, 16ms, 60);
    assert(mildLate.Deadline == start + 44ms);
    assert(mildLate.RebaseLateness == 0ms);

    const auto afterStall = pacer.Advance(start + 45ms, start + 90ms, 16ms, 60);
    assert(afterStall.Deadline == start + 90ms);
    assert(afterStall.RebaseLateness == 30ms);

    const auto recovered = pacer.Advance(start + 90ms, start + 95ms, 16ms, 60);
    assert(recovered.Deadline == start + 106ms);

    const auto fastForward = pacer.Advance(start + 107ms, start + 108ms, 2ms, 500);
    assert(fastForward.Deadline == start + 109ms);

    const auto slowMotion = pacer.Advance(start + 110ms, start + 112ms, 33ms, 30);
    assert(slowMotion.Deadline == start + 143ms);

    pacer.Reset();
    const auto resumed = pacer.Advance(start + 500ms, start + 511ms, 33ms, 30);
    assert(resumed.Deadline == start + 533ms);
    assert(resumed.RebaseLateness == 0ms);
}

void TestTimer()
{
    FramePacer pacer;
    const auto deadline = FramePacer::Clock::now() + 3ms;
    pacer.WaitUntil(deadline);
    assert(FramePacer::Clock::now() >= deadline);
    pacer.WaitUntil(deadline);
}

void TestInputSnapshot()
{
    constexpr unsigned button = 1 << 4;
    constexpr unsigned hotkey = 1 << 12;
    HostInputState input;
    auto sample = input.Sample();
    assert(sample.Keys == HostInputState::AllKeysReleased);
    assert(sample.Hotkeys == 0);
    assert(!sample.Touching);

    input.SetKeys(button, hotkey, true);
    input.Touch(10, 20);
    sample = input.Sample();
    assert(!(sample.Keys & button));
    assert(sample.Hotkeys & hotkey);
    assert(sample.Touching && sample.TouchX == 10 && sample.TouchY == 20);

    input.ReleaseKeys();
    sample = input.Sample();
    assert(sample.Keys == HostInputState::AllKeysReleased);
    assert(sample.Hotkeys == 0);
    assert(sample.Touching);
    input.ReleaseTouch();
    assert(!input.Sample().Touching);

    std::thread producer([&]()
    {
        for (unsigned i = 0; i < 10000; i++)
        {
            input.SetKeys(button, hotkey, i % 2 == 0);
            const auto x = static_cast<std::uint16_t>(i % 128);
            input.Touch(x, x + 10);
        }
    });

    for (int i = 0; i < 10000; i++)
    {
        sample = input.Sample();
        assert((!(sample.Keys & button)) == static_cast<bool>(sample.Hotkeys & hotkey));
        assert(!sample.Touching || sample.TouchY == sample.TouchX + 10);
    }
    producer.join();
}

int main()
{
    TestFrameDeadlines();
    TestTimer();
    TestInputSnapshot();
}
