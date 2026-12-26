# Offscreen Vulkan renderer checks

The optional `vulkan-2d-test` executable links the emulator core and the
production Vulkan 2D and 3D shaders. It creates a compute device without a
surface. It opens no windows or audio devices and reads no ROM, BIOS, input or
save files. The fixtures use synthetic scanline state and geometry.

Use the normal Windows Vulkan build environment with the Vulkan loader import
library installed. The import library is linked only into the test executable.
Configure with the additional test option, then explicitly request the target.

```powershell
cmake -S . -B build -DENABLE_VULKAN=ON -DENABLE_VULKAN_2D_TESTS=ON
cmake --build build --target vulkan-2d-test --parallel 2
$env:VK_LAYER_VALIDATE_SYNC = "1"
$env:VK_LOADER_LAYERS_DISABLE = "~implicit~"
& .\build\vulkan-2d-test.exe
```

Multi-configuration generators may place the executable under a configuration
directory. The harness enables `VK_LAYER_KHRONOS_validation` when installed.
For a separate layer installation set `VK_ADD_LAYER_PATH` to the directory
containing its JSON manifest. Check the reported validation status as well as
the final exit code. Leave `MELONDS_VULKAN_3D_SCALE` unset for the native
comparisons. The supersampling tests request 2× explicitly.

The tests cover

- All eight BG modes with deterministic changes to palettes, OAM, BG and OBJ
  VRAM, affine parameters, windows, mosaic, brightness, blending, LCD routing
  and the display FIFO. Both software and Vulkan 3D feed the Vulkan compositor.
  Each path compares 1,179,648 pixels against the software renderer.
- Active-line physical capture contents and dirty bits, wrapped capture offsets,
  direct-color texture reuse at all four capture sizes across banks A–D, and
  invalidation after a one-byte VRAM change or a second overlapping mapping.
  The test checks the texture-copy counters and verifies that the compositor
  bound the scene's storage buffer.
- Seven distinct 3D scenes alternating between the physical LCDs, with
  capture banks C and D remapped for replay on the opposite screen. Bank C
  feeds a direct-color background and bank D feeds twelve bitmap sprites.
  The test compares all 688,128 displayed pixels and both banks with software,
  then independently checks every pixel of the six prior-frame replays,
  including a mid-frame CPU halfword edit. It drives the LCD callbacks
  directly and primes the display enables that would settle during VBlank.
- Native VBlank frame identity, on-demand CPU views, missing and repeated
  VBlank, partial batches, save/load, retained image ownership after renderer
  changes, and software recovery after submission or wait failures. A write
  made between 3D submission and first use must affect only the next scene.
- Native depth, blending, texture formats, post-processing and scene reuse,
  plus 2× resolve, allocation fallback and work-list capacity checks.

A successful run ends with `PASS, 0 Vulkan validation errors`. The negative
fixtures intentionally log failed submissions, waits, capacity checks and
allocations. The harness returns a nonzero exit code on an unexpected failure.
The test does not create a swapchain or measure physical display latency.
