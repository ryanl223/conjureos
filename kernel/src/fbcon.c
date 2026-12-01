#include "fbcon.h"
#include "font.h"
#include "lib.h"

#define MAX_COLS 240
#define MAX_ROWS 100
#define MAX_FONT_W 16
#define MAX_FONT_H 32
#define MAX_SCALE  4
#define COLUMNS_WANTED 160  // what the choice of text size aims for
#define MAX_PARAMS 24

#define DEFAULT_FG 0xd0d0d0
#define DEFAULT_BG 0x101218

// What a cell can be besides its character and colours. The last three are
// bookkeeping: the two halves of a character two cells wide, and (only in
// the record of what is on the screen) the cursor being drawn there.
enum { BOLD = 1, DIM = 2, UNDERLINE = 4, INVERSE = 8, STRIKE = 16, WIDE = 32, WIDE_REST = 64, CURSOR = 128 };

typedef struct {
    uint32_t ch;
    uint32_t fg, bg;  // 0xRRGGBB
    uint8_t attr;
} cell_t;

static struct limine_framebuffer *fb;
static uint32_t scale = 1, cols = 80, rows = 25;
static uint32_t font_w = FONT_W, font_h = FONT_H;  // a character, in the font's pixels; each is drawn scale by scale
static uint32_t origin_x, origin_y;                // where the text starts: there is a margin all round
static bool visible = true;

// The text: a main screen, and the alternate one full-screen programs
// switch to so that what was there before comes back when they leave.
// "shown" is what has actually been drawn, so that only cells that differ
// are drawn again.
static cell_t main_screen[MAX_ROWS][MAX_COLS], alt_screen[MAX_ROWS][MAX_COLS], shown[MAX_ROWS][MAX_COLS];
static cell_t (*cells)[MAX_COLS] = main_screen;
static uint16_t dirty_from[MAX_ROWS], dirty_to[MAX_ROWS];  // per row, the columns that may need drawing
static uint32_t shown_cursor_row, shown_cursor_col;

// The cursor and the "pen" new text is written with.
static uint32_t cur_col, cur_row;  // cur_col == cols: the line is full, and the next character wraps
static uint32_t pen_fg = DEFAULT_FG, pen_bg = DEFAULT_BG;
static uint8_t pen_attr;
static struct { uint32_t col, row, fg, bg; uint8_t attr; } saved, saved_main;
static uint32_t region_top, region_bottom;  // the rows that scroll, inclusive
static bool application_keys, cursor_hidden, no_wrap, line_drawing;
static uint32_t last_char = ' ';

// The parser.
static enum { TEXT, ESCAPE, CONTROL, COMMAND, STRING, CHARSET } state;
static uint32_t params[MAX_PARAMS];
static bool joined[MAX_PARAMS];  // this parameter followed a colon rather than a semicolon
static unsigned nparams;
static char marker, intermediate;  // "ESC [ ?" and the like; "ESC [ ... SP q" and the like
static char command[64];           // an "ESC ]" command, as far as it fits
static unsigned command_len;
static bool string_escape;         // ESC seen inside a string: a backslash would end it
static char charset_slot;          // which of the four character-set slots is being filled
static uint32_t utf_char;
static int utf_more;

static void (*reply_to)(const char *text, size_t len);

void fbcon_set_reply(void (*reply)(const char *text, size_t len)) {
    reply_to = reply;
}

bool fbcon_application_keys(void) {
    return application_keys;
}

// ---- drawing ----

static void mark(uint32_t row, uint32_t from, uint32_t to) {
    if (row >= rows) return;
    if (to > cols) to = cols;
    if (dirty_from[row] >= dirty_to[row]) {
        dirty_from[row] = (uint16_t)from;
        dirty_to[row] = (uint16_t)to;
    } else {
        if (from < dirty_from[row]) dirty_from[row] = (uint16_t)from;
        if (to > dirty_to[row]) dirty_to[row] = (uint16_t)to;
    }
}

static void mark_rows(uint32_t from, uint32_t to) {
    for (uint32_t r = from; r <= to && r < rows; r++) mark(r, 0, cols);
}

static uint32_t pixel(uint32_t color) {
    return ((color >> 16 & 0xff) << fb->red_mask_shift) | ((color >> 8 & 0xff) << fb->green_mask_shift) |
           ((color & 0xff) << fb->blue_mask_shift);
}

// Two colours mixed: weight/4 of the first and the rest of the second.
static uint32_t mix(uint32_t a, uint32_t b, uint32_t weight) {
    uint32_t out = 0;
    for (int shift = 0; shift < 24; shift += 8)
        out |= (((a >> shift & 0xff) * weight + (b >> shift & 0xff) * (4 - weight)) / 4) << shift;
    return out;
}

// Shown where no font has anything for a character.
static const uint8_t missing_glyph[FONT_H] = {0, 0, 0, 0x7e, 0x42, 0x42, 0x42, 0x42, 0x42, 0x42, 0x42, 0x42, 0x7e, 0, 0, 0};

