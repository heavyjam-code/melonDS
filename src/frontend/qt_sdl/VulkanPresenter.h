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

#ifndef VULKANPRESENTER_H
#define VULKANPRESENTER_H

#include <cstddef>
#include <cstdint>
#include <memory>

// Draws CPU-side images into one native window using Vulkan.
//
// This header deliberately exposes no Vulkan or Win32 types.
//
// Threading: calls are not synchronized internally. All presenters sharing a
// Device also share its queue, so calls on any of them must be serialized by the
// caller. present() may run on a different thread than construction/destruction.
//
// Lifetime: the window must outlive the presenter. The constructor and destructor
// may send messages to the thread owning the window, so that thread must either be
// the caller or keep pumping messages.
class VulkanPresenter
{
public:
    // Instance, logical device and pipelines, shared between windows.
    struct Device;

    struct Layer
    {
        // Tightly packed (stride == width * 4) straight-alpha BGRA8, as in
        // QImage::Format_ARGB32. Only read during present().
        const void* pixels;
        uint32_t width, height;

        // Maps source pixel coordinates to physical output pixels, y down:
        //   x' = x*m[0] + y*m[2] + m[4]
        //   y' = x*m[1] + y*m[3] + m[5]
        float transform[6];

        // Bilinear filtering if set, nearest neighbor otherwise.
        bool linear;

        // Ignore the alpha channel. Set this for the DS screens.
        bool opaque;
    };

    enum class Result
    {
        // The frame was queued for display.
        Presented,

        // Nothing was shown, but the presenter is still usable: the window is
        // minimized, the previous frames are still in flight, or the swapchain
        // had to be rebuilt. Try again with the next frame.
        Skipped,

        // The device was lost or can't present to this window. valid() returns
        // false from now on. See valid() for how to recover.
        Failed,
    };

    // hwnd: native window handle (HWND).
    // device: if null, a new device is created and stored here on success. If the
    // device it holds was lost, it is replaced. Otherwise it is shared.
    explicit VulkanPresenter(std::shared_ptr<Device>& device, void* hwnd);
    ~VulkanPresenter();

    VulkanPresenter(const VulkanPresenter&) = delete;
    VulkanPresenter& operator=(const VulkanPresenter&) = delete;

    // False if initialization failed, or after present() returned Failed.
    // To recover, destroy this presenter and create a new one, or fall back to
    // another presentation path.
    bool valid() const;

    // Draws the layers in order over a black background, and queues the result for
    // display. width and height are the window's client size in physical pixels.
    // Pixel data is copied before this returns.
    Result present(uint32_t width, uint32_t height, const Layer* layers, size_t count);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

#endif // VULKANPRESENTER_H
