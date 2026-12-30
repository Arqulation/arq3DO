#!/usr/bin/env python3
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later
"""Makes kanji.inc, arq3DO's own second ROM: the Japanese characters that games draw their text with.

make.py [NotoSansCJK-Regular.ttc] [FILE for the whole ROM]. The glyphs are Noto Sans CJK's (SIL Open Font License 1.1, OFL.txt).

The ROM is a volume named rom2, laid out as a disc is, with one file, System/Graphics/Fonts/Kanji16.4: a header of
33 words, then the half-width characters (8x16) and the others (16x16), 4 bits a pixel, in the order of their Shift-JIS
codes. It is kept as deflate packs it, with four shades; tdoOwnFont makes the ROM of it."""
import os, struct, sys, zlib
from PIL import Image, ImageDraw, ImageFont

FONT = ImageFont.truetype(sys.argv[1] if len(sys.argv) > 1 else "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 15, index=0)
BLOCK, ROM = 2048, 1 << 20


def glyph(char, width):
    """Its pixels, 0 to 3"""
    image = Image.new("L", (width, 16), 0)
    if char:
        ImageDraw.Draw(image).text((width / 2, 13), char, font=FONT, fill=255, anchor="ms")
    return [(v * 3 + 127) // 255 for v in image.tobytes()]


def place(code):
    """Where a full-width character is among them: 188 to each first byte, none for 85 to 87 and A0 to DF"""
    first, second = code >> 8, code & 255
    second -= second > 127
    if first < 0x88:
        return 188 * (first - 0x81) + second - 0x40
    return 188 * (first - (0x88 if first < 0xA0 else 0xC8)) + second - 0x40 + 658


def character(*code):
    try:
        return bytes(code).decode("shift_jis")
    except UnicodeDecodeError:
        return None


full = {}
for first in [*range(0x81, 0x85), *range(0x88, 0xA0), *range(0xE0, 0xEB)]:
    for second in [*range(0x40, 0x7F), *range(0x80, 0xFD)]:
        if first != 0x88 or second >= 0x9F:
            at = place(first << 8 | second)
            assert at >= 0 and at not in full
            full[at] = glyph(character(first, second), 16)
count = max(full) + 1
half = [glyph(character(c) if c != 0xA0 else None, 8) for c in [*range(0x20, 0x7F), *range(0xA0, 0xE0)]]
pixels = [p for g in half for p in g] + [p for i in range(count) for p in full.get(i, [0] * 256)]

header = [0] * 33
header[7:11] = 16, 16, 4, 4                      # width, height, bits a pixel, bits of shade
header[12:16] = 0x20, 0xDF, 0x8140, 0xEAFC       # the first and last codes, half-width and full-width
header[16:18] = len(half), count
header[22:24] = 132, 132 + len(half) * 64        # where their glyphs are
size = 132 + len(pixels) // 2


def folder(name, kind, bytes_, block, last=0xC0000000):
    entry = struct.pack(">I4x4sIIIII32sII", last | (7 if kind == b"*dir" else 2), kind, BLOCK, bytes_, -(-bytes_ // BLOCK), 1, 0, name, 0, block)
    return (struct.pack(">iiIII", -1, -1, 0, 20 + len(entry), 20) + entry).ljust(BLOCK, b"\0")


label = struct.pack(">B5sBB32s32s15I", 1, b"\x5A" * 5, 1, 0, b"arq3DO", b"rom2", 0x61335244, BLOCK, ROM // BLOCK, 0x61335245, 1, BLOCK, 0, *[1] * 8)
volume = label.ljust(BLOCK, b"\0")
for i, name in enumerate([b"System", b"Graphics", b"Fonts"]):
    volume += folder(name, b"*dir", BLOCK, i + 2)
volume += folder(b"Kanji16.4", b"    ", size, 5)
volume += struct.pack(">33I", *header)
assert len(volume) + len(pixels) // 2 <= ROM
packed = zlib.compress(volume + bytes(pixels[i] << 6 | pixels[i + 1] << 4 | pixels[i + 2] << 2 | pixels[i + 3] for i in range(0, len(pixels), 4)), 9)

with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "kanji.inc"), "w") as out:
    out.write("// Made by make.py from Noto Sans CJK (Copyright 2014-2021 Adobe, SIL Open Font License 1.1: OFL.txt)\n")
    for i in range(0, len(packed), 32):
        out.write(",".join(map(str, packed[i:i + 32])) + ",\n")
if len(sys.argv) > 2:
    whole = volume + bytes((pixels[i] * 5) << 4 | pixels[i + 1] * 5 for i in range(0, len(pixels), 2))
    open(sys.argv[2], "wb").write(whole.ljust(ROM, b"\xFF"))
print(f"{count} + {len(half)} characters, {len(packed)} bytes packed; the volume's start is {len(volume)}")
