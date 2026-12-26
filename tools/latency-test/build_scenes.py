#!/usr/bin/env python3
"""Build original 2D capture and 3D capture-to-texture regression ROMs."""

import argparse
from pathlib import Path
from struct import pack

from build_rom import (ARM9_ADDRESS, ArmCode, BLUE, CYAN, GREEN, MAGENTA,
                       RED, WHITE, YELLOW, background, build_cartridge)


DISPCNT = 0x04000000
DISPSTAT = 0x04000004
BLDCNT = 0x04000050
DISP3DCNT = 0x04000060
DISPCAPCNT = 0x04000064
MASTER_BRIGHTNESS = 0x0400006C
VRAMCNT_ABCD = 0x04000240
POWCNT = 0x04000304
GX_FIFO = 0x04000400

PALETTE = pack("<16H", 0, 0x2108, 0x7FFF, 0x001F, 0x03E0, 0x7C00,
               0x7FE0, 0x7C1F, 0x03FF, 0x0842, 0x0C64, 0, 0, 0, 0, 0)


class Scene:
    def __init__(self, data):
        self.code = ArmCode()
        self.data = data
        self.code.emit(0xE321F0DF)  # msr cpsr_c, #0xdf (IRQ masked at the CPU)

    def write(self, address, value, width=4):
        self.code.load(0, value)
        self.store(address, width)

    def store(self, address, width):
        self.code.load(1, address)
        self.code.emit({1: 0xE5C10000, 2: 0xE1C100B0, 4: 0xE5810000}[width])

    def select(self, mask, clear, set_value):
        # r5 counts guest frames. TST's immediate form holds masks up to 255.
        self.code.emit(0xE3150000 | mask)  # tst r5, #mask
        self.code.load(0, clear)
        self.code.load(1, set_value)
        self.code.emit(0x11A00001)  # movne r0, r1

    def write_choice(self, address, mask, clear, set_value, width=4):
        self.select(mask, clear, set_value)
        self.store(address, width)

    def copy(self, name, address):
        self.code.load(0, name)
        self.code.load(1, address)
        self.code.load(2, len(self.data[name]) // 4)
        self.code.branch("copy_words", 0xEB000000)

    def setup_irq(self):
        self.write(0x04000210, 4)  # IE: VCOUNT IRQ
        self.write(0x04000214, 4)  # IF: acknowledge a stale IRQ
        self.write(0x04000208, 1)  # IME: allow wait-for-interrupt to wake
        self.code.load(6, 0x04000214)
        self.code.emit(0xE3A07004)  # mov r7, #4 (IRQ mask)
        self.code.emit(0xE3A05000)  # mov r5, #0 (frame counter)

    def wait_line(self, line):
        self.write(DISPSTAT, 0x20 | ((line & 255) << 8) | ((line & 256) >> 1), 2)
        self.code.emit(0xEE070F90)  # mcr p15, 0, r0, c7, c0, 4 (wait for interrupt)
        self.code.emit(0xE5867000)  # str r7, [r6] (acknowledge VCOUNT)

    def next_frame(self):
        self.code.emit(0xE2855001)  # add r5, r5, #1

    def finish(self, has_fifo=False):
        self.code.branch("frame")
        routines = [("copy_words", 0xE4813004)]
        if has_fifo:
            routines.append(("fifo_words", 0xE5813000))
        for name, store in routines:
            self.code.label(name)
            self.code.emit(0xE4903004)  # ldr r3, [r0], #4
            self.code.emit(store)  # str r3, [r1], #4 (RAM/VRAM) or str r3, [r1] (FIFO)
            self.code.emit(0xE2522001)  # subs r2, r2, #1
            self.code.branch(name, 0x1A000000)  # bne
            self.code.emit(0xE12FFF1E)  # bx lr
        return self.code.finish(ARM9_ADDRESS, self.data)


def tilemap(color_at):
    return pack("<1024H", *(color_at(x, y) for y in range(32) for x in range(32)))


def tiles():
    return b"".join(bytes([index * 0x11]) * 32 for index in range(16)).ljust(0x800, b"\0")


def layers_2d(alternate):
    bands = (CYAN, MAGENTA, YELLOW) if alternate else (RED, GREEN, BLUE)
    background_map = tilemap(lambda x, y: bands[(y // 4 + (x // 12 if alternate else 0)) % 3])
    foreground_map = tilemap(lambda x, y: WHITE if (x // 4 + y // 4) % 3 == 1 else 0)
    return tiles() + foreground_map + background_map


def sprite_tiles():
    """Four tiles forming a transparent 16×16 yellow-and-white cross."""
    def color(x, y):
        if x in (7, 8) and y in (7, 8):
            return WHITE
        return YELLOW if x in (7, 8) or y in (7, 8) else 0

    packed = bytearray()
    for tile_y in range(0, 16, 8):
        for tile_x in range(0, 16, 8):
            for y in range(tile_y, tile_y + 8):
                for x in range(tile_x, tile_x + 8, 2):
                    packed.append(color(x, y) | color(x + 1, y) << 4)
    return packed


def scene_2d():
    sprites = (pack("<4H", 16, 24 | 0x4000, 0, 0)
               + pack("<4H", 80, 170 | 0x4000, 0, 0)
               + pack("<4H", 0x0200, 0, 0, 0) * 126)
    scene = Scene({"main_a": layers_2d(False), "main_d": layers_2d(True),
                   "sub": background(False), "palette": PALETTE,
                   "object": sprite_tiles(), "oam": sprites})
    scene.write(POWCNT, 0x8203, 2)
    scene.write(VRAMCNT_ABCD, 0x80808080)  # all four banks at their LCDC addresses
    scene.write(0x04000244, 0x82, 1)  # E stores engine A sprites
    scene.write(0x04000248, 0x81, 1)  # H stores engine B backgrounds
    for name, address in (("main_a", 0x06800000), ("main_d", 0x06860000), ("sub", 0x06200000),
                          ("palette", 0x05000000), ("palette", 0x05000200), ("palette", 0x05000400),
                          ("object", 0x06400000), ("oam", 0x07000000)):
        scene.copy(name, address)
    scene.write(DISPCNT + 8, 0x02010100)  # BG0 at map 1, BG1 at map 2 with priority 1
    scene.write(DISPCNT + 0x1008, 0x0100, 2)
    scene.write(DISPCNT + 0x1000, 0x00010100)
    scene.write(BLDCNT, 0x08080241)  # BG0 alpha blended with BG1, equal weights
    scene.setup_irq()

    scene.code.label("frame")
    scene.wait_line(0)
    scene.write_choice(POWCNT, 8, 0x8203, 0x0203, 2)  # reverse physical LCD routing every eight frames
    scene.write(VRAMCNT_ABCD, 0x00808081)  # A -> main BG, B/C remain LCDC
    scene.write(DISPCNT, 0x00011310)  # BG0 + BG1 + 1D-mapped sprites
    scene.wait_line(64)
    scene.write(VRAMCNT_ABCD, 0x81808000)  # change the main BG bank to D during drawing
    scene.write(MASTER_BRIGHTNESS, 0x4004, 2)
    scene.wait_line(128)
    scene.write(MASTER_BRIGHTNESS, 0, 2)
    scene.write_choice(DISPCNT, 1, 0x000A1310, 0x00061310)  # display the other LCDC capture bank
    scene.wait_line(192)
    scene.next_frame()
    scene.write_choice(DISPCAPCNT, 1, 0x80310000, 0x803A0000)  # B offset 0; C offset 64 KiB wraps
    return build_cartridge(scene.finish(), b"LATENCY 2D")


def gx_words(commands):
    words = []
    for first in range(0, len(commands), 4):
        group = commands[first:first + 4]
        words.append(sum(command[0] << (8 * index) for index, command in enumerate(group)))
        words.extend(value for command in group for value in command[1:])
    return pack(f"<{len(words)}I", *words)


def draw_polygon(points, color, depth, poly_id, alpha=31, texture=0, uv=None):
    commands = [(0x29, poly_id << 24 | alpha << 16 | 0xC0), (0x2A, texture),
                (0x20, color), (0x40, int(len(points) == 4))]
    for i, (x, y) in enumerate(points):
        if uv:
            u, v = uv[i]
            commands.append((0x22, (u * 16) | (v * 16) << 16))
        x_clip = (x - 128) * 32
        y_clip = (96 - y) * 4096 // 96
        commands.append((0x23, (x_clip & 0xFFFF) | (y_clip & 0xFFFF) << 16, depth & 0xFFFF))
    commands.append((0x41,))
    return commands


def quad(x0, y0, x1, y1):
    return ((x0, y0), (x1, y0), (x1, y1), (x0, y1))


def texture_sheet():
    colors = (0x801F, 0x83E0, 0xFC00, 0x83FF, 0xFFE0, 0xFC1F, 0xFFFF, 0x001F)
    return pack("<1024H", *(colors[(x // 4 + 3 * (y // 4)) % 8]
                              for y in range(32) for x in range(32)))


def geometry(alternate):
    commands = [(0x10, 0), (0x15,), (0x10, 1), (0x15,), (0x60, 0xBFFF0000)]
    blue = 0x7C00
    green = 0x03E0
    red = 0x001F
    white = 0x7FFF
    yellow = 0x03FF
    texture_size_32 = 2 << 20 | 2 << 23
    texture_size_256 = 5 << 20 | 5 << 23
    direct_texture = 7 << 26
    commands += draw_polygon(quad(10, 15, 123, 153), blue, 768, 1)
    commands += draw_polygon(quad(18, 24, 115, 145), white, -512, 2,
                             texture=direct_texture | texture_size_32, uv=quad(0, 0, 32, 32))
    peak = 217 if alternate else 172
    commands += draw_polygon(((138, 106), (peak, 15), (234, 105)), green, -1024, 3)
    commands += draw_polygon(quad(151, 46, 240, 112), red, 768, 4)
    commands += draw_polygon(((136, 116), (236, 29), (231, 118)), yellow, -1792, 5, alpha=15)
    # Slot 1 aliases the other capture bank. The preview only samples the left panel,
    # so captures never recursively feed the preview back into itself.
    commands += draw_polygon(quad(143, 123, 239, 179), white, 0, 6,
                             texture=direct_texture | texture_size_256 | 0x4000,
                             uv=quad(18, 24, 115, 145))
    commands.append((0x50, 0))
    return gx_words(commands)


def scene_3d():
    main_bg = tiles() + tilemap(lambda x, y: 9 + ((x // 4 + y // 4) % 2))
    scene = Scene({"main_bg": main_bg, "sub": background(False), "palette": PALETTE,
                   "texture": texture_sheet(), "scene_left": geometry(False), "scene_right": geometry(True)})
    scene.write(POWCNT, 0x820F, 2)
    scene.write(VRAMCNT_ABCD, 0x81808080)  # D main BG, others LCDC until uploaded
    scene.write(0x04000248, 0x81, 1)  # H stores engine B backgrounds
    for name, address in (("main_bg", 0x06000000), ("sub", 0x06200000), ("palette", 0x05000000),
                          ("palette", 0x05000400), ("texture", 0x06800000)):
        scene.copy(name, address)

    scene.write(VRAMCNT_ABCD, 0x81808083)  # A -> texture slot 0
    scene.write(DISPCNT + 8, 0x01010000)  # BG0 is 3D; BG1 is the tiled underlay
    scene.write(DISPCNT + 0x1008, 0x0100, 2)
    scene.write(DISPCNT, 0x00010308)
    scene.write(DISPCNT + 0x1000, 0x00010100)
    scene.write(DISP3DCNT, 0x0009, 2)  # texture sampling and alpha blending
    scene.write(0x04000350, 0x3F000000)  # transparent clear color with a distinct polygon ID
    scene.write(0x04000354, 0x7FFF, 2)  # maximum clear depth
    scene.setup_irq()

    scene.code.label("frame")
    scene.wait_line(0)
    scene.select(8, "scene_left", "scene_right")
    scene.code.load(1, GX_FIFO)
    assert len(scene.data["scene_left"]) == len(scene.data["scene_right"])
    scene.code.load(2, len(scene.data["scene_left"]) // 4)
    scene.code.branch("fifo_words", 0xEB000000)  # bl
    scene.wait_line(192)
    scene.next_frame()
    scene.write_choice(VRAMCNT_ABCD, 1, 0x818B8083, 0x81808B83)  # previous capture -> texture slot 1
    scene.write_choice(DISPCAPCNT, 1, 0x81310000, 0x81320000)  # raw 3D -> LCDC B or C next frame
    return build_cartridge(scene.finish(has_fifo=True), b"LATENCY 3D")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="existing directory for the two generated ROMs")
    args = parser.parse_args()
    for name, build in (("2d", scene_2d), ("3d", scene_3d)):
        (args.directory / f"melonds-validate-{name}.nds").write_bytes(build())


if __name__ == "__main__":
    main()
