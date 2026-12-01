#!/usr/bin/env python3
"""Builds the font file the ConjureOS console loads.

    mkfont.py OUT --terminus terminus-font-X.tar.gz --unifont unifont_all.hex.gz

Two fonts go into it:

  Terminus, the console's typeface, in five sizes (8x16, 10x20, 12x24,
  14x28 and 16x32 pixels a character), each regular and bold. The console
  picks the size that suits the screen.

  GNU Unifont, for every character Terminus has no glyph for: symbols,
  East Asian text, emoji. Its glyphs are 16 pixels tall and 8 or 16 wide,
  and are scaled to the size in use. Characters above U+1FFFF are left
  out; they are rarely seen and would double the size.

The format, little-endian: "CONJFONT", u32 version (2), u32 number of
faces; then 16 bytes per face: u16 width, u16 height, u16 flags (1: bold,
2: the fallback face), u16 zero, u32 glyph count, u32 offset of its index.
An index is 8 bytes per glyph in order of code point: u32 code point, u32
offset of the bitmap. A bitmap is one row after another from the top, each
(width + 7) / 8 bytes, leftmost pixel in the top bit. In the fallback face
a code point with its top bit set has a glyph 16 pixels wide, two bytes a
row; the others are 8 wide.
"""
import argparse, gzip, struct, sys, tarfile

SIZES = (16, 20, 24, 28, 32)
BOLD, FALLBACK = 1, 2


def read_bdf(text):
    """Returns (width, height, {code point: bitmap bytes}) for a BDF font."""
    glyphs, width, height = {}, 0, 0
    lines = iter(text.splitlines())
    for line in lines:
        if line.startswith("FONTBOUNDINGBOX"):
            width, height = (int(x) for x in line.split()[1:3])
        elif line.startswith("ENCODING"):
            code = int(line.split()[1])
            for line in lines:
                if line == "BITMAP":
                    break
            rows = []
            for line in lines:
                if line == "ENDCHAR":
                    break
                rows.append(bytes.fromhex(line))
            if code >= 32 and len(rows) == height and all(len(r) == (width + 7) // 8 for r in rows):
                glyphs[code] = b"".join(rows)
    return width, height, glyphs


def main():
    parser = argparse.ArgumentParser(description="Build the ConjureOS console font.")
    parser.add_argument("out")
    parser.add_argument("--terminus", required=True)
    parser.add_argument("--unifont", required=True)
    args = parser.parse_args()

    faces = []  # (width, height, flags, [(code, bitmap)])
    with tarfile.open(args.terminus) as tar:
        members = {m.name.rsplit("/", 1)[-1]: m for m in tar.getmembers() if m.isfile()}
        for size in SIZES:
            for letter, flags in (("n", 0), ("b", BOLD)):
                name = "ter-u%d%s.bdf" % (size, letter)
                if name not in members:
                    sys.exit("mkfont: %s is not in %s" % (name, args.terminus))
                width, height, glyphs = read_bdf(tar.extractfile(members[name]).read().decode("latin-1"))
                faces.append((width, height, flags, sorted(glyphs.items())))

    fallback = []
    with gzip.open(args.unifont, "rt", encoding="ascii") as f:
        for line in f:
            code, _, bits = line.strip().partition(":")
            if not bits:
                continue
            code = int(code, 16)
            if 0x80 <= code <= 0x1FFFF and len(bits) in (32, 64):
                fallback.append((code | (0x80000000 if len(bits) == 64 else 0), bytes.fromhex(bits)))
    fallback.sort(key=lambda g: g[0] & 0x7FFFFFFF)
    faces.append((8, 16, FALLBACK, fallback))

    position = 16 + 16 * len(faces)
    table, body = bytearray(), bytearray()
    for width, height, flags, glyphs in faces:
        index_at = position + len(body)
        table += struct.pack("<HHHHII", width, height, flags, 0, len(glyphs), index_at)
        bitmap_at = index_at + 8 * len(glyphs)
        index, bitmaps = bytearray(), bytearray()
        for code, bitmap in glyphs:
            index += struct.pack("<II", code, bitmap_at + len(bitmaps))
            bitmaps += bitmap
        body += index + bitmaps
    with open(args.out, "wb") as f:
        f.write(b"CONJFONT" + struct.pack("<II", 2, len(faces)) + table + body)
    print("mkfont: %s: Terminus in %d sizes, %d Unifont glyphs, %.1f MiB"
          % (args.out, len(SIZES), len(fallback), (position + len(body)) / 2**20))


if __name__ == "__main__":
    main()
