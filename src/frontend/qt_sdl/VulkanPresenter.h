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

// See VulkanDeviceView.h
struct VulkanFrameSource;

// See duckstation/window_info.h
struct WindowInfo;

// Draws images into one native window using Vulkan.
//
// This header deliberately exposes no types of Vulkan or the window system.
//
// Threading: calls are not synchronized internally. All presenters sharing a
// Device also share its queue, so calls on any of them must be serialized by the
// caller. That includes anything else using the queue through VulkanDeviceView.h.
// present() may run on a different thread than construction/destruction.
//
// Lifetime: the window must outlive the presenter. The constructor and destructor
// may send messages to the thread owning the window, so that thread must either be
// the caller or keep pumping messages.
//
// The same goes for the display connection on X11 and Wayland, which also has to outlive the
// Device. It's used by all of the functions below, on whichever thread they are called. With
// Wayland, the window is the wl_surface. Toolkits can replace that one when hiding and showing
// a window, which needs a new presenter. Nothing may be presented before the surface was
// configured, and the size has to be a multiple of its buffer scale.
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

        // If set, the contents are copied from this array layer of an image on the GPU, and
        // pixels can be null. The layer has to be opaque, with a width and height of 256x192
        // no matter which scale the image has. If any of that is wrong, or accepts() returns
        // false for the image, pixels is used instead.
        //
        // An opaque layer which has neither makes presenting return Failed, since the window
        // would be missing a screen otherwise. Other layers without pixels are ignored.
        const VulkanFrameSource* source = nullptr;
        uint32_t sourceLayer = 0;
    };

    enum class Result
    {
        // The frame was queued for display. For prepareFrame(), the presenter is ready
        // for the next one.
        Presented,

        // Nothing was shown, but the presenter is still usable: the window is
        // minimized, the previous frame is still in flight, or the swapchain had
        // to be rebuilt. Try again with the next frame.
        Skipped,

        // The device was lost or can't present to this window, or an opaque layer had
        // no contents. Nothing was shown, and valid() returns false from now on. See
        // valid() for how to recover.
        Failed,
    };

    // One window of presentBatch().
    struct BatchItem
    {
        VulkanPresenter* presenter;

        // Same as for present()
        uint32_t width, height;
        const Layer* layers;
        size_t count;

        // Set for every item before presentBatch() returns.
        Result result;
    };

    // device: if null, a new device is created and stored here on success. If the
    // device it holds was lost, it is replaced. Otherwise it is shared.
    // window: only needed during the call. Uses the type and these handles:
    //   Win32    window_handle is the HWND
    //   X11      display_connection is the Xlib Display*, window_handle the XID of the window
    //   Wayland  display_connection is the wl_display*, window_handle the wl_surface*. Only
    //            supported if WAYLAND_ENABLED is defined.
    // Any other type leaves the presenter invalid. So does sharing a device which was created
    // for another type.
    VulkanPresenter(std::shared_ptr<Device>& device, const WindowInfo& window);
    ~VulkanPresenter();

    VulkanPresenter(const VulkanPresenter&) = delete;
    VulkanPresenter& operator=(const VulkanPresenter&) = delete;

    // False if initialization failed, or after anything returned Failed.
    // To recover, destroy this presenter and create a new one, or fall back to
    // another presentation path.
    bool valid() const;

    // Whether this window can display the image. If not, present its contents as pixels.
    //
    // This is false if the image belongs to another device or is too large for this one, but
    // also after there wasn't enough memory for a texture of its size. The frame where that
    // happens is skipped. It only applies to this particular image and not to its successors,
    // so changing the scale or the renderer is enough to try again. It says nothing about the
    // state of the presenter itself, see valid() for that.
    bool accepts(const VulkanFrameSource& source) const;

    // Whether the window doesn't reliably show the last presented frame anymore, because its
    // swapchain was replaced or has to be. If so, don't leave out a frame just because it would
    // look the same.
    bool needsPresent() const;

    // Checks whether the GPU is done with the previous frame, and reclaims what it used.
    // Meant to be called before sampling input, so that this work doesn't delay the frame
    // which depends on it. Never waits, and doesn't display anything.
    //
    // This is optional. If it returns Skipped or isn't called at all, present() checks again.
    // Each window only ever has a single frame in flight.
    Result prepareFrame();

    // Draws the layers in order over a black background, and queues the result for
    // display. width and height are the window's client size in physical pixels.
    // Pixel data is copied before this returns.
    Result present(uint32_t width, uint32_t height, const Layer* layers, size_t count);

    // Like calling present() for each of the items in order. They should all use the same
    // device, and each presenter can only be in here once. All of the pointers have to stay
    // valid until this returns.
    //
    // The first item has priority, so it should be the primary window. Its frame is queued for
    // display before anything is done for the other ones.
    //
    // If the environment variable MELONDS_VULKAN_SERIAL_PRESENT is 0 when the device is created,
    // all windows which are immediately ready are displayed with a single present operation
    // instead. The other ones are handled after that.
    static void presentBatch(BatchItem* items, size_t count);

    // Identifies this window in the latency trace, 0 by default. This is the value of its
    // vk_acquire, vk_submit and vk_present events, and part of the name of its vk_gpu_ns event.
    // A single present operation for several windows is recorded once as vk_present_batch
    // instead, with the number of windows as the value.
    //
    // It's also the value of vk_gpu_source, for frames which were submitted with a copy from
    // Layer::source, and vk_gpu_source_done, once the GPU has finished such a frame. The latter
    // is recorded for the original frame, but only when the next one is prepared or presented.
    // Each vk_gpu_source is followed by a vk_gpu_source_scale, with the scale as the value, and
    // by vk_gpu_copy.window<N>.top or vk_gpu_copy.window<N>.bottom for each copied screen. Its value is
    // width * 1000000 + height of the texture, and the copy always covers all of that.
    //
    // vk_cpu_screen has the window as its value, and is recorded for submitted frames where an
    // opaque layer came from pixels.
    void setTraceWindow(int window);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

#ifdef MELONDS_VULKAN_PROBE
// Only for tests, never define this in a release. Nothing above depends on it, so it's enough to
// rebuild VulkanPresenter.cpp and ScreenPanelVulkan.cpp with it, and relink.
//
// Saves the textures which were copied from GPU images, after drawing the window with them.
// These environment variables select what to save:
//   MELONDS_VULKAN_PROBE         path prefix of the files
//   MELONDS_VULKAN_PROBE_FRAMES  guest frames separated by commas, like 120,121,300
//
// Each window saves each of these frames once, at the first present which is submitted for it.
// If all of them are skipped, there is no file. The names are
//   <prefix>-w<window>-f<guest frame>-<top|bottom>-<width>x<height>.bmp
// and the contents a 54 byte header, followed by BGRA8 pixels from top to bottom, without
// padding. The value of vk_probe_detail in the trace is the number of native pixels which consist
// of more than one color, so it's 0 for an image which was only enlarged. All of this stalls the
// emulation thread, so timings of such a run are meaningless.
//
// This sets the guest frame for all presents after it, from GPU::GetPresentationFrameId().
void SetVulkanProbeFrame(uint64_t guestFrame);
#endif

#endif // VULKANPRESENTER_H
