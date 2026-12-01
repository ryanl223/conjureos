#!/usr/bin/env python3
"""Converts GNU Unifont's .hex file into the font file the ConjureOS console loads.

    mkfont.py unifont_all.hex.gz OUT

Unifont has a glyph for every character in Unicode's Basic Multilingual
Plane and most beyond, each 16 pixels tall and 8 or 16 wide. The console
keeps its own font for ASCII and takes everything else from this file:
box-drawing and block characters, symbols, accented letters, and (two cells
wide) East Asian characters and emoji. Characters above U+1FFFF are left
out; they are rarely seen and would double the size.

The format, little-endian: "CONJFONT", u32 glyph count, u32 zero; then one
8-byte entry per glyph in order of code point: u32 code point, with the top
bit set if the glyph is 16 pixels wide, and u32 offset of its bitmap from
the start of the file. A bitmap is 16 rows from the top, each one byte (8
wide) or two (16 wide, left byte first), leftmost pixel in the top bit.
"""
import gzip, struct, sys

LAST = 0x1FFFF


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    glyphs = []
    opener = gzip.open if sys.argv[1].endswith(".gz") else open
    with opener(sys.argv[1], "rt", encoding="ascii") as f:
        for line in f:
            code, _, bits = line.strip().partition(":")
            if not bits:
                continue
            code = int(code, 16)
            if code < 0x80 or code > LAST or len(bits) not in (32, 64):
                continue
            glyphs.append((code, bytes.fromhex(bits)))
    glyphs.sort()
    offset = 16 + 8 * len(glyphs)
    index, data = bytearray(), bytearray()
    for code, bitmap in glyphs:
        index += struct.pack("<II", code | (0x80000000 if len(bitmap) == 32 else 0), offset + len(data))
        data += bitmap
    with open(sys.argv[2], "wb") as f:
        f.write(b"CONJFONT" + struct.pack("<II", len(glyphs), 0) + index + data)
    print("mkfont: %s: %d glyphs, %.1f MiB" % (sys.argv[2], len(glyphs), (offset + len(data)) / 2**20))


if __name__ == "__main__":
    main()
