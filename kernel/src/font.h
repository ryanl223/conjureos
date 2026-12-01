#pragma once
#include <stdint.h>

#define FONT_W 8
#define FONT_H 16

// Glyphs for ASCII 32..126, one byte per row, most significant bit leftmost.
extern const uint8_t font8x16[95][FONT_H];
