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

#ifndef MELONDS_LATENCYTRACE_H
#define MELONDS_LATENCYTRACE_H

#include <atomic>
#include <cstdint>

namespace melonDS::LatencyTrace
{
using FrameId = std::uint64_t;

namespace Detail
{
struct ThreadContext
{
    int Instance = -1;
    FrameId Frame = 0;
    bool ReadKeypad = false;
};

extern std::atomic<bool> Recording;
extern thread_local ThreadContext Context;
void Record(const char* name, int instance, FrameId frame, std::int64_t value);
}

// Each emulation thread binds once. The first bind reads MELONDS_LATENCY_TRACE.
void BindInstance(int instance);
void BeginFrame();
void EndFrame();

inline bool Enabled()
{
    return Detail::Recording.load(std::memory_order_acquire);
}

inline FrameId CurrentFrame()
{
    return Enabled() ? Detail::Context.Frame : 0;
}

// Labels must have static storage and contain no CSV separators or line breaks.
inline void Mark(const char* name, std::int64_t value = 0)
{
    if (Enabled())
        Detail::Record(name, Detail::Context.Instance, Detail::Context.Frame, value);
}

inline void Mark(const char* name, int instance, FrameId frame, std::int64_t value = 0)
{
    if (Enabled())
        Detail::Record(name, instance, frame, value);
}

inline void MarkKeypadRead(std::uint32_t address)
{
    if (!Enabled()) return;

    auto& context = Detail::Context;
    if (!context.Frame || context.ReadKeypad) return;

    context.ReadKeypad = true;
    Detail::Record("guest.keypad.first_read", context.Instance, context.Frame, address);
}
}

#endif
