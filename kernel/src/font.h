#pragma once
#include <stdbool.h>
#include <stdint.h>

#define FONT_W 8
#define FONT_H 16

// Glyphs for ASCII 32..126, one byte per row, most significant bit leftmost.
extern const uint8_t font8x16[95][FONT_H];

// The rest of Unicode comes from a font file on the boot volume, made by
// tools/mkfont.py. Without one, only ASCII has glyphs.
void font_load(const void *data, uint64_t size);

// The bitmap for a character: FONT_H rows from the top, each one byte, or
// two if *wide comes back true (a glyph 16 pixels wide), leftmost pixel in
// the top bit. NULL if there is no glyph for it.
const uint8_t *font_glyph(uint32_t ch, bool *wide);