// The cell being drawn, one byte a pixel, before it is scaled and coloured.
static uint8_t ink[MAX_FONT_H][2 * MAX_FONT_W];

static void ink_box(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    for (uint32_t y = y0; y < y1 && y < MAX_FONT_H; y++)
        for (uint32_t x = x0; x < x1 && x < 2 * MAX_FONT_W; x++) ink[y][x] = 1;
}

// Some characters the console draws itself instead of taking from a font,
// so that at any size lines meet from cell to cell, blocks fill exactly
// their share of the cell, and shading is a flat tint rather than a
// pattern of dots. For shading, *shade says how much (in quarters) of the
// cell's colour is ink. Returns false for every other character.
static bool draw_own(uint32_t ch, uint32_t w, uint32_t h, uint32_t *shade) {
    uint32_t t = w / 8 ? w / 8 : 1, cx = w / 2, cy = h / 2, r = w / 4;

    // Light lines: which arms the character has (1 up, 2 down, 4 left,
    // 8 right), and 16 for a rounded corner.
    int arms = -1;
    switch (ch) {
    case 0x2500: arms = 12; break; case 0x2502: arms = 3; break;
    case 0x250c: arms = 10; break; case 0x2510: arms = 6; break; case 0x2514: arms = 9; break; case 0x2518: arms = 5; break;
    case 0x251c: arms = 11; break; case 0x2524: arms = 7; break; case 0x252c: arms = 14; break; case 0x2534: arms = 13; break;
    case 0x253c: arms = 15; break;
    case 0x256d: arms = 26; break; case 0x256e: arms = 22; break; case 0x2570: arms = 25; break; case 0x256f: arms = 21; break;
    }
    if (arms >= 0) {
        bool up = arms & 1, down = arms & 2, left = arms & 4, right = arms & 8;
        if (arms & 16) {  // one arm each way, joined by a short diagonal
            if (up) ink_box(cx, 0, cx + t, cy - r + t);
            if (down) ink_box(cx, cy + r, cx + t, h);
            if (left) ink_box(0, cy, cx - r + t, cy + t);
            if (right) ink_box(cx + r, cy, w, cy + t);
            for (uint32_t k = 1; k < r; k++) {
                uint32_t x = right ? cx + k : cx - k, y = down ? cy + (r - k) : cy - (r - k);
                ink_box(x, y, x + t, y + t);
            }
        } else {
            if (up) ink_box(cx, 0, cx + t, cy + t);
            if (down) ink_box(cx, cy, cx + t, h);
            if (left) ink_box(0, cy, cx + t, cy + t);
            if (right) ink_box(cx, cy, w, cy + t);
        }
        return true;
    }
    if (ch == 0x254c || ch == 0x2504 || ch == 0x2508) {  // dashed lines, across
        for (uint32_t x = 0; x < w; x++)
            if (x % (w / 2) >= t) ink_box(x, cy, x + 1, cy + t);
        return true;
    }
    if (ch == 0x254e || ch == 0x2506 || ch == 0x250a) {  // and down
        for (uint32_t y = 0; y < h; y++)
            if (y % (h / 4) >= t) ink_box(cx, y, cx + t, y + 1);
        return true;
    }

    // Blocks: a number of eighths from the bottom or the left, the halves,
    // and the quarters in every combination.
    if (ch >= 0x2581 && ch <= 0x2588) { ink_box(0, h - h * (ch - 0x2580) / 8, w, h); return true; }
    if (ch >= 0x2589 && ch <= 0x258f) { ink_box(0, 0, w * (0x2590 - ch) / 8, h); return true; }
    if (ch == 0x2580) { ink_box(0, 0, w, h / 2); return true; }
    if (ch == 0x2590) { ink_box(w / 2, 0, w, h); return true; }
    if (ch == 0x2594) { ink_box(0, 0, w, h / 8); return true; }
    if (ch == 0x2595) { ink_box(w - w / 8, 0, w, h); return true; }
    if (ch >= 0x2596 && ch <= 0x259f) {
        // Which quarters: 1 upper left, 2 upper right, 4 lower left, 8 lower right.
        static const uint8_t quarters[10] = {4, 8, 1, 13, 9, 7, 11, 2, 6, 14};
        uint8_t q = quarters[ch - 0x2596];
        if (q & 1) ink_box(0, 0, w / 2, h / 2);
        if (q & 2) ink_box(w / 2, 0, w, h / 2);
        if (q & 4) ink_box(0, h / 2, w / 2, h);
        if (q & 8) ink_box(w / 2, h / 2, w, h);
        return true;
    }
    if (ch >= 0x2591 && ch <= 0x2593) {
        *shade = ch - 0x2590;
        return true;
    }

    // A dot, filled or hollow, large enough to read as a marker.
    if (ch == 0x25cf || ch == 0x25cb) {
        int outer = (int)(w * 3 / 4), inner = outer - 2 * (int)t - 1;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                int dx = 2 * (int)x + 1 - (int)w, dy = 2 * (int)y + 1 - (int)h, d = dx * dx + dy * dy;
                if (d <= outer * outer && (ch == 0x25cf || d > inner * inner)) ink[y][x] = 1;
            }
        return true;
    }
    return false;
}

