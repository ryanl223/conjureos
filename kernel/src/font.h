#pragma once
#include <stdbool.h>
#include <stdint.h>

#define FONT_W 8
#define FONT_H 16

// Glyphs for ASCII 32..126, one byte per row, most significant bit leftmost.
// Built in, for graphics and for a console with no font file.
extern const uint8_t font8x16[95][FONT_H];

// The font file on the boot volume, made by tools/mkfont.py: the console's
// typeface in several sizes, regular and bold, and a fallback font with a
// glyph for nearly every character there is.
void font_load(const void *data, uint64_t size);

// The sizes the typeface comes in, as the width and height of a character
// in pixels. False when index is past the last.
bool font_size(unsigned index, unsigned *width, unsigned *height);

// Chooses the size text is to be drawn in. False if the file has no such size.
bool font_use(unsigned width, unsigned height);
bool font_has_bold(void);

// A glyph: height rows from the top, each of bytes bytes, leftmost pixel in
// the top bit of the first.
typedef struct {
    const uint8_t *rows;
    uint8_t width, height, bytes;
} glyph_t;

// The glyph for a character: from the size in use if the typeface has it
// (bold, if asked for and there is one), otherwise from the fallback font
// or the built-in one, at their own sizes: the caller scales those. False
// if nothing has it.
bool font_glyph(uint32_t ch, bool bold, glyph_t *out);
