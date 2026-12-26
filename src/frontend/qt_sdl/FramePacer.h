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

#ifndef MELONDS_FRAMEPACER_H
#define MELONDS_FRAMEPACER_H

#include <chrono>
#include <cstdint>
#include <optional>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace melonDS
{
class FramePacer
{
public:
    using Clock = std::chrono::steady_clock;

    struct Decision
    {
        Clock::time_point Deadline;
        Clock::duration RebaseLateness;
    };

    FramePacer() = default;
    FramePacer(const FramePacer&) = delete;
    FramePacer& operator=(const FramePacer&) = delete;

    ~FramePacer()
    {
#ifdef _WIN32
        if (Timer) CloseHandle(Timer);
#endif
    }

    void Reset()
    {
        Deadline.reset();
    }

    Decision Advance(Clock::time_point frameStart, Clock::time_point now,
                     Clock::duration framePeriod, double rate)
    {
        if (!Deadline || rate != Rate)
        {
            Deadline = frameStart;
            Rate = rate;
        }

        *Deadline += framePeriod;

        // A stall of at least one frame should not force subsequent frames to catch up.
        const auto lateness = now - *Deadline;
        if (lateness >= framePeriod)
        {
            Deadline = now;
            return {now, lateness};
        }

        return {*Deadline, Clock::duration::zero()};
    }

    void WaitUntil(Clock::time_point deadline)
    {
        if (deadline <= Clock::now()) return;

#ifdef _WIN32
        if (TryHighResolution && !Timer)
        {
            // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION can be absent in older SDK headers.
            constexpr DWORD highResolution = 0x00000002;
            Timer = CreateWaitableTimerExW(nullptr, nullptr, highResolution, TIMER_MODIFY_STATE | SYNCHRONIZE);
            TryHighResolution = Timer != nullptr;
        }

        if (Timer)
        {
            const auto remaining = deadline - Clock::now();
            if (remaining <= Clock::duration::zero()) return;

            using TimerTicks = std::chrono::duration<std::int64_t, std::ratio<1, 10000000>>;
            LARGE_INTEGER due;
            due.QuadPart = -std::chrono::ceil<TimerTicks>(remaining).count();
            if (SetWaitableTimer(Timer, &due, 0, nullptr, nullptr, FALSE) &&
                WaitForSingleObject(Timer, INFINITE) == WAIT_OBJECT_0)
                return;

            CloseHandle(Timer);
            Timer = nullptr;
            TryHighResolution = false;
        }
#endif

        std::this_thread::sleep_until(deadline);
    }

private:
    std::optional<Clock::time_point> Deadline;
    double Rate = 0;

#ifdef _WIN32
    HANDLE Timer = nullptr;
    bool TryHighResolution = true;
#endif
};
}

#endif