// Fits a glyph to a space of w by h pixels. One of the right size is
// copied; any other is stretched or squeezed, a pixel of the result being
// inked if any of the glyph's pixels under it is.
static void draw_glyph(const glyph_t *g, uint32_t x0, uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; y++) {
        uint32_t sy0 = y * g->height / h, sy1 = g->height > h ? ((y + 1) * g->height + h - 1) / h : sy0 + 1;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t sx0 = x * g->width / w, sx1 = g->width > w ? ((x + 1) * g->width + w - 1) / w : sx0 + 1;
            for (uint32_t sy = sy0; sy < sy1 && !ink[y][x0 + x]; sy++)
                for (uint32_t sx = sx0; sx < sx1; sx++)
                    if (g->rows[sy * g->bytes + sx / 8] & (0x80 >> (sx % 8))) {
                        ink[y][x0 + x] = 1;
                        break;
                    }
        }
    }
}

// Draws one cell as it should now look, or both cells of a wide character.
static void draw(uint32_t row, uint32_t col, cell_t c) {
    uint32_t fg = c.fg, bg = c.bg;
    if ((c.attr & BOLD) && !font_has_bold()) fg = mix(0xffffff, fg, 1);  // with no bold face, bold is brighter
    if (c.attr & DIM) fg = mix(fg, bg, 2);
    if (!(c.attr & INVERSE) != !(c.attr & CURSOR)) {
        uint32_t t = fg;
        fg = bg, bg = t;
    }
    uint32_t span = (c.attr & WIDE) && col + 1 < cols ? 2 : 1, w = span * font_w, h = font_h, shade = 0;
    memset(ink, 0, sizeof ink);
    if (span == 1 && draw_own(c.ch, w, h, &shade)) {
        if (shade) bg = mix(fg, bg, shade);
    } else {
        glyph_t g;
        if (!font_glyph(c.ch, c.attr & BOLD, &g)) g = (glyph_t){missing_glyph, FONT_W, FONT_H, 1};
        // A glyph meant for one cell, in the two cells of a wide
        // character, sits in the middle at its usual width.
        if (span == 2 && g.width * h <= font_w * g.height) draw_glyph(&g, font_w / 2, font_w, h);
        else draw_glyph(&g, 0, w, h);
    }
    if (c.attr & UNDERLINE) ink_box(0, h - h / 8, w, h - h / 8 + (h / 16 ? h / 16 : 1));
    if (c.attr & STRIKE) ink_box(0, h / 2, w, h / 2 + (h / 16 ? h / 16 : 1));

    static uint32_t line[2 * MAX_FONT_W * MAX_SCALE];
    uint32_t paper = pixel(bg), pen = pixel(fg);
    uint8_t *dst = (uint8_t *)fb->address + (uint64_t)(origin_y + row * font_h * scale) * fb->pitch + (uint64_t)(origin_x + col * font_w * scale) * 4;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++)
            for (uint32_t s = 0; s < scale; s++) line[x * scale + s] = ink[y][x] ? pen : paper;
        for (uint32_t s = 0; s < scale; s++, dst += fb->pitch) memcpy(dst, line, (size_t)w * scale * 4);
    }
}

static bool same(cell_t a, cell_t b) {
    return a.ch == b.ch && a.fg == b.fg && a.bg == b.bg && a.attr == b.attr;
}

// Brings the screen up to date with the text.
static void flush(void) {
    if (!fb || !visible) return;
    uint32_t cursor_col = cur_col < cols ? cur_col : cols - 1;
    mark(shown_cursor_row, shown_cursor_col ? shown_cursor_col - 1 : 0, shown_cursor_col + 2);
    mark(cur_row, cursor_col ? cursor_col - 1 : 0, cursor_col + 2);
    shown_cursor_row = cur_row, shown_cursor_col = cursor_col;
    for (uint32_t r = 0; r < rows; r++) {
        for (uint32_t c = dirty_from[r]; c < dirty_to[r]; c++) {
            // The right half of a wide character is drawn with its left half.
            uint32_t at = (cells[r][c].attr & WIDE_REST) && c > 0 ? c - 1 : c;
            cell_t want = cells[r][at];
            bool pair = (want.attr & WIDE) && at + 1 < cols;
            if (!cursor_hidden && r == cur_row && (cursor_col == at || (pair && cursor_col == at + 1))) want.attr |= CURSOR;
            if (same(want, shown[r][at])) continue;
            draw(r, at, want);
            shown[r][at] = want;
            if (pair) shown[r][at + 1] = (cell_t){0, 0, 0, 0xff};  // never matches: whatever goes here next is drawn
        }
        dirty_from[r] = dirty_to[r] = 0;
    }
}

