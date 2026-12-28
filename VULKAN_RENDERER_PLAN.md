# Low-latency Vulkan renderer for melonDS

The desktop frontend offers Vulkan presentation on Windows and Linux, with
host timing instrumentation and opt-in scheduling, 2D and compute 3D experiments.
Vulkan compute 3D supports internal resolutions up to 2048 × 1536 per screen.
Physical latency and normal desktop gameplay remain release checks.

**Goal:** Minimize the time from a physical button press to the first visible
response on a fixed-refresh display. Tearing is acceptable. Preserve normal
emulation speed, guest-visible GPU behavior, audio continuity and input semantics.

Use the software renderer with Vulkan presentation to isolate presentation
costs. Early presentation attempts to show both completed screens at guest
VBlank, before the next frame's 3D workload enters the GPU queue.

## Try the Vulkan backend

1. Build with `-DENABLE_VULKAN=ON` and a shader compiler that targets
   Vulkan 1.3. The presenter loads `libvulkan.so.1` on Linux and
   `vulkan-1.dll` on Windows at runtime.
   [Linux build instructions](BUILD.md#experimental-vulkan-display-on-linux) ·
   [Windows build instructions](BUILD.md#experimental-vulkan-display)
2. In **Config → Video settings**, choose **Software** as the renderer and
   **Vulkan (experimental)** as the display backend. Existing settings retain
   their display backend by default.
3. For high-resolution 3D, open **Vulkan experiments**, enable **Vulkan 2D**
   and **Vulkan compute 3D**, then select **Internal 3D resolution**.
   Early presentation and frame pacing are independent of resolution.
4. To request the installed `VK_LAYER_KHRONOS_validation` layer, set
   `MELONDS_VULKAN_VALIDATION=1` before launching melonDS. Launch with
   synchronization validation from an X11 or XWayland session on Linux.

   ```bash
   MELONDS_VULKAN_VALIDATION=1 VK_LAYER_VALIDATE_SYNC=1 QT_QPA_PLATFORM=xcb \
     ./build-vulkan/melonDS
   ```

   For native Wayland, use `QT_QPA_PLATFORM=wayland` in a Wayland session
   with a Wayland-enabled build. In PowerShell, set
   `$env:MELONDS_VULKAN_VALIDATION = "1"`. The Windows verification runs used
   `$env:VK_LOADER_LAYERS_DISABLE = "~implicit~"` to disable implicit overlays.
5. For a short timing capture, set `MELONDS_LATENCY_TRACE` to an absolute CSV
   path before launching melonDS. In PowerShell, use
   `$env:MELONDS_LATENCY_TRACE = "C:\traces\melonDS.csv"` with an existing
   destination directory. Run the test and close melonDS normally to write the
   buffered trace. From the repository root, run
   `python tools/latency-trace.py "C:\traces\melonDS.csv"` to see event counts,
   dropped records and median, p95 and p99 timings for paired events.
   The analyzer lists frame 0 events separately and excludes them from
   frame totals and timing samples. It uses the window IDs from
   `vk.presented`, `vk.skipped` and `vk.failed` to report Vulkan timings
   per window.

With the experiments off, the Vulkan presenter uploads CPU-rendered screen
pixels at the normal end of the emulated frame. Each presenting window has
one submission slot, and the windows of an emulation instance share a queue.
The presenter calls the primary window first by default. Set
`MELONDS_VULKAN_SERIAL_PRESENT=0` to try combined multi-window presents.
Enable the five options individually in **Vulkan experiments**.
All default to off.

| Control | What it changes |
| --- | --- |
| **Early presentation** | Attempts to present a completed screen pair at guest VBlank. If the pair or presenter is unavailable, the normal frame boundary remains available. Repeated stalls can disable early attempts during the run. |
| **Frame pacing** | Adds deadline-based timing when the frame limiter is active on the Vulkan path. |
| **Skip duplicate frame display** | Opt-in setting (`Screen.VulkanSkipDuplicateFrames`, default off) available whenever the Vulkan display backend is active, intended for 30 FPS games with driver frame generation. Skips repeated host presentations without slowing emulation, prioritizing updates on the gameplay screen while allowing the other screen to wait at most one emulated frame. |
| **Vulkan 2D** | Uses GPU compute for native-resolution DS 2D graphics and initially keeps software 3D. The renderer retains a CPU-visible frame and capture path. |
| **Vulkan compute 3D** | Requires Vulkan 2D. Renders 3D into a GPU buffer at the selected scale and keeps a native image for capture and CPU reads. |

### Internal 3D resolution

The default is **1×**. Higher settings retain fractional vertex positions
and render more 3D samples per DS pixel. The compositor combines those
samples with native 2D layers, so a larger window can show finer 3D edges
while sprites and backgrounds keep their original pixel grid. Window layout,
touch coordinates and the OpenGL resolution setting are independent.

| Scale | GPU display image per screen | Initial 3D buffers, approximately | Both screen layers |
| --- | --- | ---: | ---: |
| 1× | 256 × 192 | 53 MiB | 0.375 MiB |
| 2× | 512 × 384 | 125 MiB | 1.5 MiB |
| 4× | 1024 × 768 | 261 MiB | 6 MiB |
| 8× | 2048 × 1536 | 796 MiB | 24 MiB |

These are calculated sizes with capacity for 16 full-screen layers of tile
work. The 3D figures include host-visible and device-local buffers. Budget
separately for span growth, texture images and uploads, the 2D renderer,
presentation textures per window, swapchains and driver overhead. A higher
scale increases GPU work and may make it harder to sustain emulation speed.

The setting is saved in `3D.Vulkan.ScaleFactor`. For a temporary override,
set `$env:MELONDS_VULKAN_3D_SCALE = "8"` before launch. Only `1`, `2`, `4` and
`8` override the saved setting. Remove the override with
`Remove-Item Env:MELONDS_VULKAN_3D_SCALE` in that PowerShell session.

If the requested compute or screen resources cannot be initialized, the
renderer retries lower scales in order, down to 1×. When compute 3D starts
at a lower scale, an on-screen alert and the log show both the requested
and active scales. The trace records the active scale in
`video.renderer.vulkan_scale_fallback`. A compute failure at 1× can leave
Vulkan 2D running with software 3D. A failed scene at runtime is replayed
in software. A window that cannot use the GPU image can show native CPU
pixels. These fallbacks leave the saved preference intact.

Check the window log for the actual GPU image dimensions. In a latency trace,
`vk3d.scale` reports a successful compute initialization and
`vk_gpu_source_scale` records the image scale submitted for presentation.
The `vk_gpu_copy.windowN.top` and `vk_gpu_copy.windowN.bottom` events identify
the screen copied for window N. Each value encodes the texture width
multiplied by 1,000,000 plus its height. At 8× this is `2048001536`.
A `vk_cpu_screen` event indicates a window used CPU screen pixels.

DS display capture still writes native 16-bit VRAM. Resolving more 3D
samples into one native pixel can change edge colors and alpha, including
in captures that a game later reads as textures. Use 1× for exact comparisons
with software rendering.

### Reproducing checks

Test X11 and native Wayland separately with the validation layer enabled.
Run the [pattern ROM](tools/latency-test/README.md#latency-test-rom) with
software rendering and Vulkan display. Check both screens during resize,
fullscreen entry and exit, and with a second window open. On native Wayland,
also check the following.

- Enter fullscreen with the configured **Toggle fullscreen** hotkey. Press
  **F10** to reveal the menu bar, then use **Config → Video settings** to
  switch the display backend to **Native** and back to **Vulkan (experimental)**.
  Disable FPS title updates if your setup supports it. Press DS **A** and
  confirm both screens respond while still fullscreen, without resizing or
  moving the window.
- Clear **Pause emulation when window is not in focus** in
  **Config → Interface settings**. While the ROM runs, use the desktop's
  hide and restore controls, where available, to hide and show the main window
  several times. Verify both screens return and respond to DS **A** after each
  restore, then check that the window closes normally.

Review the log for validation errors and for an unexpected native fallback.
[Linux verification results](#linux-verification)

For a deterministic response on both screens, run the pattern ROM and press
DS A. For pixel and capture comparisons, record fresh, matched runs of the
2D and 3D regression scenes with `MELONDS_FRAME_HASHES=1` and change one
experiment per comparison. The trace checker compares screen and capture
hashes and can check early presentation ordering. Hashing adds CPU work, so
use separate traces for timing. The recorder drops new events after the
in-memory buffer fills. [Test ROMs and trace checker](tools/latency-test/README.md)

For the Linux offscreen suite, use the [Linux test commands](tools/vulkan-2d-test/README.md#linux).
For the offscreen renderer checks in MSYS2 MinGW, use the Vulkan build
environment above and add the loader import library and validation layers.

```bash
pacman -S "${MINGW_PACKAGE_PREFIX}-vulkan-loader" "${MINGW_PACKAGE_PREFIX}-vulkan-validation-layers"
cmake -S . -B build-vulkan -DENABLE_VULKAN=ON -DENABLE_VULKAN_2D_TESTS=ON
cmake --build build-vulkan --target vulkan-2d-test
```

The test runs without a swapchain and reports whether validation was active.
Use the harness instructions to enable synchronization validation and check
the exit status. For an additional check of shader memory accesses, set
`$env:VK_LAYER_SYNCVAL_SHADER_ACCESSES_HEURISTIC = "1"` alongside
`$env:VK_LAYER_VALIDATE_SYNC = "1"` before running the test.
[Offscreen renderer checks](tools/vulkan-2d-test/README.md)

## High-resolution renderer verification

Release source `b77b0e00` passed Windows MinGW Qt 6 builds with Vulkan enabled
and disabled. All 37 SPIR-V modules passed `spirv-val --target-env vulkan1.3`.
CPU checks covered frame progress, layout and touch, 3D setup and scheduling.
The production executable started successfully and had no load-time import
of `vulkan-1.dll`. ROM playback and texture readbacks used separate test
relinks on a non-input Windows desktop with dummy audio, an RTX 5080 and
driver 621.47. Synchronization validation with the shader-access heuristic
reported **zero Vulkan validation errors** in the offscreen suite and eight
frontend runs covering 1,269 guest frames.

- The offscreen suite read back both screen layers at 1×, 2×, 4× and 8×.
  At 8×, fractional vertex motion changed 13,406 samples on the second LCD.
  Native 3D capture correctly resolved 345 partially covered pixels.
- The 8× stress scene dispatched 98,304 tile work items. Its measured peak
  of **835,245,728 bytes** covers 3D buffers, including host-visible staging.
  Total GPU memory use was outside the scope of this measurement.
- The live settings test switched from 8× to 2×. **Cancel** restored 8×,
  then **Accept** saved 4×. OpenGL stayed at 3×. A separate forced 4×
  limit triggered one warning, delivered all 46 measured submissions at
  4× and preserved the saved 8× setting. Injected failures also exercised
  native initialization retry and software scene replay.
- With both screens visible at 8×, the traces recorded one `.top` and one
  `.bottom` GPU texture copy at 2048 × 1536 per presented frame. Screen
  and capture hashes matched for 40 frames of the generated 3D scene with
  early versus normal presentation and 48 frames of the generated 2D
  scene with Vulkan versus software rendering.

### Comparison with OpenGL Compute

At 8×, all 88,080,384 pixel samples matched after reducing each RGB channel
to its upper six bits. This comparison covered both screens at guest frames
60, 120, 180, 240, 300, 360 and 420 in two commercial boot sequences. Only
one sequence showed 3D detail, at frames 360 and 420. The other showed
2D boot screens throughout. Gameplay parity remains unverified.

The generated 3D scene differed from OpenGL in the inset that replays a
previous capture. Vulkan matched all 1,376,256 inset samples independently
decoded from guest RGB5551 capture banks B and C. In the generated 2D scene,
OpenGL differed from Vulkan and software by at most one 6-bit level per channel.

### Host timing at 8×

The limiter targeted 59.8261 fps in a 512 × 768 window on the non-input
desktop. Vulkan used `IMMEDIATE`. Caches were warm, with validation and
readbacks disabled. The generated 3D scene ran in the order normal, early,
legacy, legacy, early, normal. Normal and early used deadline pacing.
Legacy kept early presentation and used the previous limiter.

| Scene and guest frames | Path | Guest fps | p95 absolute frame interval error (ms) |
| --- | --- | ---: | ---: |
| Generated 3D, 61–300 | Vulkan normal | 59.8259 / 59.8332 | 0.446 / 0.426 |
| Generated 3D, 61–300 | Vulkan early | 59.8291 / 59.8246 | 0.427 / 0.418 |
| Generated 3D, 61–300 | Vulkan legacy | 59.8346 / 59.8337 | 1.189 / 1.285 |
| Commercial 3D, 361–600 | Vulkan early | 59.82645 | 0.4457 |
| Commercial 3D, 361–600 | OpenGL Compute | 59.83663 | 1.2356 |

Early presentation reduced the paired median time from line 192 to the
present call's return by 0.116 and 0.091 ms versus normal presentation.
The commercial Vulkan run had a p95 frame interval of 17.128 ms, with all
240 frames presented early. Across seven Vulkan ranges, all 1,680 frames
had compute submissions and GPU image completions, with 3,360 full-size
screen copies. All 1,200 eligible early presents preceded line 215. There
were no skips, fallbacks, duplicate presents, dropped trace events or failures.

These host timings measure cadence with the limiter on. Unrestricted
throughput and input-to-photon latency remain unmeasured. The dummy audio
driver reported underruns, so real audio continuity remains unverified.

### Reproducing the test-only texture readback

1. Run `ninja -C build-vulkan -t commands melonDS` for the release build.
   From that build directory, repeat the compile commands for
   `VulkanPresenter.cpp` and `ScreenPanelVulkan.cpp` with
   `-DMELONDS_VULKAN_PROBE` and separate object and dependency files.
   Repeat the link command with those two replacement objects and a separate
   executable name. Leave the production build flags unchanged.
2. Before launching the test executable, set both variables in PowerShell.
   Use an existing output directory and guest frame IDs from the value of
   the `vk.frame` trace event.

   ```powershell
   $env:MELONDS_VULKAN_PROBE = "C:\traces\shot"
   $env:MELONDS_VULKAN_PROBE_FRAMES = "120,121,300"
   ```

3. Show both screens and close normally to flush pending readbacks. Expect
   one top-down BGRA8 BMP per visible screen and selected GPU-presented
   frame, such as `shot-w0-f120-top-2048x1536.bmp`. The probe samples the
   presenter's textures before layout, filtering and OSD. Check for missing
   frames and keep these readbacks disabled in timing runs.

## Linux verification

On Linux Mint 22.3, the offscreen suite passed on AMD Radeon 890M (RADV) and
Mesa lavapipe with Khronos validation enabled and zero Vulkan validation
errors. Both runs passed the native 3D fixtures, matched 1,179,648 pixels
for each 3D renderer, and checked both screen layers at 1×, 2×, 4× and 8×.

The Qt 6.4.2 Release build passed two full runs of the 17-case frontend
suite in isolated Xvfb, XWayland and native Weston sessions. The suite
covered visible controls, resize and HiDPI, two windows, live backend
changes, hide and show, and native display fallback with the Vulkan loader
or driver unavailable. Six focused Wayland fullscreen checks passed, as did
rapid hide/show with a 400 ms presentation delay and settled hide/show with
a 3,500 ms delay. Both delayed cases restored visibility and closed normally.
Two timing settings passed synthetic checks, including duplicate-frame
skipping. X11 hardware presentation was tested through XWayland.
Physical-screen and latency checks remain open on Linux.

## Earlier native and 2× supersampling results

The results below predate the high-resolution display path. The earlier 2×
mode resolved 3D to 256 × 192 before display composition. Its timings,
shader counts and pixel comparisons apply to that earlier implementation.

- Win32 MinGW Qt 6 release builds passed with `ENABLE_VULKAN` on and off.
  All 36 SPIR-V modules in the scheduling and native-renderer build passed
  `spirv-val --target-env vulkan1.3`. The Vulkan-enabled executable has no
  load-time import of `vulkan-1.dll`.
- The 14-run suite used a non-input desktop and dummy audio. Vulkan runs on
  an NVIDIA RTX 5080 with driver 621.47 selected `IMMEDIATE` and recorded zero
  Khronos validation errors. The two-window test recorded 263 successful
  presents per window, including 256 combined calls, and five resizes per
  window. It used `VK_KHR_swapchain_maintenance1` present fences for resource
  retirement. With the driver hidden, native presentation with software
  rendering ran for 216 guest frames.
- A separate test-only Qt relink passed live switching between native,
  Vulkan and OpenGL, both experimental renderer levels, dialog Cancel,
  frame step, save and load, and reset.
- The real-core offscreen suite matched 1,179,648 native 2D pixels with
  each 3D renderer, software and Vulkan. All four capture sizes reused the
  GPU mirror and correctly rejected it after a one-byte change. All 33
  native 3D cases matched software, with zero Vulkan validation errors.
  An earlier presenter-only check matched rotations and screen orders,
  with linear filtering and alpha within one RGB level.
- A seven-frame offscreen test alternated live 3D between the two screens
  and replayed earlier captures through background and sprite paths.
  All 688,128 screen pixels and both mapped capture banks matched software
  despite a mid-frame CPU edit. Six replays also matched independent RGB555
  references. Synchronization validation reported zero errors.
- A standalone touch-coordinate test passed 400 logical layouts at five
  device pixel ratios from 1× to 2×, including rotation, screen swap,
  asymmetric aspect, gaps, clamping and hybrid drag pane lock. It covered
  shared inverse mapping and Vulkan projection math. Qt event delivery,
  hardware touch and live monitor DPI transitions remain open.
- Offscreen 2× 3D checks verified scaling and native resolve on solid,
  scrolled and diagonal-edge scenes, and verified the 1× retry under a
  simulated allocation limit.

The trace checker matched both screen hashes against software rendering
with Vulkan presentation at the normal frame boundary. Comparisons skipped
the first eight guest frames. The 2D and 3D scenes also matched active
capture data for every compared frame. The pattern ROM exercises screens
without display capture.

| ROM | Early + pacing, software | Early + pacing, Vulkan 2D | Early + pacing, Vulkan 2D and compute 3D |
| --- | ---: | ---: | ---: |
| 2D regression | 188 | 181 | 134 |
| 3D regression | 186 | 183 | 182 |
| Pattern | 187 | 185 | 181 |

A test-only OpenGL Compute comparison normalized the different 6-bit color
conversions before hashing. Both screens matched full Vulkan on 182/182
compared 3D scene frames and on 181/181 pattern frames. Engine A in the 2D
scene still differed from both software and Vulkan.

Later isolated GPU image handoff runs matched screen and capture hashes on
181 and 178 frames of the 2D and 3D scenes with full Vulkan at the normal
boundary, 184 and 183 with early Vulkan 2D, and 179 and 129 with early
Vulkan 2D and compute 3D. The pattern ROM matched for 175 frames with both
Vulkan renderers. The runs reported zero validation errors. A separate 2×
smoke run confirmed scale 2 and 128 GPU-image submissions. A two-window
image-handoff stress run recorded 255 combined presents, five resizes per
window and a clean exit. A warm-cache rerun loaded 913,595 bytes of application
pipeline cache and matched all 129 compared screen and capture hashes from
the cold run.

The final release candidate matched 173 3D scene frames with their active
capture hashes, including 172 early presents before line 215. The serial
default issued zero combined calls, and the batch opt-in issued 250. Both
windows resized five times, with zero duplicate or early presents on shared
frames. A commercial DS ROM ran for 149 guest frames on full Vulkan with
148 GPU source completions. The test-only settings fixture passed again
against the final objects. A separate test-only readback matched both
presenter textures to the CPU reference on all 119 inspected 2D frames
and all 136 inspected 3D frames. Validation reported zero errors.

### Host timing

Matched runs used Windows 10.0.26300 on a non-input desktop, an RTX 5080 with
NVIDIA 621.47, `IMMEDIATE`, and guest frames 61–300 at the Accurate setting.
Validation and implicit layers were disabled. The two-window cases used a
512 × 768 primary and a 768 × 1536 secondary.

- Across three counterbalanced two-window run pairs, the paired median increases
  from guest-frame start to primary present-call return with batching were
  4.357, 4.202 and 4.052 ms (236, 240 and 240 pairs). For the last window
  the paired medians were +0.181, +0.031 and −0.131 ms.
- Deadline pacing reduced p95 absolute guest cadence error from 0.880 to
  0.416 ms, 0.831 to 0.430 ms, and 0.812 to 0.390 ms (239 intervals per run).
- Early presentation changed the interval from guest line 192 to present-call
  return by paired medians of −0.048, −0.037 and −0.045 ms (236, 240 and 240 pairs).
- In the matched preset comparison, measured guest cadence was 59.8243 fps
  with Accurate and 60.0037 fps with Clean (239 intervals each).

In a later 3D scene test with early presentation and deadline pacing, the
GPU image handoff reduced the line-192-to-present-return interval by paired
medians of 0.216 and 0.259 ms against a test-only CPU-copy relink. Each
opposite-order round had 240 matched frames. The Vulkan 2D host wait moved
before the early attempt, with medians of about 0.003–0.004 ms on the GPU
image path.

These are host and API timings. The dummy audio driver reported underruns
in control and treatment runs, so audio continuity remains unverified.
Active-desktop timing, fullscreen, real touch input, and physical
input-to-photon measurements remain release checks. [Matched host benchmark setup](tools/latency-test/README.md#matched-host-benchmarks)

### Driver capabilities

A headless probe on the same Windows build and RTX 5080 reported swapchain
maintenance, KHR present IDs and waits (including `VK_KHR_present_id2` and
`VK_KHR_present_wait2`), `VK_EXT_present_timing` and `VK_NV_low_latency2`.
It also found KHR calibrated timestamps with the Windows performance
counter domain and Win32 external memory and semaphore support. AMD Anti-Lag
was unavailable. Vendor latency features remain off by default. Physical
benefit remains unmeasured.

An out-of-tree test relink retired all 12 swapchains in each dual-window
resize run with maintenance enabled or disabled. The retirement backlog
peaked at one. Validation runs reported zero errors.

In two counterbalanced, validation-off repetitions of 240 guest frames
each, zero-timeout present polling cost 1.318 and 1.216 ms per frame at
the median (2.006 ms p95 in both), with completion bounded only to about
0–15.9 ms. NVIDIA marker reports put median render-submit-to-GPU-end time
at 17.110 and 17.091 ms with low-latency mode off, and 17.137 and
17.124 ms with it on and driver sleep omitted. The isolated runs showed
no improvement from that setting. These probes changed no production
defaults.

## End-of-frame baseline

In [EmuThread::run](src/frontend/qt_sdl/EmuThread.cpp#L148), the frontend polls
input, applies keys and touch, calls `RunFrame()`, checks pending saves and
calls `drawScreen()`. Audio synchronization and the frame limiter already run
[after drawing](src/frontend/qt_sdl/EmuThread.cpp#L467), before the next input
sample. Measure those waits and keep them on that side of the input boundary.

| Normal guest frame | Current behavior | Implication for the presenter |
| --- | --- | --- |
| Lines 0–191 | [Software rendering](src/GPU_Soft.cpp#L95) produces both screen rows. Accelerated rendering can batch unchanged ranges. | The final software row is available at the end of line 191. |
| Line 192, VBlank | [GPU::StartScanline](src/GPU.cpp#L1369) handles interrupts, DMA, 3D state and the renderer's VBlank hook. [GLRenderer::VBlank](src/GPU_OpenGL.cpp#L616) records the last screen draws and capture work. | Both screens can be handed off after the final draw is recorded, with a GPU dependency for completion. |
| Line 215, HBlank | [GPU::StartHBlank](src/GPU.cpp#L1280) starts the 3D scene for the next visible frame. | The current GL path issues this work before asking the host to display the current image. |
| End of line 262 | [GPU::FinishFrame](src/GPU.cpp#L1329) swaps internal buffers. The frontend later [draws the screens](src/frontend/qt_sdl/EmuThread.cpp#L406). | The early image handoff preserves this internal swap. |

The existing [software](src/GPU_Soft.cpp#L449) and
[OpenGL](src/GPU_OpenGL.cpp#L918) framebuffer getters select the previous buffer
until the internal swap. Calling the existing getter at line 192 would display
an old frame. Guest scanlines also do not predict elapsed host milliseconds.
Measure the time saved by changing submission order.

## Architecture and planned work

### Backend and window ownership

- Make Vulkan an optional build and runtime choice. Start with Vulkan 1.3,
  checking the required features, formats, presentation support and
  `VK_KHR_swapchain`. Preserve software and OpenGL when Vulkan is unavailable.
- Separate the renderer choice from the presenter choice. Support software
  pixels with native, GL or Vulkan presentation, and Vulkan-rendered images
  with Vulkan presentation. Keep existing GL textures on the GL path.
- Replace the implicit `void**` handoff at the new boundary with a typed frame
  view. Include the frame ID, both planes or image layers, extent, format,
  version, ownership and completion information. Pin the last displayed
  version for pause, resize and repaint.
- Use one Vulkan device per emulation instance initially, with a surface and
  swapchain per window. The GUI thread owns window lifetime. The emulation
  thread owns submission and presentation on a single graphics/compute queue.
  Avoid another thread queue between emulation and display.
- Use native window handles for Vulkan surfaces. Windows uses
  `vkCreateWin32SurfaceKHR`. On Linux, Qt `xcb` uses `vkCreateXlibSurfaceKHR`
  and native Qt Wayland uses `vkCreateWaylandSurfaceKHR` when enabled.
  Compare the existing child-window arrangement with a monitor-sized top-level
  borderless surface. Draw the OSD and splash inside the presented image.
- Replace synchronous GUI waits in Vulkan lifecycle paths with requests and
  acknowledgments. Keep the window alive and the GUI message loop running until
  the renderer releases its surface. Windows Vulkan calls can send synchronous
  messages to the owning thread. Exercise [window creation and teardown](src/frontend/qt_sdl/Window.cpp#L869)
  and [video setting changes](src/frontend/qt_sdl/Window.cpp#L2380) explicitly.

### Pacing, presentation and synchronization

1. Pace to an absolute deadline using the selected emulation rate and actual
   guest line count. On Windows, evaluate a [high-resolution waitable timer](https://learn.microsoft.com/windows/win32/api/synchapi/nf-synchapi-createwaitabletimerexw)
   against the existing millisecond delay. Keep a fallback for unsupported
   systems. Preserve fast-forward, slow motion and audio synchronization.
2. Admit one host display frame at a time. Before sampling input, reclaim the
   previous display slot and any required upload resources. Allow independent
   3D work to continue. Avoid device-wide and queue-wide idle waits in the
   gameplay loop.
3. Poll controllers and take a coherent keyboard and touch snapshot as late
   as possible before the existing guest input update. Preserve hotkey edges,
   keypad interrupts, sleep wakeup and the normal savestate boundary.
4. Render into offscreen images. Acquire a swapchain image without a long wait
   in the guest loop. If the early attempt cannot proceed, retry at the normal
   boundary. Skip stale host display work under sustained backpressure while
   continuing guest execution. A secondary window must not pace the primary.
5. Request `VK_PRESENT_MODE_IMMEDIATE_KHR`, then try `MAILBOX` and finally
   `FIFO` where supported. Start with the surface minimum image count plus
   one, clamped to any nonzero maximum. Bound queued work separately from the
   image count. Log the actual mode, GPU, driver and surface configuration.

Use timeline semaphore values to retire internal work. Track upload slices,
command buffers, descriptors and image versions through their last use.
Use binary acquire semaphores per reusable frame slot and render-finished
semaphores per swapchain image. A graphics submission fence alone cannot
prove that presentation has released its semaphore. Reuse it after safe
reacquisition or a supported present fence. Handle resize, zero extent,
out-of-date surfaces, device loss and teardown without abandoning an acquired
image or recycling live resources.

See the [Vulkan presentation specification](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html)
and [Khronos semaphore reuse guide](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html).

### Early presentation experiment

End-of-frame presentation remains the reference mode. The optional early
notification follows the line-192 renderer flush. Guest interrupts, DMA,
geometry latching, capture and the single internal swap keep their order.

| Work | Inputs and ordering |
| --- | --- |
| `G2D(N)` | Composite the two screens using the correct version of `G3D(N)`, per-line state and required capture dependencies. |
| `DISPLAY(N)` | Sample the sealed screen image, apply layout and OSD, then submit and request presentation before issuing next-frame 3D. |
| `G3D(N+1)` | At line 215, use the latched scene and texture state. Wait on any capture data it consumes and protect earlier readers of shared images. |

Use explicit execution and memory dependencies for real hazards. Submissions
on one queue can overlap. Check GPU timestamps for contention between display
and next-frame compute. Test a GPU-side ordering dependency if overlap delays
display. Avoid a CPU wait for the whole scene.

Only issue an early present for a complete, immutable pair of screens. Track
the frame ID and whether it has already been presented. A skipped or repeated
VBlank, `VCOUNT` override, aborted frame, sleep or wake transition must never
cause a duplicate swap or expose an incomplete image. Use the normal path
when eligibility is uncertain. Preserve repaint during pause and shader setup.
If presentation blocks inside guest execution and disrupts audio or pacing,
disable the early path for that configuration.

### Rendering and capture

**2D.** The [compositor](src/frontend/qt_sdl/Vulkan2D.comp) evaluates native
DS layers and their priorities per scanline. Where 3D can affect the visible
result, it combines each high-resolution 3D sample with the appropriate 2D
layers, including window, blending and brightness effects. It stores both
screens in a two-layer GPU image at the actual scale. In parallel, it composes
native pixels using the 3D resolve for CPU consumers and capture mirroring.

**3D.** [Vulkan compute](src/frontend/qt_sdl/Vulkan3D.cpp) uses the
[GL Compute algorithm](src/GPU3D_Compute.cpp#L633), its
[shader variants](src/GPU3D_Compute_shaders.h) and the shared
[texture cache](src/GPU3D_Texcache.h). At 1×, span setup uses the DS integer
viewport coordinates. At higher scales it uses the core's four fractional
bits, including when two vertices on the same native row separate. Binning,
indirect rasterization, depth, translucent ordering, shadows, edge marking
and fog all run at the selected resolution. The final pass writes packed
6-bit RGB and 5-bit alpha into a device-local buffer. A separate compute
pass resolves each sample block into the native 256 × 192 image using
alpha-weighted color. At 1× the final pass writes the native buffer directly.
Both descriptors stay stable across repeated scenes and resets.

**Shaders and limits.** SPIR-V is compiled at build time. Pipeline creation
specializes the scale and tile capacity. The GPU renderers require a shared
graphics and compute queue and Vulkan 1.3 maintenance4 support. Compute 3D
needs 12 storage buffers, five combined image samplers and one uniform buffer
in its descriptor set.
The renderer checks the storage range, maximum buffer size and allocation
size. It can reduce tile capacity on a device with a smaller storage range.
The GPU records the uncapped count, and the CPU rejects an overflow before
any consumer sees an incomplete scene. Large span and raster dispatches
use multiple dimensions to stay within workgroup count limits. Between
consecutive raster variants, a GPU barrier orders writes to the shared
color, depth and attribute tile buffers.

The expanded X spans use at most 72 MiB initially. When a scene needs more,
the renderer waits for the previous scene's fence, grows the scratch buffer
and refreshes its descriptors. At full capacity the X spans alone can reach
144 MiB at 4× or 288 MiB at 8×, subject to the device's limits.
`GetVulkan3DStats` reports buffer allocation and peak usage, span and tile
capacities, high-water counts and the effective scale. Buffer statistics
include upload staging and exclude images.

**Capture.** Track ownership by physical VRAM bank and block, including aliases.
Each block can be CPU-valid, GPU-valid or valid on both. Preserve the native
16-bit representation alongside any scaled output. Resolve overlapping
source and destination reads before overwriting them. A capture can consume
the current 3D image and supply the next frame's texture data.

Keep GPU consumers on the GPU. For a mid-frame CPU read, submit the necessary
prefix and copy, wait for that completion value and invalidate non-coherent
host memory as needed. Merge partial CPU writes with existing data. Resolve
pending captures before savestates and renderer changes. Compare against
[the existing capture path](src/GPU_OpenGL.cpp#L636) and
[VRAM synchronization](src/GPU.cpp#L1778).

## Implementation status

| Phase | Implementation | Coverage and remaining exit checks |
| --- | --- | --- |
| 0. Baseline | Buffered CPU trace and analyzer for native, OpenGL and Vulkan presentation. | Guest and host API events are traced. Correlation with a physical press and optical response remains open. |
| 1. Presenter | Optional Vulkan on Win32, X11 and native Wayland, with software uploads, one submission slot per window, layout, filtering and OSD. | Windows isolated validation, pixel checks, resize, multiple windows, live switching and standalone touch mapping passed. Check fullscreen, real touch delivery and live DPI changes on the active desktop. |
| 2. Scheduling | Primary-first serial presentation on a shared queue with optional combined presents. Opt-in deadline pacing and early presentation can retry at the normal frame boundary. | Isolated traces matched pixels and checked ordering and duplicate presents. Verify pacing and one present per eligible frame on the active desktop with uninterrupted audio. |
| 3. 2D | Native DS layer evaluation, per-sample 3D composition for display and synchronous native guest capture. | Earlier native tests covered scanline changes, brightness, routing and all capture sizes. Extend comparisons to mixed 2D and 3D layers at each scale. |
| 4. 3D | Opt-in Vulkan compute rasterization at 1×, 2×, 4× or 8× with a separate native resolve above 1×. | Earlier native offscreen cases matched software. The earlier normalized OpenGL Compute comparison found an engine A difference in the 2D scene. Check depth, shadow, fog, transparency and repeated scenes across scales. |
| 5. Memory | GPU screen image handoff, lazy CPU resolve and guarded capture mirroring. | Isolated tests covered both handoff boundaries, mirror reuse, CPU writes and alternating dual-screen 3D capture replay. The final-object fixture passed save/load and switching. Broader aliasing, CPU access and dual-screen scenes in games remain open. |
| 6. Tuning | KHR or EXT swapchain maintenance present fences when available, plus capability probes for other extensions. | Matched host comparisons guided the serial default. Repeat on an active desktop and require repeatable, correct physical latency results before adopting additional tuning. |

The Vulkan 2D compositor can hand off a complete, contiguous screen pair as
a same-device, two-layer image. The presenter copies each eligible opaque
layer into a sampled texture on the GPU at its full internal resolution.
It keeps the logical screen dimensions at 256 × 192 for layout and touch.
Incomplete pairs and layers that cannot use that image fall back to the
CPU-pixel path when available. A missing early pair defers presentation to
the normal boundary.
CPU consumers resolve pending 2D output on demand. The next drawing batch
can also retire pending output before reusing the resources.

Every active capture line still writes synchronous native guest VRAM.
Stable source-A-only captures can also mirror one physical bank on the GPU.
An unaliased direct-color texture miss can reuse that mirror if the entire
requested range fits in that bank and its bytes still match current mapped
VRAM. Other capture reads use the existing CPU-backed texture cache.

## Benchmark and release criteria

Record the Windows build, GPU, driver, monitor refresh, display mode, scaling,
screen layout, audio settings and input device. Use the same guest speed
throughout each comparison. Test the Accurate preset (59.8261 Hz) and Clean
preset (60 Hz) separately. A fixed-refresh monitor need not run at either rate.

- **Instrument the path.** Timestamp host event arrival, controller poll,
  guest input update and first guest read, lines 192 and 215, capture stalls,
  GPU submissions, acquire, present, audio waits and timer overshoot. Correlate
  CPU and GPU records by frame ID. Buffer traces in memory during the run.
- **Isolate changes.** Compare software with native, GL and Vulkan presentation,
  GL raster, GL Compute, and full Vulkan with early presentation off and on.
  Run VSync-off baselines at matched resolution. Repeat at the intended
  upscale factor. Include cold and warm caches.
- **Verify the Windows path.** Use [PresentMon](https://github.com/GameTechDev/PresentMon)
  to inspect composition, independent flip, dropped presents and tearing
  eligibility in windowed and borderless fullscreen modes. Immediate mode
  alone cannot establish what reaches the panel. If composition dominates,
  benchmark a Vulkan-to-DXGI [flip-model](https://learn.microsoft.com/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model)
  presenter before taking on its interop and synchronization costs.
- **Measure photons.** Use the deterministic input-response test ROM and a wired
  input trigger with a photodiode or high-speed camera. Sample the top,
  middle and bottom of the active screen. Report the earliest observed change
  and each fixed position separately because tearing changes which region
  updates first. Randomize input phase and interleave runs. Aim for at least
  1,000 events per configuration in decisive comparisons.
- **Report results.** Publish median, p95 and p99 physical latency, sample
  count, variability, missed updates, emulation speed and audio underruns.
  Recommend the low-latency preset only if median and p95 improve repeatably
  over the fastest correct baseline, with no unexplained accuracy regressions,
  gameplay compilation stalls, persistent backlog or validation errors.

## Candidate preset and later experiments

Start with Vulkan Compute, immediate presentation, borderless fullscreen at
the highest supported fixed refresh, one admitted display frame, the normal
speed limiter and a warmed pipeline cache. Leave audio sync off if audio stays
stable. Enable early presentation only on validated paths. Select a render
scale that consistently meets the GPU deadline.

Present fences retire resources on drivers with swapchain maintenance
support. The presenter has a deferred retirement path for other drivers.
Evaluate present IDs, present waits, `VK_NV_low_latency2` and
`VK_AMD_anti_lag` separately. Treat present completion as telemetry, with
optical measurements deciding the result.

Keep changes to guest input timing separate. Moving the input latch closer
to VBlank might help software that reads input there, but can hurt active-line
pollers. Reapplying touch can erase [DSi transition bits](src/DSi_SPI_TSC.cpp#L84),
and [sleep mode](src/NDS.cpp#L941) can skip VBlank entirely. Require dedicated
tests for interrupts, SPI transfers, wakeup, multiplayer and savestates.
Do not assume that moving a poll alone saves a guest frame.

Defer [run-ahead](https://docs.libretro.com/guides/runahead/), preemptive
replay and beam racing. They introduce separate questions about determinism,
audio, capture state and scanout across two independently positioned screens.
