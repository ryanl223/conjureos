#include "gfx.h"
#include "font.h"
#include "lib.h"

#define MAX_SCALE 16

static struct limine_framebuffer *fb;
static unsigned scale, off_x, off_y;
static bool native;     // the screen's pixel layout is already 0xRRGGBB
static bool redraw_all;
static uint32_t back[GFX_W * GFX_H];   // what the game draws into
static uint32_t shown[GFX_W * GFX_H];  // what is on the screen now
static uint32_t line[GFX_W * MAX_SCALE];

bool gfx_init(struct limine_framebuffer *f) {
    if (!f || f->memory_model != LIMINE_FRAMEBUFFER_RGB || f->bpp != 32) return false;
    unsigned sx = f->width / GFX_W, sy = f->height / GFX_H;
    scale = sx < sy ? sx : sy;
    if (scale < 1) return false;
    if (scale > MAX_SCALE) scale = MAX_SCALE;
    off_x = (f->width - GFX_W * scale) / 2;
    off_y = (f->height - GFX_H * scale) / 2;
    native = f->red_mask_shift == 16 && f->green_mask_shift == 8 && f->blue_mask_shift == 0;
    fb = f;
    return true;
}

bool gfx_ready(void) {
    return fb != NULL;
}

unsigned gfx_scale(void) {
    return scale;
}

void gfx_begin(void) {
    for (uint64_t y = 0; y < fb->height; y++) memset((uint8_t *)fb->address + y * fb->pitch, 0, fb->width * 4);
    redraw_all = true;
}

void gfx_clear(uint32_t color) {
    for (unsigned i = 0; i < GFX_W * GFX_H; i++) back[i] = color;
}

void gfx_rect(int x, int y, int w, int h, uint32_t color) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > GFX_W) w = GFX_W - x;
    if (y + h > GFX_H) h = GFX_H - y;
    if (w <= 0 || h <= 0) return;
    for (int row = y; row < y + h; row++) {
        uint32_t *p = &back[row * GFX_W + x];
        for (int i = 0; i < w; i++) p[i] = color;
    }
}

void gfx_text(int x, int y, const char *s, uint32_t color, int size) {
    for (; *s; s++, x += FONT_W * size) {
        if (*s <= 32 || *s >= 127) continue;
        const uint8_t *glyph = font8x16[*s - 32];
        for (int gy = 0; gy < FONT_H; gy++)
            for (int gx = 0; gx < FONT_W; gx++)
                if (glyph[gy] & (0x80 >> gx)) gfx_rect(x + gx * size, y + gy * size, size, size, color);
    }
}

int gfx_text_width(const char *s, int size) {
    return (int)strlen(s) * FONT_W * size;
}

static uint32_t to_screen(uint32_t c) {
    if (native) return c;
    return (((c >> 16) & 0xff) << fb->red_mask_shift) | (((c >> 8) & 0xff) << fb->green_mask_shift) |
           ((c & 0xff) << fb->blue_mask_shift);
}

// Writing to the screen is the expensive part (at 4K it is tens of megabytes
// a frame), so only canvas rows that changed since the last frame are sent.
void gfx_present(void) {
    for (unsigned y = 0; y < GFX_H; y++) {
        const uint32_t *src = &back[y * GFX_W];
        uint32_t *old = &shown[y * GFX_W];
        if (!redraw_all && memcmp(src, old, GFX_W * 4) == 0) continue;
        memcpy(old, src, GFX_W * 4);
        uint32_t *p = line;
        for (unsigned x = 0; x < GFX_W; x++) {
            uint32_t c = to_screen(src[x]);
            for (unsigned s = 0; s < scale; s++) *p++ = c;
        }
        uint8_t *dst = (uint8_t *)fb->address + (uint64_t)(off_y + y * scale) * fb->pitch + off_x * 4;
        for (unsigned s = 0; s < scale; s++, dst += fb->pitch) memcpy(dst, line, GFX_W * scale * 4);
    }
    redraw_all = false;
}