static void repaint(void) {
    if (!fb) return;
    for (uint64_t y = 0; y < fb->height; y++) {
        uint32_t *p = (uint32_t *)((uint8_t *)fb->address + y * fb->pitch);
        for (uint64_t x = 0; x < fb->width; x++) p[x] = pixel(DEFAULT_BG);
    }
    for (uint32_t r = 0; r < rows; r++)
        for (uint32_t c = 0; c < cols; c++) shown[r][c] = (cell_t){' ', DEFAULT_FG, DEFAULT_BG, 0};
    mark_rows(0, rows - 1);
    flush();
}

// ---- the text ----

static cell_t blank(void) {
    return (cell_t){' ', pen_fg, pen_bg, 0};  // erasing leaves the current background colour
}

// Writes a cell, taking care not to leave half of a wide character behind.
static void set_cell(uint32_t row, uint32_t col, cell_t c) {
    cell_t *old = &cells[row][col];
    if ((old->attr & WIDE_REST) && col > 0) cells[row][col - 1] = blank(), mark(row, col - 1, col);
    if ((old->attr & WIDE) && col + 1 < cols) cells[row][col + 1] = blank(), mark(row, col + 1, col + 2);
    *old = c;
    mark(row, col, col + 1);
}

static void erase(uint32_t row, uint32_t from, uint32_t to) {
    for (uint32_t c = from; c < to && c < cols; c++) set_cell(row, c, blank());
}

// Moves the lines of rows top..bottom up (or down) by n, blanking the gap.
static void scroll(uint32_t top, uint32_t bottom, uint32_t n, bool up) {
    if (top > bottom || bottom >= rows) return;
    uint32_t height = bottom - top + 1;
    if (n > height) n = height;
    size_t row_size = sizeof cells[0];
    if (up) memmove(cells[top], cells[top + n], (height - n) * row_size);
    else memmove(cells[top + n], cells[top], (height - n) * row_size);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t r = up ? bottom - i : top + i;
        for (uint32_t c = 0; c < cols; c++) cells[r][c] = blank();
    }
    mark_rows(top, bottom);
}

static void line_feed(void) {
    if (cur_row == region_bottom) scroll(region_top, region_bottom, 1, true);
    else if (cur_row + 1 < rows) cur_row++;
}

static void reverse_line_feed(void) {
    if (cur_row == region_top) scroll(region_top, region_bottom, 1, false);
    else if (cur_row > 0) cur_row--;
}

// How many cells a character takes: none for marks that combine with the
// one before (which are not drawn), two for East Asian wide characters and
// emoji, one for everything else.
static int width_of(uint32_t ch) {
    if (ch < 0x300) return 1;
    if ((ch >= 0x300 && ch <= 0x36f) || (ch >= 0x1ab0 && ch <= 0x1aff) || (ch >= 0x1dc0 && ch <= 0x1dff) ||
        (ch >= 0x200b && ch <= 0x200f) || (ch >= 0x2028 && ch <= 0x202e) || (ch >= 0x2060 && ch <= 0x2064) ||
        (ch >= 0x20d0 && ch <= 0x20ff) || (ch >= 0xfe00 && ch <= 0xfe0f) || (ch >= 0xfe20 && ch <= 0xfe2f) || ch == 0xfeff ||
        (ch >= 0xe0100 && ch <= 0xe01ef))
        return 0;
    if ((ch >= 0x1100 && ch <= 0x115f) || (ch >= 0x2e80 && ch <= 0x303e) || (ch >= 0x3041 && ch <= 0x33ff) ||
        (ch >= 0x3400 && ch <= 0x4dbf) || (ch >= 0x4e00 && ch <= 0x9fff) || (ch >= 0xa000 && ch <= 0xa4cf) ||
        (ch >= 0xac00 && ch <= 0xd7a3) || (ch >= 0xf900 && ch <= 0xfaff) || (ch >= 0xfe30 && ch <= 0xfe4f) ||
        (ch >= 0xff00 && ch <= 0xff60) || (ch >= 0xffe0 && ch <= 0xffe6) || (ch >= 0x1f300 && ch <= 0x1f64f) ||
        (ch >= 0x1f680 && ch <= 0x1f6ff) || (ch >= 0x1f900 && ch <= 0x1f9ff) || (ch >= 0x1fa70 && ch <= 0x1faff) ||
        (ch >= 0x20000 && ch <= 0x3fffd))
        return 2;
    return 1;
}

// The characters 0x60..0x7e stand for when a program has selected the "line
// drawing" character set, the old way to draw boxes.
static const uint16_t line_chars[31] = {
    0x25c6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0x00b0, 0x00b1, 0x2424, 0x240b, 0x2518, 0x2510, 0x250c, 0x2514, 0x253c, 0x23ba,
    0x23bb, 0x2500, 0x23bc, 0x23bd, 0x251c, 0x2524, 0x2534, 0x252c, 0x2502, 0x2264, 0x2265, 0x03c0, 0x2260, 0x00a3, 0x00b7,
};

