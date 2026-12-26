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

## Host timing trace

Set the output path before launching melonDS, then close it normally to save
the buffered measurements. Use an existing parent directory for the CSV.

```powershell
$env:MELONDS_LATENCY_TRACE = "$env:TEMP/melonds-latency.csv"
# Open the test ROM in melonDS, then close melonDS before running the analyzer.
python tools/latency-trace.py "$env:MELONDS_LATENCY_TRACE"
```

The CSV records host timing for input, guest execution, native or OpenGL
presentation, audio synchronization and frame limiting. Physical latency
requires a synchronized input trigger and a camera or light sensor.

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
