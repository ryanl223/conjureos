#include "fbcon.h"
#include "font.h"
#include "lib.h"

#define MAX_COLS 240
#define MAX_ROWS 100

static struct limine_framebuffer *fb;
static uint32_t scale, cols, rows, cur_col, cur_row;
static uint32_t fg, bg;
static bool visible = true;
static char cells[MAX_ROWS][MAX_COLS];

static uint32_t rgb(uint8_t r, uint8_t g, uint8_t b) {
    return ((uint32_t)r << fb->red_mask_shift) | ((uint32_t)g << fb->green_mask_shift) |
           ((uint32_t)b << fb->blue_mask_shift);
}

static void draw_cell(uint32_t col, uint32_t row) {
    if (!visible) return;
    char c = cells[row][col];
    const uint8_t *glyph = font8x16[(c >= 32 && c < 127) ? c - 32 : 0];
    uint32_t line[FONT_W * 8];
    uint32_t w = FONT_W * scale;
    uint8_t *dst = (uint8_t *)fb->address + (uint64_t)row * FONT_H * scale * fb->pitch +
                   (uint64_t)col * w * 4;
    for (uint32_t gy = 0; gy < FONT_H; gy++) {
        for (uint32_t gx = 0; gx < FONT_W; gx++) {
            uint32_t color = (glyph[gy] & (0x80 >> gx)) ? fg : bg;
            for (uint32_t s = 0; s < scale; s++) line[gx * scale + s] = color;
        }
        for (uint32_t s = 0; s < scale; s++, dst += fb->pitch) memcpy(dst, line, w * 4);
    }
}

static void clear_screen(void) {
    for (uint64_t y = 0; y < fb->height; y++) {
        uint32_t *p = (uint32_t *)((uint8_t *)fb->address + y * fb->pitch);
        for (uint64_t x = 0; x < fb->width; x++) p[x] = bg;
    }
}

static void redraw(void) {
    for (uint32_t r = 0; r < rows; r++)
        for (uint32_t c = 0; c < cols; c++) draw_cell(c, r);
}

static void newline(void) {
    cur_col = 0;
    if (cur_row + 1 < rows) { cur_row++; return; }
    memmove(cells[0], cells[1], (size_t)(rows - 1) * MAX_COLS);
    memset(cells[rows - 1], ' ', MAX_COLS);
    redraw();
}

void fbcon_init(struct limine_framebuffer *f) {
    if (!f || f->memory_model != LIMINE_FRAMEBUFFER_RGB || f->bpp != 32) return;
    fb = f;
    // Aim for roughly 100 columns whatever the resolution, so that text stays
    // readable on a 4K-class panel.
    scale = fb->width / 800;
    if (scale < 1) scale = 1;
    if (scale > 8) scale = 8;
    cols = fb->width / (FONT_W * scale);
    rows = fb->height / (FONT_H * scale);
    if (cols > MAX_COLS) cols = MAX_COLS;
    if (rows > MAX_ROWS) rows = MAX_ROWS;
    fg = rgb(0xd0, 0xd0, 0xd0);
    bg = rgb(0x10, 0x12, 0x18);
    memset(cells, ' ', sizeof cells);
    clear_screen();
}

void fbcon_show(bool on) {
    visible = on;
    if (!on || !fb) return;
    clear_screen();
    redraw();
}

void fbcon_putc(char c) {
    if (!fb) return;
    switch (c) {
    case '\n': newline(); return;
    case '\r': cur_col = 0; return;
    case '\b':
        if (cur_col > 0) { cur_col--; cells[cur_row][cur_col] = ' '; draw_cell(cur_col, cur_row); }
        return;
    case '\t': do fbcon_putc(' '); while (cur_col % 8); return;
    }
    if (cur_col >= cols) newline();
    cells[cur_row][cur_col] = c;
    draw_cell(cur_col, cur_row);
    cur_col++;
}