static void put_char(uint32_t ch) {
    if (line_drawing && ch >= 0x60 && ch <= 0x7e) ch = line_chars[ch - 0x60];
    int width = width_of(ch);
    if (!width) return;
    if (cur_col + (uint32_t)width > cols) {
        if (no_wrap) {
            cur_col = cols - (uint32_t)width;
        } else {
            cur_col = 0;
            line_feed();
        }
    }
    set_cell(cur_row, cur_col, (cell_t){ch, pen_fg, pen_bg, (uint8_t)(pen_attr | (width == 2 ? WIDE : 0))});
    if (width == 2) set_cell(cur_row, cur_col + 1, (cell_t){' ', pen_fg, pen_bg, (uint8_t)(pen_attr | WIDE_REST)});
    // set_cell on the second half blanked the first as a stray half: put it back.
    if (width == 2) cells[cur_row][cur_col] = (cell_t){ch, pen_fg, pen_bg, (uint8_t)(pen_attr | WIDE)};
    cur_col += (uint32_t)width;
    last_char = ch;
}

// ---- colours ----

static const uint32_t basic_colors[16] = {
    0x1c1f26, 0xe06c75, 0x98c379, 0xe5c07b, 0x61afef, 0xc678dd, 0x56b6c2, 0xd0d0d0,
    0x5c6370, 0xff7b86, 0xb1e18b, 0xf5d08b, 0x79c0ff, 0xd98cf0, 0x6bd7e4, 0xffffff,
};

// The 256-colour palette: the 16 above, a 6x6x6 colour cube, 24 greys.
static uint32_t indexed_color(uint32_t n) {
    static const uint8_t level[6] = {0, 95, 135, 175, 215, 255};
    if (n < 16) return basic_colors[n];
    if (n < 232) {
        n -= 16;
        return (uint32_t)level[n / 36] << 16 | (uint32_t)level[n / 6 % 6] << 8 | level[n % 6];
    }
    uint32_t grey = 8 + 10 * (n > 255 ? 23 : n - 232);
    return grey << 16 | grey << 8 | grey;
}

// "38 ; 5 ; n" or "38 ; 2 ; r ; g ; b" (and the forms with colons, which
// may have an empty extra field before the red). Returns how many
// parameters after the 38 it used.
static unsigned extended_color(unsigned i, uint32_t *out) {
    if (i + 1 >= nparams) return 0;
    if (params[i + 1] == 5 && i + 2 < nparams) {
        *out = indexed_color(params[i + 2]);
        return 2;
    }
    if (params[i + 1] == 2) {
        unsigned linked = 0;  // how many following parameters hang on by colons
        while (i + 1 + linked < nparams && joined[i + 1 + linked]) linked++;
        unsigned first = i + 2 + (linked >= 5 ? 1 : 0);
        if (first + 2 < nparams) *out = (params[first] & 0xff) << 16 | (params[first + 1] & 0xff) << 8 | (params[first + 2] & 0xff);
        return linked >= 5 ? 5 : 4;
    }
    return 1;
}

static void set_attributes(void) {
    if (!nparams) nparams = 1;  // "ESC [ m" means reset
    for (unsigned i = 0; i < nparams; i++) {
        uint32_t p = params[i];
        switch (p) {
        case 0: pen_fg = DEFAULT_FG, pen_bg = DEFAULT_BG, pen_attr = 0; break;
        case 1: pen_attr |= BOLD; break;
        case 2: pen_attr |= DIM; break;
        case 4:  // underline, possibly with a style: "4:0" is none
            if (i + 1 < nparams && joined[i + 1]) {
                i++;
                if (params[i]) pen_attr |= UNDERLINE;
                else pen_attr &= (uint8_t)~UNDERLINE;
            } else {
                pen_attr |= UNDERLINE;
            }
            break;
        case 21: pen_attr |= UNDERLINE; break;
        case 7: pen_attr |= INVERSE; break;
        case 9: pen_attr |= STRIKE; break;
        case 22: pen_attr &= (uint8_t)~(BOLD | DIM); break;
        case 24: pen_attr &= (uint8_t)~UNDERLINE; break;
        case 27: pen_attr &= (uint8_t)~INVERSE; break;
        case 29: pen_attr &= (uint8_t)~STRIKE; break;
        case 38: i += extended_color(i, &pen_fg); break;
        case 48: i += extended_color(i, &pen_bg); break;
        case 58: { uint32_t unused; i += extended_color(i, &unused); break; }  // underline colour
        case 39: pen_fg = DEFAULT_FG; break;
        case 49: pen_bg = DEFAULT_BG; break;
        default:
            if (p >= 30 && p <= 37) pen_fg = basic_colors[p - 30];
            else if (p >= 40 && p <= 47) pen_bg = basic_colors[p - 40];
            else if (p >= 90 && p <= 97) pen_fg = basic_colors[p - 90 + 8];
            else if (p >= 100 && p <= 107) pen_bg = basic_colors[p - 100 + 8];
        }
    }
}

// ---- control sequences ----

static void answer(const char *text) {
    if (reply_to) reply_to(text, strlen(text));
}

static void save_cursor(void) {
    saved.col = cur_col, saved.row = cur_row, saved.fg = pen_fg, saved.bg = pen_bg, saved.attr = pen_attr;
}

