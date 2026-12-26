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

#ifndef MELONDS_HOSTINPUTSTATE_H
#define MELONDS_HOSTINPUTSTATE_H

#include <cstdint>
#include <mutex>

namespace melonDS
{
// The GUI publishes keyboard and touch state independently of SDL controller polling.
class HostInputState
{
public:
    static constexpr std::uint32_t AllKeysReleased = 0xFFF;

    struct Snapshot
    {
        std::uint32_t Keys = AllKeysReleased;
        std::uint32_t Hotkeys = 0;
        bool Touching = false;
        std::uint16_t TouchX = 0;
        std::uint16_t TouchY = 0;
    };

    void SetKeys(std::uint32_t keys, std::uint32_t hotkeys, bool pressed)
    {
        std::lock_guard lock(Mutex);
        if (pressed)
        {
            State.Keys &= ~keys;
            State.Hotkeys |= hotkeys;
        }
        else
        {
            State.Keys |= keys;
            State.Hotkeys &= ~hotkeys;
        }
    }

    void ReleaseKeys()
    {
        std::lock_guard lock(Mutex);
        State.Keys = AllKeysReleased;
        State.Hotkeys = 0;
    }

    void Touch(std::uint16_t x, std::uint16_t y)
    {
        std::lock_guard lock(Mutex);
        State.TouchX = x;
        State.TouchY = y;
        State.Touching = true;
    }

    void ReleaseTouch()
    {
        std::lock_guard lock(Mutex);
        State.Touching = false;
    }

    Snapshot Sample()
    {
        std::lock_guard lock(Mutex);
        return State;
    }

private:
    std::mutex Mutex;
    Snapshot State;
};
}

#endif
