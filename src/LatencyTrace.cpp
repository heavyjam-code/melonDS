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

#include "LatencyTrace.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <locale>
#include <new>
#include <thread>

namespace melonDS::LatencyTrace
{
namespace Detail
{
std::atomic<bool> Recording {false};
thread_local ThreadContext Context;
}

namespace
{
using Clock = std::chrono::steady_clock;
constexpr std::uint64_t kCapacity = 1 << 20;
constexpr std::uint64_t kClosed = std::uint64_t {1} << 63;

struct Event
{
    std::int64_t Timestamp;
    FrameId Frame;
    const char* Name;
    std::int64_t Value;
    int Instance;
    std::atomic<bool> Ready {false};
};

std::atomic<std::uint64_t> NextEvent {0};
std::atomic<FrameId> NextFrame {1};
std::filesystem::path OutputPath;
Clock::time_point StartTime;
Event* Events;

std::int64_t Nanoseconds(Clock::duration duration)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
}

void WriteTrace()
{
    Detail::Recording.store(false, std::memory_order_release);

    // Setting the high bit closes reservations. Every earlier reservation either
    // published its slot or will do so before the writer reads and frees it.
    const auto reserved = NextEvent.fetch_or(kClosed, std::memory_order_relaxed);
    const auto count = std::min(reserved, kCapacity);
    std::ofstream output(OutputPath, std::ios::binary);
    output.imbue(std::locale::classic());
    output << "timestamp_ns,instance,frame,event,value\n";
    output << "0,-1,0,trace.start," << Nanoseconds(StartTime.time_since_epoch()) << '\n';
    for (std::uint64_t i = 0; i < count; i++)
    {
        const Event& event = Events[i];
        while (!event.Ready.load(std::memory_order_acquire))
            std::this_thread::yield();

        output << event.Timestamp << ',' << event.Instance << ',' << event.Frame << ','
               << event.Name << ',' << event.Value << '\n';
    }
    output << Nanoseconds(Clock::now() - StartTime) << ",-1,0,trace.dropped," << reserved - count << '\n';
    output.close();
    if (!output)
        std::fputs("Could not write MELONDS_LATENCY_TRACE output.\n", stderr);

    delete[] Events;
}

bool Initialize()
{
#ifdef _WIN32
    const auto* path = _wgetenv(L"MELONDS_LATENCY_TRACE");
#else
    const auto* path = std::getenv("MELONDS_LATENCY_TRACE");
#endif
    if (!path || !*path) return false;

    std::error_code error;
    OutputPath = std::filesystem::absolute(path, error);
    if (error)
    {
        std::fputs("Could not resolve MELONDS_LATENCY_TRACE output path.\n", stderr);
        return false;
    }

    Events = new (std::nothrow) Event[kCapacity];
    if (!Events || std::atexit(WriteTrace) != 0)
    {
        delete[] Events;
        std::fputs("Could not initialize MELONDS_LATENCY_TRACE.\n", stderr);
        return false;
    }

    StartTime = Clock::now();
    Detail::Recording.store(true, std::memory_order_release);
    return true;
}
}

void Detail::Record(const char* name, int instance, FrameId frame, std::int64_t value)
{
    const auto index = NextEvent.fetch_add(1, std::memory_order_relaxed);
    if (index >= kCapacity) return;

    Event& event = Events[index];
    event.Timestamp = Nanoseconds(Clock::now() - StartTime);
    event.Frame = frame;
    event.Name = name;
    event.Value = value;
    event.Instance = instance;
    event.Ready.store(true, std::memory_order_release);
}

void BindInstance(int instance)
{
    static const bool initialized = Initialize();
    if (initialized)
        Detail::Context.Instance = instance;
}

void BeginFrame()
{
    if (!Enabled()) return;

    auto& context = Detail::Context;
    context.Frame = NextFrame.fetch_add(1, std::memory_order_relaxed);
    context.ReadKeypad = false;
    Detail::Record("frame.begin", context.Instance, context.Frame, 0);
}

void EndFrame()
{
    if (!Enabled()) return;

    auto& context = Detail::Context;
    Detail::Record("frame.end", context.Instance, context.Frame, 0);
    context.Frame = 0;
}
}