static void restore_cursor(void) {
    cur_col = saved.col < cols ? saved.col : cols - 1;
    cur_row = saved.row < rows ? saved.row : rows - 1;
    pen_fg = saved.fg, pen_bg = saved.bg, pen_attr = saved.attr;
}

static void use_alternate(bool on) {
    if ((cells == alt_screen) == on) return;
    if (on) {
        saved_main.col = cur_col, saved_main.row = cur_row, saved_main.fg = pen_fg, saved_main.bg = pen_bg, saved_main.attr = pen_attr;
        cells = alt_screen;
        for (uint32_t r = 0; r < rows; r++)
            for (uint32_t c = 0; c < cols; c++) cells[r][c] = (cell_t){' ', DEFAULT_FG, DEFAULT_BG, 0};
    } else {
        cells = main_screen;
        cur_col = saved_main.col, cur_row = saved_main.row, pen_fg = saved_main.fg, pen_bg = saved_main.bg, pen_attr = saved_main.attr;
    }
    region_top = 0, region_bottom = rows - 1;
    mark_rows(0, rows - 1);
}

static void set_mode(uint32_t mode, bool on) {
    switch (mode) {
    case 1: application_keys = on; break;
    case 7: no_wrap = !on; break;
    case 25: cursor_hidden = !on; break;
    case 47: case 1047: case 1049: use_alternate(on); break;
    // Mouse reporting, bracketed paste, focus events, synchronised updates
    // and the rest are accepted without effect.
    }
}

void fbcon_reset_modes(void) {
    use_alternate(false);
    application_keys = cursor_hidden = no_wrap = line_drawing = false;
    pen_fg = DEFAULT_FG, pen_bg = DEFAULT_BG, pen_attr = 0;
    region_top = 0, region_bottom = rows - 1;
    state = TEXT;
    utf_more = 0;
    flush();
}

static void control_sequence(char final) {
    char text[48];
    uint32_t p0 = params[0], p1 = nparams > 1 ? params[1] : 0;
    uint32_t n = p0 ? p0 : 1;

    if (intermediate) {
        // "ESC [ ? n $ p" asks whether a mode is on; "not known" is a safe answer.
        if (intermediate == '$' && final == 'p' && marker == '?') {
            ksnprintf(text, sizeof text, "\x1b[?%u;0$y", p0);
            answer(text);
        }
        return;  // cursor shape and other refinements
    }
    if (marker == '?') {
        if (final == 'h' || final == 'l')
            for (unsigned i = 0; i < (nparams ? nparams : 1); i++) set_mode(params[i], final == 'h');
        return;
    }
    if (marker == '>') {
        if (final == 'c') answer("\x1b[>0;10;1c");                 // which terminal: a plain VT100-alike
        if (final == 'q') answer("\x1bP>|ConjureOS console\x1b\\");  // its name
        return;
    }
    if (marker) return;

    if (cur_col >= cols && final != 'm' && final != 'n' && final != 'h' && final != 'l') cur_col = cols - 1;  // a pending wrap is cancelled by movement
    switch (final) {
    case 'A': cur_row = cur_row > n ? cur_row - n : 0; break;
    case 'B': case 'e': cur_row = cur_row + n < rows ? cur_row + n : rows - 1; break;
    case 'C': case 'a': cur_col = cur_col + n < cols ? cur_col + n : cols - 1; break;
    case 'D': cur_col = cur_col > n ? cur_col - n : 0; break;
    case 'E': cur_col = 0; cur_row = cur_row + n < rows ? cur_row + n : rows - 1; break;
    case 'F': cur_col = 0; cur_row = cur_row > n ? cur_row - n : 0; break;
    case 'G': case '\x60': cur_col = n - 1 < cols ? n - 1 : cols - 1; break;
    case 'd': cur_row = n - 1 < rows ? n - 1 : rows - 1; break;
    case 'H': case 'f':  // row ; column, both from 1
        cur_row = n - 1 < rows ? n - 1 : rows - 1;
        cur_col = (p1 ? p1 : 1) - 1 < cols ? (p1 ? p1 : 1) - 1 : cols - 1;
        break;
    case 'I': cur_col = (cur_col / 8 + n) * 8 < cols ? (cur_col / 8 + n) * 8 : cols - 1; break;
    case 'Z': cur_col = cur_col / 8 >= n ? (cur_col - 1) / 8 * 8 : 0; break;
    case 'J':  // erase in display: 0 to the end, 1 from the start, 2 or 3 everything
        if (p0 == 0) {
            erase(cur_row, cur_col, cols);
            for (uint32_t r = cur_row + 1; r < rows; r++) erase(r, 0, cols);
        } else if (p0 == 1) {
            for (uint32_t r = 0; r < cur_row; r++) erase(r, 0, cols);
            erase(cur_row, 0, cur_col + 1);
        } else {
            for (uint32_t r = 0; r < rows; r++) erase(r, 0, cols);
        }
        break;
    case 'K':  // erase in line, the same three ways
        if (p0 == 0) erase(cur_row, cur_col, cols);
        else if (p0 == 1) erase(cur_row, 0, cur_col + 1);
        else erase(cur_row, 0, cols);
        break;
    case 'L':  // insert lines at the cursor, pushing the rest of the region down
        if (cur_row >= region_top && cur_row <= region_bottom) scroll(cur_row, region_bottom, n, false);
        break;
    case 'M':  // delete lines
        if (cur_row >= region_top && cur_row <= region_bottom) scroll(cur_row, region_bottom, n, true);
        break;
    case '@': case 'P': {  // insert blanks, or delete characters, in the line
        if (n > cols - cur_col) n = cols - cur_col;
        cell_t *line = cells[cur_row];
        if (final == '@') memmove(&line[cur_col + n], &line[cur_col], (cols - cur_col - n) * sizeof(cell_t));
        else memmove(&line[cur_col], &line[cur_col + n], (cols - cur_col - n) * sizeof(cell_t));
        for (uint32_t i = 0; i < n; i++) line[final == '@' ? cur_col + i : cols - 1 - i] = blank();
        mark(cur_row, cur_col, cols);
        break;
    }
    case 'X': erase(cur_row, cur_col, cur_col + n); break;
    case 'S': scroll(region_top, region_bottom, n, true); break;
    case 'T': scroll(region_top, region_bottom, n, false); break;
    case 'b':
        for (uint32_t i = 0; i < n && i < cols * rows; i++) put_char(last_char);
        break;
    case 'm': set_attributes(); break;
    case 'r':  // the rows that scroll; the cursor goes home
        region_top = n - 1 < rows ? n - 1 : 0;
        region_bottom = p1 && p1 - 1 < rows ? p1 - 1 : rows - 1;
        if (region_top >= region_bottom) region_top = 0, region_bottom = rows - 1;
        cur_col = cur_row = 0;
        break;
    case 's': save_cursor(); break;
    case 'u': restore_cursor(); break;
    case 'n':  // questions: are you all right? where is the cursor?
        if (p0 == 5) answer("\x1b[0n");
        if (p0 == 6) {
            ksnprintf(text, sizeof text, "\x1b[%u;%uR", cur_row + 1, (cur_col < cols ? cur_col : cols - 1) + 1);
            answer(text);
        }
        break;
    case 'c': answer("\x1b[?62;22c"); break;  // what are you? A VT220 with colour.
    case 't':  // window questions: size in characters, and in pixels
        if (p0 == 18) ksnprintf(text, sizeof text, "\x1b[8;%u;%ut", rows, cols);
        else if (p0 == 14) ksnprintf(text, sizeof text, "\x1b[4;%u;%ut", fbcon_height(), fbcon_width());
        else break;
        answer(text);
        break;
    }
}

