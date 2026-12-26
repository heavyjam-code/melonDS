# Latency test ROM

Build from the repository root with Python 3. The same source produces identical
ROM bytes on every run.

```powershell
python tools/latency-test/build_rom.py "$env:TEMP/melonds-latency-test.nds"
```

Open the generated file in melonDS with **Boot game directly** enabled. Use DS
mode and the natural, unrotated screen layout for reference captures. The ROM
contains original ARM code and generated 2D graphics. Its cartridge logo area
is empty.

The top screen has red, green and blue horizontal bands. The bottom has cyan,
magenta and yellow vertical bands. Both screens have a horizontal white bar at
the top left, a vertical white bar at the top right, a white square at the
bottom left, and a white bent marker at the bottom right.

Hold the control mapped to the DS **A** button. The center stripe on both
screens turns white while held and black on release. The guest samples the
button once at scanline 0 and updates both stripes before the first visible row
is rendered. It draws the patterns with one tiled BG layer per screen and
does not issue 3D commands. Each CPU halts while waiting for its next event.

Sample coordinates are fractions of the individual 256 × 192 screen measured
from its top-left corner. All samples are inside solid color areas.

| Screen | Coordinates (x, y) | Expected RGB |
| --- | --- | --- |
| Top | (0.25, 0.125), (0.25, 0.5), (0.25, 0.875) | `#FF0000`, `#00FF00`, `#0000FF` |
| Bottom | (0.125, 0.5), (0.34375, 0.5), (0.875, 0.5) | `#00FFFF`, `#FF00FF`, `#FFFF00` |
| Both | (0.5, 0.125), (0.5, 0.5), (0.5, 0.875) | Released `#000000`, held `#FFFFFF` |

## Renderer regression ROMs

Build both scenes with Python 3, then direct-boot each in DS mode. The scenes
advance automatically and repeat every 16 guest frames after startup.

```powershell
python tools/latency-test/build_scenes.py "$env:TEMP"
```

- `melonds-validate-2d.nds` draws overlapping tiled backgrounds and two
  cross sprites on engine A. It changes the main background from VRAM A to D
  and changes master brightness at scanline 64. At line 128 it displays the
  previous capture from the other LCDC bank. Captures alternate between B and
  C, and writes to C begin at 64 KiB so they wrap within the bank. The physical
  screens swap every eight guest frames. The other engine displays vertical
  cyan, magenta and yellow bands with white corner marks.
- `melonds-validate-3d.nds` shows a textured panel on the top left and
  overlapping triangles and a rectangle on the top right. The green triangle
  shifts every eight frames and occludes the farther red rectangle. A
  translucent yellow triangle blends over both. The bottom-right inset
  samples the left panel from an earlier 3D capture. Every frame, B and C
  exchange roles as CPU-visible LCDC capture destination and 3D texture source.
  The bottom screen displays the same vertical reference bands.

For a quick pixel check of the 3D scene, sample source coordinates `(42, 40)`
for a cyan texel on the left, `(177, 87)` for the blended triangles, and
`(230, 99)` where the moving triangle changes the blend. Check `(169, 145)`
and `(211, 164)` for color from the capture inset. For exact comparisons, use
the software-rendered frame and capture hashes below over several full cycles.

## Software frame handoff

Run the standalone C++17 eligibility tests from the repository root.

```powershell
g++ -std=c++17 -Isrc tools/latency-test/software_frame_progress.cpp -o "$env:TEMP/software-frame-progress.exe"
& "$env:TEMP/software-frame-progress.exe"
```

With `MELONDS_LATENCY_TRACE` set to a CSV path, set `MELONDS_FRAME_HASHES=1`
for frame-by-frame pixel checks. `frame.hash.top` and `frame.hash.bottom` hash
the physical screens at the normal swap. `frame.hash.early.top` and
`frame.hash.early.bottom` hash the early pair when the callback ran. Each hash
is XXH3-64 over the packed BGR bytes, reported as a signed 64-bit trace value.
`gpu.frame.ready` carries the software pair ID at the early callback.

`frame.hash.capture_active` is `1` if display capture was active during the
frame, or `0` otherwise. An active capture also records `frame.hash.vram_a`
through `frame.hash.vram_d` over the four physical 128 KiB CPU VRAM banks at
the swap. Hashes are collected only for software frames and add CPU work to
the trace.

## Compare regression traces

Record a fresh boot of the same ROM and identical initial settings for both
runs, changing only the renderer or scheduling option under test. Keep the
`MELONDS_FRAME_HASHES=1` environment setting on for both runs. Compare after
warmup using the trace checker.

```powershell
python tools/latency-test/compare_traces.py reference.csv experimental.csv --skip 8 --frames 32 --require-capture
```

Add `--require-early` when testing successful early presentation. The checker
pairs guest-frame ordinals within each instance, checks both screen hashes and
active capture banks, validates any early hashes and verifies that successful
early queue presents complete between lines 192 and 215. It reports startup
and repaint presents under frame 0 separately. Each guest frame may present
once per window. Use `--reference-instance` and `--experimental-instance`
when either trace contains more than one emulation instance.
