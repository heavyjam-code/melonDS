#!/usr/bin/env python3
"""Build the original melonDS latency test ROM using only Python's standard library."""

import argparse
from pathlib import Path
from struct import pack, pack_into


ARM9_ADDRESS = 0x02000000
ARM7_ADDRESS = 0x03800000
HEADER_SIZE = 0x1000
CARD_SIZE = 128 * 1024

RESPONSE, WHITE, RED, GREEN, BLUE, CYAN, MAGENTA, YELLOW = range(1, 9)
WHITE_BGR555 = 0x7FFF
PALETTE = pack("<16H", 0, 0, WHITE_BGR555, 0x001F, 0x03E0, 0x7C00,
               0x7FE0, 0x7C1F, 0x03FF, 0, 0, 0, 0, 0, 0, 0)


def background(top):
    """A 4-bit solid tile per palette entry and a 32-by-32 text background map."""
    tiles = b"".join(bytes([index * 0x11]) * 32 for index in range(16))
    columns = [CYAN] * 9 + [MAGENTA] * 14 + [YELLOW] * 9
    bands = [RED, GREEN, BLUE]
    rows = []
    for y in range(24):
        row = [bands[y // 8]] * 32 if top else columns.copy()
        row[13:19] = [RESPONSE] * 6
        rows.append(row)

    # Four distinct markers touch the screen edges to expose cropping and rotation.
    rows[0][:4] = [WHITE] * 4
    for y in range(3):
        rows[y][31] = WHITE
    rows[23][0] = WHITE
    rows[22][29:] = [WHITE] * 3
    rows[23][31] = WHITE

    visible = [index for row in rows for index in row]
    tilemap = pack("<1024H", *visible, *([0] * 256))
    return tiles.ljust(0x800, b"\0") + tilemap


class ArmCode:
    """Lay out ARM words and resolve local branches and literal loads."""

    def __init__(self):
        self.words = []
        self.labels = {}
        self.loads = []
        self.branches = []

    def label(self, name):
        self.labels[name] = len(self.words)

    def emit(self, instruction):
        self.words.append(instruction)

    def load(self, register, value):
        self.loads.append((len(self.words), value))
        self.emit(0xE59F0000 | (register << 12))  # ldr Rd, [pc, #literal]

    def branch(self, label, opcode=0xEA000000):
        self.branches.append((len(self.words), label))
        self.emit(opcode)

    def finish(self, address, data):
        words = self.words.copy()
        literals = dict.fromkeys(value for _, value in self.loads)
        data_address = address + 4 * (len(words) + len(literals))
        data_labels = {}
        for name, blob in data.items():
            data_labels[name] = data_address
            data_address += len(blob)

        for value in literals:
            literals[value] = len(words)
            words.append(data_labels[value] if isinstance(value, str) else value)
        for index, value in self.loads:
            words[index] |= (literals[value] - index - 2) * 4
        for index, label in self.branches:
            words[index] |= (self.labels[label] - index - 2) & 0xFFFFFF
        return pack(f"<{len(words)}I", *words) + b"".join(data.values())


def arm9_program():
    code = ArmCode()
    data = {"top": background(True), "bottom": background(False), "palette": PALETTE}

    def write(address, value, halfword=False):
        code.load(0, value)
        code.load(1, address)
        code.emit(0xE1C100B0 if halfword else 0xE5810000)  # strh/str r0, [r1]

    code.emit(0xE321F0DF)  # msr cpsr_c, #0xdf (system mode, mask CPU IRQ/FIQ)
    write(0x04000304, 0x8203, halfword=True)  # LCDs and both 2D engines, A on top
    write(0x04000240, 0x00840081)  # VRAM bank A -> engine A BG, bank C -> B BG

    for source, destination in (("top", 0x06000000), ("bottom", 0x06200000),
                                ("palette", 0x05000000), ("palette", 0x05000400)):
        code.load(0, source)
        code.load(1, destination)
        code.load(2, len(data[source]) // 4)
        code.branch("copy_words", 0xEB000000)  # bl

    for engine in (0x04000000, 0x04001000):
        write(engine + 8, 0x0100, halfword=True)  # BG0 tiles at 0, map at 0x800
        write(engine, 0x00010100)  # graphics display, mode 0, BG0 enabled

    # VCOUNT match at line zero wakes the CPU without vectoring to an IRQ handler.
    write(0x04000210, 4)  # IE: enable VCOUNT IRQ
    write(0x04000214, 4)  # IF: acknowledge any stale VCOUNT IRQ
    write(0x04000004, 0x0020, halfword=True)  # DISPSTAT: match zero, IRQ enabled
    write(0x04000208, 1)  # IME: allow WFI to wake on melonDS

    code.load(6, 0x04000214)  # IF
    code.load(7, 0x04000130)  # KEYINPUT
    code.load(8, 0x05000000)  # Top palette
    code.load(9, 0x05000400)  # Bottom palette
    code.load(10, WHITE_BGR555)
    code.emit(0xE3A02004)  # mov r2, #4 (VCOUNT IRQ mask)

    code.label("frame")
    code.emit(0xEE070F90)  # mcr p15, 0, r0, c7, c0, 4 (wait for interrupt)
    code.emit(0xE5862000)  # str r2, [r6] (acknowledge VCOUNT)
    code.emit(0xE1D700B0)  # ldrh r0, [r7] (active-low keys)
    code.emit(0xE3100001)  # tst r0, #1 (A button)
    code.emit(0x01A0000A)  # moveq r0, r10 (pressed: white)
    code.emit(0x13A00000)  # movne r0, #0 (released: black)
    code.emit(0xE1C800B2)  # strh r0, [r8, #2] (response palette entry)
    code.emit(0xE1C900B2)  # strh r0, [r9, #2]
    code.branch("frame")

    code.label("copy_words")
    code.emit(0xE4903004)  # ldr r3, [r0], #4
    code.emit(0xE4813004)  # str r3, [r1], #4
    code.emit(0xE2522001)  # subs r2, r2, #1
    code.branch("copy_words", 0x1A000000)  # bne
    code.emit(0xE12FFF1E)  # bx lr
    return code.finish(ARM9_ADDRESS, data)


def arm7_program():
    code = ArmCode()
    code.load(1, 0x04000301)  # HALTCNT
    code.emit(0xE3A00080)  # mov r0, #0x80 (halt until IRQ)
    code.label("halt")
    code.emit(0xE5C10000)  # strb r0, [r1]
    code.branch("halt")
    return code.finish(ARM7_ADDRESS, {})


def header_crc(data):
    crc = 0xFFFF
    for value in data:
        crc ^= value
        for _ in range(8):
            crc = (crc >> 1) ^ (0xA001 if crc & 1 else 0)
    return crc


def build_cartridge(arm9, title):
    arm7 = arm7_program()
    arm7_offset = HEADER_SIZE + len(arm9)
    used_size = arm7_offset + len(arm7)

    rom = bytearray(CARD_SIZE)
    rom[:16] = title.ljust(12, b"\0") + b"####"
    pack_into("<4I", rom, 0x20, HEADER_SIZE, ARM9_ADDRESS, ARM9_ADDRESS, len(arm9))
    pack_into("<4I", rom, 0x30, arm7_offset, ARM7_ADDRESS, ARM7_ADDRESS, len(arm7))
    pack_into("<2I", rom, 0x80, used_size, HEADER_SIZE)
    pack_into("<H", rom, 0x15E, header_crc(rom[:0x15E]))
    rom[HEADER_SIZE:arm7_offset] = arm9
    rom[arm7_offset:used_size] = arm7
    return rom


def build_rom():
    return build_cartridge(arm9_program(), b"LATENCY TEST")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="path for the generated .nds file")
    args = parser.parse_args()
    args.output.write_bytes(build_rom())