// An "ESC ]" command. Most set the window title and such, which there is
// none of; the ones acted on ask what the default colours are, which
// programs use to tell a dark terminal from a light one.
static void run_command(bool ended_by_bell) {
    command[command_len] = '\0';
    char text[48];
    if (strcmp(command, "10;?") == 0 || strcmp(command, "11;?") == 0) {
        uint32_t color = command[1] == '0' ? DEFAULT_FG : DEFAULT_BG, r = color >> 16 & 0xff, g = color >> 8 & 0xff, b = color & 0xff;
        // The answer ends the way the question did.
        ksnprintf(text, sizeof text, "\x1b]1%c;rgb:%02x%02x/%02x%02x/%02x%02x%s", command[1], r, r, g, g, b, b, ended_by_bell ? "\a" : "\x1b\\");
        answer(text);
    }
}

static void put(uint8_t byte) {
    // Strings (commands and the like) run to a BEL or to "ESC \".
    if (state == COMMAND || state == STRING) {
        if (byte == 7 || (string_escape && byte == '\\')) {
            if (state == COMMAND) run_command(byte == 7);
            state = TEXT;
        } else if (byte == 0x1b) {
            string_escape = true;
            return;
        } else if (state == COMMAND && command_len < sizeof command - 1) {
            command[command_len++] = (char)byte;
        }
        string_escape = false;
        return;
    }
    if (state == CHARSET) {  // "ESC (" then a letter: which character set; '0' is line drawing
        if (charset_slot == '(') line_drawing = byte == '0';
        state = TEXT;
        return;
    }

    // Control characters act at once, even in the middle of a sequence.
    if (byte < 0x20 || byte == 0x7f) {
        switch (byte) {
        case 0x1b: state = ESCAPE; break;
        case '\n': case '\v': case '\f': line_feed(); break;
        case '\r': cur_col = 0; break;
        case '\b':
            if (cur_col >= cols) cur_col = cols - 1;
            if (cur_col > 0) cur_col--;
            break;
        case '\t':
            cur_col = (cur_col / 8 + 1) * 8;
            if (cur_col >= cols) cur_col = cols - 1;
            break;
        case 0x0e: line_drawing = true; break;
        case 0x0f: line_drawing = false; break;
        }
        utf_more = 0;
        return;
    }

    if (state == ESCAPE) {
        state = TEXT;
        switch (byte) {
        case '[':
            state = CONTROL;
            memset(params, 0, sizeof params);
            memset(joined, 0, sizeof joined);
            nparams = 0;
            marker = intermediate = 0;
            break;
        case ']': state = COMMAND; command_len = 0; string_escape = false; break;
        case 'P': case '_': case '^': case 'X': state = STRING; string_escape = false; break;
        case '(': case ')': case '*': case '+':  // choosing a character set: one more byte follows
            state = CHARSET;
            charset_slot = (char)byte;
            break;
        case '7': save_cursor(); break;
        case '8': restore_cursor(); break;
        case 'D': line_feed(); break;
        case 'E': cur_col = 0; line_feed(); break;
        case 'M': reverse_line_feed(); break;
        case 'c':  // full reset
            fbcon_reset_modes();
            for (uint32_t r = 0; r < rows; r++) erase(r, 0, cols);
            cur_col = cur_row = 0;
            break;
        }
        return;
    }
    if (state == CONTROL) {
        if (byte >= '0' && byte <= '9') {
            if (!nparams) nparams = 1;
            if (nparams <= MAX_PARAMS && params[nparams - 1] < 100000) params[nparams - 1] = params[nparams - 1] * 10 + (byte - '0');
        } else if (byte == ';' || byte == ':') {
            if (!nparams) nparams = 1;
            if (nparams < MAX_PARAMS) joined[nparams++] = byte == ':';
        } else if (byte >= 0x3c && byte <= 0x3f) {
            marker = (char)byte;
        } else if (byte >= 0x20 && byte <= 0x2f) {
            intermediate = (char)byte;
        } else {
            state = TEXT;
            if (byte >= 0x40) control_sequence((char)byte);
        }
        return;
    }

    // Text, in UTF-8.
    if (byte < 0x80) {
        utf_more = 0;
        put_char(byte);
    } else if (byte >= 0xc0) {
        utf_more = byte >= 0xf0 ? 3 : byte >= 0xe0 ? 2 : 1;
        utf_char = byte & (0x3f >> utf_more);
    } else if (utf_more) {
        utf_char = utf_char << 6 | (byte & 0x3f);
        if (!--utf_more) put_char(utf_char);
    }
}

