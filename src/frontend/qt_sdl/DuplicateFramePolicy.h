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

#ifndef MELONDS_DUPLICATEFRAMEPOLICY_H
#define MELONDS_DUPLICATEFRAMEPOLICY_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

namespace melonDS
{

// Identifies the contents of one physical DS screen. Equal versions guarantee equal
// pixels, but different ones may turn out to look the same. Values are never reused
// within the process, so replacing a renderer or console can't cause a false match.
// Zero is not a version.
using ContentVersion = std::uint64_t;

inline ContentVersion NextContentVersion() noexcept
{
    static std::atomic<ContentVersion> last {0};
    return last.fetch_add(1, std::memory_order_relaxed) + 1;
}

// Decides which completed guest frames are worth displaying, so that the presents are
// evenly spaced for a game which renders its 3D scene at a fraction of the refresh rate.
// Driver frame generation interpolates between presents, and a repeated scene in between
// makes it alternate between standing still and moving twice as fast.
//
// This only ever suppresses a present. It has no influence on emulation, and never keeps
// a frame for later. A suppressed update is part of the next frame which is displayed.
//
//  - Nothing visible has changed since the last present: skip, up to MaxDuplicates times
//    in a row. The occasional repeat keeps host overlays and variable refresh alive.
//  - A visible screen with the live 3D layer has changed: present.
//  - Only the other screen has changed: hold it for a single frame if the next one brings
//    a new 3D scene, so that both are displayed together. Otherwise present. If that scene
//    then didn't change the picture, stop holding until the 3D screen changes again, since
//    a fluent 2D animation next to it would lose every other frame.
class DuplicateFramePolicy
{
public:
    static constexpr unsigned MaxDuplicates = 3;

    enum class Decision
    {
        Present,
        Duplicate, // Looks the same as what is already displayed
        Deferred,  // Will be displayed together with the next 3D scene
    };

    // Screens are indexed and masked with 0 for the top and 1 for the bottom one.
    struct Frame
    {
        std::uint64_t window = 0;     // Revision of the layout, size and overlays
        ContentVersion screens[2] {}; // Only used for visible ones, zero if unknown
        unsigned visible = 0;
        unsigned live3D = 0;          // Screens which show the live 3D layer
        bool sceneFollows = false;    // The next frame shows a newly rendered 3D scene
        bool force = false;           // The window needs an image, no matter which one
    };

    // Once per completed frame. If the result is Present, call Finish() with the outcome.
    Decision Consider(const Frame& frame) noexcept
    {
        Pending.reset();
        Changed = frame.visible;
        if (Shown && Shown->window == frame.window && !frame.force)
        {
            Changed = 0;
            for (unsigned i = 0; i < 2; ++i)
            {
                const auto version = frame.screens[i];
                if ((frame.visible & (1u << i)) && (!version || version != Shown->screens[i]))
                    Changed |= 1u << i;
            }

            const unsigned primary = frame.visible & frame.live3D;
            if (Changed & primary)
                SceneChanges = true;
            else if (Held)
                SceneChanges = false;

            if (!Changed)
            {
                Held = false;
                if (Duplicates < MaxDuplicates)
                {
                    ++Duplicates;
                    return Decision::Duplicate;
                }
            }
            else if (primary && !(Changed & primary) && frame.sceneFollows && SceneChanges && !Held)
            {
                Held = true;
                return Decision::Deferred;
            }
        }
        Pending = frame;
        return Decision::Present;
    }

    // After every present, including those which Consider() wasn't asked about. Only a frame
    // which was really queued for display counts. If its contents are unknown, the next one
    // is always presented.
    void Finish(bool presented) noexcept
    {
        if (presented)
        {
            Shown = Pending;
            Duplicates = 0;
            Held = false;
        }
        Pending.reset();
    }

    // Visible screens which differed in the last call of Consider(), for tracing.
    unsigned ChangedScreens() const noexcept { return Changed; }

private:
    std::optional<Frame> Shown, Pending;
    unsigned Duplicates = 0;
    unsigned Changed = 0;
    bool Held = false;
    bool SceneChanges = true; // The last announced scene really looked different
};

// Versions for screens which are available as pixels, by comparing them with a copy.
class PixelVersions
{
public:
    ContentVersion Update(unsigned screen, const void* pixels, std::size_t bytes)
    {
        auto& plane = Planes[screen];
        const auto* source = static_cast<const unsigned char*>(pixels);
        if (plane.seen.size() != bytes || std::memcmp(plane.seen.data(), source, bytes) != 0)
        {
            plane.seen.assign(source, source + bytes);
            plane.version = NextContentVersion();
        }
        return plane.version;
    }

private:
    struct
    {
        std::vector<unsigned char> seen;
        ContentVersion version = 0;
    } Planes[2];
};

}

#endif // MELONDS_DUPLICATEFRAMEPOLICY_H
