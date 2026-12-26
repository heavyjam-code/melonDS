# Low-latency Vulkan renderer for melonDS

The Windows desktop frontend has an initial presenter implementation and host
timing instrumentation. The proposed architecture is based on revision
`6d6a9d6c`. The smoke checks below establish the current end-of-frame baseline.

**Goal:** Minimize the time from a physical button press to the first visible
response on a fixed-refresh display. Tearing is acceptable. Preserve normal
emulation speed, guest-visible GPU behavior, audio continuity and input semantics.

Start with the existing software renderer feeding a Vulkan presenter. This
isolates the cost of presentation before porting the DS graphics pipeline.
The most promising experiment is to present both completed screens at guest
VBlank, before the next frame's 3D workload enters the GPU queue.

## Try the initial presenter

1. Follow the [Windows build instructions](BUILD.md#windows) and add
   `-DENABLE_VULKAN=ON` when configuring CMake for Win32. The build option
   defaults to off. Install Vulkan headers and a GLSL compiler that targets
   Vulkan 1.3. On MSYS2, install `<prefix>-vulkan-headers` and
   `<prefix>-shaderc` or `<prefix>-glslang`. With the Vulkan SDK, run CMake
   with `VULKAN_SDK` set. CMake looks for `glslc`, `glslangValidator` or
   `glslang`. The presenter loads `vulkan-1.dll` at runtime and requires a
   Vulkan 1.3 device. [Vulkan build configuration](src/frontend/qt_sdl/VulkanPresenter.cmake)
2. In **Config → Video settings**, choose **Software** as the renderer and
   **Vulkan (experimental)** as the display backend. Existing settings retain
   their display backend by default.
3. To request the installed `VK_LAYER_KHRONOS_validation` layer, set
   `$env:MELONDS_VULKAN_VALIDATION = "1"` before launching melonDS. The
   validation run used `$env:VK_LOADER_LAYERS_DISABLE = "~implicit~"` to
   disable implicit overlays.
4. For a short timing capture, set `MELONDS_LATENCY_TRACE` to an absolute CSV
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

The Vulkan presenter uploads CPU-rendered screen pixels at the normal end of
the emulated frame using two submission slots per window. Early presentation
and Vulkan 2D and 3D rendering are planned experiments. The CSV records
host-side timing, and the recorder drops new events after its in-memory buffer
fills. For a deterministic response on both screens, use the original pattern
ROM and press DS A. Measuring physical input-to-photon latency requires an
external input trigger and display sensor. [Latency test ROM](tools/latency-test/README.md)

## Smoke checks

- Win32 MinGW Qt 6 release builds succeeded with `ENABLE_VULKAN` on and off.
  Both generated presenter shaders passed `spirv-val --target-env vulkan1.3`.
  The Vulkan-enabled executable has no load-time import of `vulkan-1.dll`.
- On an inactive desktop, the NVIDIA RTX 5080 with driver 621.47 used
  `IMMEDIATE` and reported zero Khronos validation errors. The final packaged
  pattern-ROM run used software 3D and Vulkan presentation with five resize
  cycles per window. Both windows presented once per frame on frames 1–276
  of 279 guest frames. Four startup presents were recorded at frame 0. The
  trace recorded no present attempts during the final three frames as the
  windows closed, and no `vk.skipped` or `vk.failed` events.
- In earlier smoke runs, hiding the driver triggered native fallback and
  preserved the Vulkan preference. OpenGL raster and Compute both booted.
  A commercial DS ROM ran for 150 guest frames through software 3D and
  Vulkan presentation.
- An independent offscreen check using the production shaders and layout code
  matched colors and orientation exactly across all rotations and screen
  orders. Linear filtering and alpha blending matched within one RGB level.
- In matched inactive-desktop runs at 512 × 768 with `IMMEDIATE`, validation
  and implicit layers disabled, and no resize, median CPU time inside
  `vkQueuePresentKHR` was 0.060 ms with one window. With two windows it was
  0.021 ms for the primary and 4.133 ms for the secondary. Each window had
  240 samples from guest frames 61–300. The frame limiter waited less, and
  emulation stayed near 59.8261 fps. Keep this open for the scheduling phase
  and compare on an active desktop before optimizing.

The API trace measures CPU-side events. Remaining phase 1 checks include
physical input-to-photon measurements, gameplay with audio, fullscreen,
live backend switching, and real touch input.

## End-of-frame baseline

In [EmuThread::run](src/frontend/qt_sdl/EmuThread.cpp#L116), the frontend polls
input, applies keys and touch, calls `RunFrame()`, checks pending saves and
calls `drawScreen()`. Audio synchronization and the frame limiter already run
[after drawing](src/frontend/qt_sdl/EmuThread.cpp#L409), before the next input
sample. Measure those waits and keep them on that side of the input boundary.

| Normal guest frame | Current behavior | Implication for the presenter |
| --- | --- | --- |
| Lines 0–191 | [Software rendering](src/GPU_Soft.cpp#L95) produces both screen rows. Accelerated rendering can batch unchanged ranges. | The final software row is available at the end of line 191. |
| Line 192, VBlank | [GPU::StartScanline](src/GPU.cpp#L1235) handles interrupts, DMA, 3D state and the renderer's VBlank hook. [GLRenderer::VBlank](src/GPU_OpenGL.cpp#L616) records the last screen draws and capture work. | Both screens can be handed off after the final draw is recorded, with a GPU dependency for completion. |
| Line 215, HBlank | [GPU::StartHBlank](src/GPU.cpp#L1156) starts the 3D scene for the next visible frame. | The current GL path issues this work before asking the host to display the current image. |
| End of line 262 | [GPU::FinishFrame](src/GPU.cpp#L1201) swaps internal buffers. The frontend later [draws the screens](src/frontend/qt_sdl/EmuThread.cpp#L353). | Keep the internal swap here. Earlier host presentation needs a separate image handoff. |

The existing [software](src/GPU_Soft.cpp#L447) and
[OpenGL](src/GPU_OpenGL.cpp#L918) framebuffer getters select the previous buffer
until the internal swap. Calling the existing getter at line 192 would display
an old frame. Guest scanlines also do not predict elapsed host milliseconds.
Measure the time saved by changing submission order.

## Proposed architecture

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
- Use the native window handle and `vkCreateWin32SurfaceKHR`. The current
  [Qt dependency selection](vcpkg.json#L37) does not request Qt Vulkan support.
  Compare the existing child-window arrangement with a monitor-sized top-level
  borderless surface. Draw the OSD and splash inside the presented image.
- Replace synchronous GUI waits in Vulkan lifecycle paths with requests and
  acknowledgments. Keep the window alive and the GUI message loop running until
  the renderer releases its surface. Windows Vulkan calls can send synchronous
  messages to the owning thread. Exercise [window creation and teardown](src/frontend/qt_sdl/Window.cpp#L869)
  and [video setting changes](src/frontend/qt_sdl/Window.cpp#L2376) explicitly.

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

Keep end-of-frame presentation as a reference mode. Add an optional notification
after the line-192 renderer flush. Preserve guest interrupts, DMA, geometry
latching, capture and the single internal swap in their existing order.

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

**2D.** Use batched graphics pipelines with scanline-range splits for register,
palette, OAM and VRAM changes. Preserve affine backgrounds, sprites, windows,
mosaic, blending, brightness, display FIFO, screen routing and capture.
Start at native resolution. Keep both screens in a two-layer GPU image.

**3D.** Port the algorithm in [GPU3D_Compute.cpp](src/GPU3D_Compute.cpp#L633)
and its [shader variants](src/GPU3D_Compute_shaders.h). Preserve span setup,
tile binning, work-list generation, indirect rasterization, depth, translucent
ordering, shadows, edge marking, fog and color conversion. Reuse the
[texture cache](src/GPU3D_Texcache.h) through a Vulkan loader. Version 3D
images independently of frame parity because a scene can be repeated.
Consider a raster alternative only if profiling identifies a compute bottleneck.

**Shaders.** Compile SPIR-V at build time. Create essential pipelines before
gameplay and cache compatible pipelines across launches. Handle stale caches
and device limits. Measure cold startup separately from steady-state stalls.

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
[VRAM synchronization](src/GPU.cpp#L1634).

## Implementation sequence

| Phase | Deliverable | Exit check |
| --- | --- | --- |
| 0. Baseline | Add low-overhead timing to native, GL and GL Compute paths. | Correlate a physical press, guest read, displayed frame and optical response. |
| 1. Presenter | Add optional Vulkan build support, device setup, per-window swapchains, software frame upload, layout, filtering and OSD. | Compare the same software output through GL and Vulkan. Pass validation, resize, fullscreen, touch mapping and multi-window tests. |
| 2. Scheduling | Add bounded admission, deadline pacing and a switch for early presentation. | Compare early and normal presentation with identical pixels and timing settings. Verify one host update per eligible frame and uninterrupted audio. |
| 3. 2D | Implement native-resolution 2D, using software 3D as an initial reference. Provide a correct synchronous capture path first. | Match both screens and captured VRAM on scanline changes, brightness, routing and capture tests. |
| 4. 3D | Port compute stages, texture uploads and pipeline caching. Add scaling after native-resolution validation. | Compare deterministic scenes with software and GL Compute, including depth, shadows, fog, transparency and repeated scenes. |
| 5. Memory | Keep captures GPU-resident and narrow readback waits. | Verify aliasing, capture-to-texture, CPU access, alternating dual-screen 3D, save/load and backend switching. Profile stalls. |
| 6. Tuning | Evaluate presentation extensions, vendor optimizations and alternative Windows presentation paths individually. | Keep only repeatable improvements on the target hardware. Preserve a portable fallback. |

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

Evaluate `VK_KHR_swapchain_maintenance1`, present IDs and present waits for
lifetime management or pacing where available. Test `VK_NV_low_latency2` and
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
