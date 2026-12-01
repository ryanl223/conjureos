#pragma once
#include <limine.h>
#include <stdbool.h>
#include <stdint.h>

// Games draw into a fixed 640x400 canvas. gfx_present() puts it on the real
// screen, scaled up by a whole factor and centred. Colours are 0xRRGGBB.
#define GFX_W 640
#define GFX_H 400

// False if the screen cannot be used (no framebuffer, or an unusual format).
bool gfx_init(struct limine_framebuffer *fb);

bool gfx_ready(void);  // gfx_init() has succeeded

// Blanks the whole screen; call when taking it over from the text console.
void gfx_begin(void);

void gfx_clear(uint32_t color);
void gfx_rect(int x, int y, int w, int h, uint32_t color);  // filled, clipped to the canvas
void gfx_text(int x, int y, const char *s, uint32_t color, int size);  // 8x16 font times size
int gfx_text_width(const char *s, int size);
void gfx_present(void);

unsigned gfx_scale(void);  // how many screen pixels one canvas pixel covers, per side