// ---- the interface ----

void fbcon_init(struct limine_framebuffer *f) {
    if (!f || f->memory_model != LIMINE_FRAMEBUFFER_RGB || f->bpp != 32) return;
    fb = f;
    // The text size: whichever of the font's sizes, drawn at whichever
    // whole multiple, comes closest to the number of columns wanted. A
    // screen 1280 wide gets 8 by 16, one 2560 wide gets 16 by 32.
    uint32_t best = ~0u;
    unsigned w, h;
    for (unsigned i = 0; font_size(i, &w, &h); i++)
        for (uint32_t s = 1; s <= MAX_SCALE; s++) {
            uint32_t n = fb->width / (w * s), off = n > COLUMNS_WANTED ? n - COLUMNS_WANTED : COLUMNS_WANTED - n;
            if (w > MAX_FONT_W || h > MAX_FONT_H || off >= best) continue;
            best = off;
            font_w = w, font_h = h, scale = s;
        }
    if (best == ~0u || !font_use(font_w, font_h)) {
        // No font file: the built-in font, made bigger on a large screen.
        font_w = FONT_W, font_h = FONT_H;
        scale = fb->width / 800;
        if (scale < 1) scale = 1;
        if (scale > MAX_SCALE) scale = MAX_SCALE;
    }
    // A margin about one character wide all round, and the text centred in
    // what is left.
    uint32_t cell_w = font_w * scale, cell_h = font_h * scale, margin = cell_w;
    cols = (fb->width - 2 * margin) / cell_w;
    rows = (fb->height - 2 * margin) / cell_h;
    if (cols > MAX_COLS) cols = MAX_COLS;
    if (rows > MAX_ROWS) rows = MAX_ROWS;
    origin_x = (uint32_t)(fb->width - cols * cell_w) / 2;
    origin_y = (uint32_t)(fb->height - rows * cell_h) / 2;
    for (uint32_t r = 0; r < MAX_ROWS; r++)
        for (uint32_t c = 0; c < MAX_COLS; c++) main_screen[r][c] = alt_screen[r][c] = (cell_t){' ', DEFAULT_FG, DEFAULT_BG, 0};
    region_top = 0, region_bottom = rows - 1;
    repaint();
}

unsigned fbcon_columns(void) { return fb ? cols : 80; }
unsigned fbcon_rows(void) { return fb ? rows : 25; }
unsigned fbcon_width(void) { return fb ? cols * font_w * scale : 640; }
unsigned fbcon_height(void) { return fb ? rows * font_h * scale : 400; }

void fbcon_write(const char *data, size_t len) {
    if (!fb) return;
    for (size_t i = 0; i < len; i++) put((uint8_t)data[i]);
    flush();
}

void fbcon_putc(char c) {
    if (!fb) return;
    if (c == '\n') put('\r');
    put((uint8_t)c);
    flush();
}

void fbcon_show(bool on) {
    visible = on;
    if (on) repaint();
}
