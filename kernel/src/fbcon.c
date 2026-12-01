#include "fbcon.h"
#include "font.h"
#include "lib.h"

#define MAX_COLS 240
#define MAX_ROWS 100
#define MAX_FONT_W 16
#define MAX_FONT_H 32
#define MAX_SCALE  4
#define COLUMNS_WANTED 160  // what the choice of text size aims for
#define STATUS_BG 0x1c1f26
#define MAX_PARAMS 24
#define HISTORY 1000        // lines kept, for each terminal, of what has scrolled off its top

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

// One terminal: its text, cursor, colours, modes and half-read escape
// sequences. There are several, and one of them is on the screen.
typedef struct {
    // The text: a main screen, and the alternate one full-screen programs
    // switch to so that what was there before comes back when they leave.
    cell_t main_screen[MAX_ROWS][MAX_COLS], alt_screen[MAX_ROWS][MAX_COLS];
    cell_t (*cells)[MAX_COLS];
    // The cursor and the "pen" new text is written with.
    uint32_t cur_col, cur_row;  // cur_col == cols: the line is full, and the next character wraps
    uint32_t pen_fg, pen_bg;
    uint8_t pen_attr;
    struct { uint32_t col, row, fg, bg; uint8_t attr; } saved, saved_main;
    uint32_t region_top, region_bottom;  // the rows that scroll, inclusive
    bool application_keys, cursor_hidden, no_wrap, line_drawing;
    uint32_t last_char;
    // The parser.
    enum { TEXT, ESCAPE, CONTROL, COMMAND, STRING, CHARSET } state;
    uint32_t params[MAX_PARAMS];
    bool joined[MAX_PARAMS];  // this parameter followed a colon rather than a semicolon
    unsigned nparams;
    char marker, intermediate;  // "ESC [ ?" and the like; "ESC [ ... SP q" and the like
    char command[64];           // an "ESC ]" command, as far as it fits
    unsigned command_len;
    bool string_escape;         // ESC seen inside a string: a backslash would end it
    char charset_slot;          // which of the four character-set slots is being filled
    uint32_t utf_char;
    int utf_more;
    bool unseen;                // something was written while it was not on the screen
    // Lines that have scrolled off the top of the main screen, in a ring:
    // history_next is where the next goes. "view" is how many of them are
    // on the screen just now, above what is left in sight of the terminal
    // itself; 0 unless someone is looking back.
    uint32_t history_next, history_count, view;
} term_t;

static term_t terms[FBCON_CONSOLES];
static term_t *t = &terms[FBCON_LOG];  // the one being written to
static int on_screen = FBCON_LOG;      // the one that is drawn
static cell_t history[FBCON_CONSOLES][HISTORY][MAX_COLS];

// "shown" is what has actually been drawn, so that only cells that differ
// are drawn again. Its last row in use is the status line, which belongs to
// no terminal.
static cell_t shown[MAX_ROWS][MAX_COLS], status[MAX_COLS];
static uint16_t dirty_from[MAX_ROWS], dirty_to[MAX_ROWS];  // per row, the columns that may need drawing
static uint32_t shown_cursor_row, shown_cursor_col;
static bool status_dirty;

static void (*reply_to)(int console, const char *text, size_t len);

void fbcon_set_reply(void (*reply)(int console, const char *text, size_t len)) {
    reply_to = reply;
}

bool fbcon_application_keys(void) {
    return terms[on_screen].application_keys;
}

// ---- drawing ----

// A row of the screen, and a row of the terminal being written to: these
// differ while that terminal is being looked back through.
static void mark_screen(uint32_t row, uint32_t from, uint32_t to) {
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

static void mark(uint32_t row, uint32_t from, uint32_t to) {
    if (t == &terms[on_screen]) mark_screen(row + t->view, from, to);
}

static void mark_everything(void) {
    for (uint32_t r = 0; r < rows; r++) mark_screen(r, 0, cols);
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

static void draw_status(void) {
    if (!fb || !visible || !status_dirty) return;
    status_dirty = false;
    for (uint32_t c = 0; c < cols; c++) {
        if (same(status[c], shown[rows][c])) continue;
        draw(rows, c, status[c]);
        shown[rows][c] = status[c];
    }
}

// Brings the screen up to date with the text of the terminal on it.
static void flush(void) {
    draw_status();
    if (!fb || !visible || t != &terms[on_screen]) return;
    // While looking back, the terminal's own lines are further down the
    // screen, the cursor with them, and the last of them out of sight.
    uint32_t cursor_col = t->cur_col < cols ? t->cur_col : cols - 1, cursor_row = t->cur_row + t->view;
    mark_screen(shown_cursor_row, shown_cursor_col ? shown_cursor_col - 1 : 0, shown_cursor_col + 2);
    mark_screen(cursor_row, cursor_col ? cursor_col - 1 : 0, cursor_col + 2);
    shown_cursor_row = cursor_row, shown_cursor_col = cursor_col;
    for (uint32_t r = 0; r < rows; r++) {
        const cell_t *line = r < t->view ? history[t - terms][(t->history_next + HISTORY - t->view + r) % HISTORY] : t->cells[r - t->view];
        for (uint32_t c = dirty_from[r]; c < dirty_to[r]; c++) {
            // The right half of a wide character is drawn with its left half.
            uint32_t at = (line[c].attr & WIDE_REST) && c > 0 ? c - 1 : c;
            cell_t want = line[at];
            if (!want.ch) want = (cell_t){' ', DEFAULT_FG, DEFAULT_BG, 0};
            bool pair = (want.attr & WIDE) && at + 1 < cols;
            if (!t->cursor_hidden && r == cursor_row && (cursor_col == at || (pair && cursor_col == at + 1))) want.attr |= CURSOR;
            if (same(want, shown[r][at])) continue;
            draw(r, at, want);
            shown[r][at] = want;
            if (pair) shown[r][at + 1] = (cell_t){0, 0, 0, 0xff};  // never matches: whatever goes here next is drawn
        }
        dirty_from[r] = dirty_to[r] = 0;
    }
}

// Draws everything afresh: the terminal on the screen, and under it the
// status line, whose colour runs to the edges of the screen.
static void repaint(void) {
    if (!fb) return;
    uint64_t status_top = origin_y + (uint64_t)rows * font_h * scale;
    for (uint64_t y = 0; y < fb->height; y++) {
        uint32_t *p = (uint32_t *)((uint8_t *)fb->address + y * fb->pitch), color = pixel(y >= status_top ? STATUS_BG : DEFAULT_BG);
        for (uint64_t x = 0; x < fb->width; x++) p[x] = color;
    }
    for (uint32_t r = 0; r <= rows; r++)
        for (uint32_t c = 0; c < cols; c++) shown[r][c] = (cell_t){' ', DEFAULT_FG, r == rows ? STATUS_BG : DEFAULT_BG, 0};
    term_t *writing = t;
    t = &terms[on_screen];
    status_dirty = true;
    mark_everything();
    flush();
    t = writing;
}

// ---- the text ----

static cell_t blank(void) {
    return (cell_t){' ', t->pen_fg, t->pen_bg, 0};  // erasing leaves the current background colour
}

// Writes a cell, taking care not to leave half of a wide character behind.
static void set_cell(uint32_t row, uint32_t col, cell_t c) {
    cell_t *old = &t->cells[row][col];
    if ((old->attr & WIDE_REST) && col > 0) t->cells[row][col - 1] = blank(), mark(row, col - 1, col);
    if ((old->attr & WIDE) && col + 1 < cols) t->cells[row][col + 1] = blank(), mark(row, col + 1, col + 2);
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
    size_t row_size = sizeof t->cells[0];
    if (up && top == 0 && bottom == rows - 1 && t->cells == t->main_screen) {
        // Off the top of the whole screen: these lines are kept.
        for (uint32_t i = 0; i < n; i++) {
            memcpy(history[t - terms][t->history_next], t->cells[i], row_size);
            t->history_next = (t->history_next + 1) % HISTORY;
            if (t->history_count < HISTORY) t->history_count++;
        }
        // Someone looking back goes on seeing the same lines.
        if (t->view) {
            t->view = t->view + n < t->history_count ? t->view + n : t->history_count;
            if (t == &terms[on_screen]) mark_everything();
        }
    }
    if (up) memmove(t->cells[top], t->cells[top + n], (height - n) * row_size);
    else memmove(t->cells[top + n], t->cells[top], (height - n) * row_size);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t r = up ? bottom - i : top + i;
        for (uint32_t c = 0; c < cols; c++) t->cells[r][c] = blank();
    }
    mark_rows(top, bottom);
}

static void forget_history(void) {
    t->history_count = 0;
    if (!t->view) return;
    t->view = 0;
    if (t == &terms[on_screen]) mark_everything();
}

static void line_feed(void) {
    if (t->cur_row == t->region_bottom) scroll(t->region_top, t->region_bottom, 1, true);
    else if (t->cur_row + 1 < rows) t->cur_row++;
}

static void reverse_line_feed(void) {
    if (t->cur_row == t->region_top) scroll(t->region_top, t->region_bottom, 1, false);
    else if (t->cur_row > 0) t->cur_row--;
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
    if (t->line_drawing && ch >= 0x60 && ch <= 0x7e) ch = line_chars[ch - 0x60];
    int width = width_of(ch);
    if (!width) return;
    if (t->cur_col + (uint32_t)width > cols) {
        if (t->no_wrap) {
            t->cur_col = cols - (uint32_t)width;
        } else {
            t->cur_col = 0;
            line_feed();
        }
    }
    set_cell(t->cur_row, t->cur_col, (cell_t){ch, t->pen_fg, t->pen_bg, (uint8_t)(t->pen_attr | (width == 2 ? WIDE : 0))});
    if (width == 2) set_cell(t->cur_row, t->cur_col + 1, (cell_t){' ', t->pen_fg, t->pen_bg, (uint8_t)(t->pen_attr | WIDE_REST)});
    // set_cell on the second half blanked the first as a stray half: put it back.
    if (width == 2) t->cells[t->cur_row][t->cur_col] = (cell_t){ch, t->pen_fg, t->pen_bg, (uint8_t)(t->pen_attr | WIDE)};
    t->cur_col += (uint32_t)width;
    t->last_char = ch;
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
    if (i + 1 >= t->nparams) return 0;
    if (t->params[i + 1] == 5 && i + 2 < t->nparams) {
        *out = indexed_color(t->params[i + 2]);
        return 2;
    }
    if (t->params[i + 1] == 2) {
        unsigned linked = 0;  // how many following parameters hang on by colons
        while (i + 1 + linked < t->nparams && t->joined[i + 1 + linked]) linked++;
        unsigned first = i + 2 + (linked >= 5 ? 1 : 0);
        if (first + 2 < t->nparams) *out = (t->params[first] & 0xff) << 16 | (t->params[first + 1] & 0xff) << 8 | (t->params[first + 2] & 0xff);
        return linked >= 5 ? 5 : 4;
    }
    return 1;
}

static void set_attributes(void) {
    if (!t->nparams) t->nparams = 1;  // "ESC [ m" means reset
    for (unsigned i = 0; i < t->nparams; i++) {
        uint32_t p = t->params[i];
        switch (p) {
        case 0: t->pen_fg = DEFAULT_FG, t->pen_bg = DEFAULT_BG, t->pen_attr = 0; break;
        case 1: t->pen_attr |= BOLD; break;
        case 2: t->pen_attr |= DIM; break;
        case 4:  // underline, possibly with a style: "4:0" is none
            if (i + 1 < t->nparams && t->joined[i + 1]) {
                i++;
                if (t->params[i]) t->pen_attr |= UNDERLINE;
                else t->pen_attr &= (uint8_t)~UNDERLINE;
            } else {
                t->pen_attr |= UNDERLINE;
            }
            break;
        case 21: t->pen_attr |= UNDERLINE; break;
        case 7: t->pen_attr |= INVERSE; break;
        case 9: t->pen_attr |= STRIKE; break;
        case 22: t->pen_attr &= (uint8_t)~(BOLD | DIM); break;
        case 24: t->pen_attr &= (uint8_t)~UNDERLINE; break;
        case 27: t->pen_attr &= (uint8_t)~INVERSE; break;
        case 29: t->pen_attr &= (uint8_t)~STRIKE; break;
        case 38: i += extended_color(i, &t->pen_fg); break;
        case 48: i += extended_color(i, &t->pen_bg); break;
        case 58: { uint32_t unused; i += extended_color(i, &unused); break; }  // underline colour
        case 39: t->pen_fg = DEFAULT_FG; break;
        case 49: t->pen_bg = DEFAULT_BG; break;
        default:
            if (p >= 30 && p <= 37) t->pen_fg = basic_colors[p - 30];
            else if (p >= 40 && p <= 47) t->pen_bg = basic_colors[p - 40];
            else if (p >= 90 && p <= 97) t->pen_fg = basic_colors[p - 90 + 8];
            else if (p >= 100 && p <= 107) t->pen_bg = basic_colors[p - 100 + 8];
        }
    }
}

// ---- control sequences ----

static void answer(const char *text) {
    if (reply_to) reply_to((int)(t - terms), text, strlen(text));
}

static void save_cursor(void) {
    t->saved.col = t->cur_col, t->saved.row = t->cur_row, t->saved.fg = t->pen_fg, t->saved.bg = t->pen_bg, t->saved.attr = t->pen_attr;
}

static void restore_cursor(void) {
    t->cur_col = t->saved.col < cols ? t->saved.col : cols - 1;
    t->cur_row = t->saved.row < rows ? t->saved.row : rows - 1;
    t->pen_fg = t->saved.fg, t->pen_bg = t->saved.bg, t->pen_attr = t->saved.attr;
}

static void use_alternate(bool on) {
    if ((t->cells == t->alt_screen) == on) return;
    if (t->view) {
        t->view = 0;
        if (t == &terms[on_screen]) mark_everything();
    }
    if (on) {
        t->saved_main.col = t->cur_col, t->saved_main.row = t->cur_row, t->saved_main.fg = t->pen_fg, t->saved_main.bg = t->pen_bg, t->saved_main.attr = t->pen_attr;
        t->cells = t->alt_screen;
        for (uint32_t r = 0; r < rows; r++)
            for (uint32_t c = 0; c < cols; c++) t->cells[r][c] = (cell_t){' ', DEFAULT_FG, DEFAULT_BG, 0};
    } else {
        t->cells = t->main_screen;
        t->cur_col = t->saved_main.col, t->cur_row = t->saved_main.row, t->pen_fg = t->saved_main.fg, t->pen_bg = t->saved_main.bg, t->pen_attr = t->saved_main.attr;
    }
    t->region_top = 0, t->region_bottom = rows - 1;
    mark_rows(0, rows - 1);
}

static void set_mode(uint32_t mode, bool on) {
    switch (mode) {
    case 1: t->application_keys = on; break;
    case 7: t->no_wrap = !on; break;
    case 25: t->cursor_hidden = !on; break;
    case 47: case 1047: case 1049: use_alternate(on); break;
    // Mouse reporting, bracketed paste, focus events, synchronised updates
    // and the rest are accepted without effect.
    }
}

void fbcon_reset_modes(int console) {
    term_t *writing = t;
    t = &terms[console];
    use_alternate(false);
    t->application_keys = t->cursor_hidden = t->no_wrap = t->line_drawing = false;
    t->pen_fg = DEFAULT_FG, t->pen_bg = DEFAULT_BG, t->pen_attr = 0;
    t->region_top = 0, t->region_bottom = rows - 1;
    t->state = TEXT;
    t->utf_more = 0;
    flush();
    t = writing;
}

static void control_sequence(char final) {
    char text[48];
    uint32_t p0 = t->params[0], p1 = t->nparams > 1 ? t->params[1] : 0;
    uint32_t n = p0 ? p0 : 1;

    if (t->intermediate) {
        // "ESC [ ? n $ p" asks whether a mode is on; "not known" is a safe answer.
        if (t->intermediate == '$' && final == 'p' && t->marker == '?') {
            ksnprintf(text, sizeof text, "\x1b[?%u;0$y", p0);
            answer(text);
        }
        return;  // cursor shape and other refinements
    }
    if (t->marker == '?') {
        if (final == 'h' || final == 'l')
            for (unsigned i = 0; i < (t->nparams ? t->nparams : 1); i++) set_mode(t->params[i], final == 'h');
        return;
    }
    if (t->marker == '>') {
        if (final == 'c') answer("\x1b[>0;10;1c");                 // which terminal: a plain VT100-alike
        if (final == 'q') answer("\x1bP>|ConjureOS console\x1b\\");  // its name
        return;
    }
    if (t->marker) return;

    if (t->cur_col >= cols && final != 'm' && final != 'n' && final != 'h' && final != 'l') t->cur_col = cols - 1;  // a pending wrap is cancelled by movement
    switch (final) {
    case 'A': t->cur_row = t->cur_row > n ? t->cur_row - n : 0; break;
    case 'B': case 'e': t->cur_row = t->cur_row + n < rows ? t->cur_row + n : rows - 1; break;
    case 'C': case 'a': t->cur_col = t->cur_col + n < cols ? t->cur_col + n : cols - 1; break;
    case 'D': t->cur_col = t->cur_col > n ? t->cur_col - n : 0; break;
    case 'E': t->cur_col = 0; t->cur_row = t->cur_row + n < rows ? t->cur_row + n : rows - 1; break;
    case 'F': t->cur_col = 0; t->cur_row = t->cur_row > n ? t->cur_row - n : 0; break;
    case 'G': case '\x60': t->cur_col = n - 1 < cols ? n - 1 : cols - 1; break;
    case 'd': t->cur_row = n - 1 < rows ? n - 1 : rows - 1; break;
    case 'H': case 'f':  // row ; column, both from 1
        t->cur_row = n - 1 < rows ? n - 1 : rows - 1;
        t->cur_col = (p1 ? p1 : 1) - 1 < cols ? (p1 ? p1 : 1) - 1 : cols - 1;
        break;
    case 'I': t->cur_col = (t->cur_col / 8 + n) * 8 < cols ? (t->cur_col / 8 + n) * 8 : cols - 1; break;
    case 'Z': t->cur_col = t->cur_col / 8 >= n ? (t->cur_col - 1) / 8 * 8 : 0; break;
    case 'J':  // erase in display: 0 to the end, 1 from the start, 2 or 3 everything
        if (p0 == 0) {
            erase(t->cur_row, t->cur_col, cols);
            for (uint32_t r = t->cur_row + 1; r < rows; r++) erase(r, 0, cols);
        } else if (p0 == 1) {
            for (uint32_t r = 0; r < t->cur_row; r++) erase(r, 0, cols);
            erase(t->cur_row, 0, t->cur_col + 1);
        } else {
            for (uint32_t r = 0; r < rows; r++) erase(r, 0, cols);
            if (p0 == 3) forget_history();
        }
        break;
    case 'K':  // erase in line, the same three ways
        if (p0 == 0) erase(t->cur_row, t->cur_col, cols);
        else if (p0 == 1) erase(t->cur_row, 0, t->cur_col + 1);
        else erase(t->cur_row, 0, cols);
        break;
    case 'L':  // insert lines at the cursor, pushing the rest of the region down
        if (t->cur_row >= t->region_top && t->cur_row <= t->region_bottom) scroll(t->cur_row, t->region_bottom, n, false);
        break;
    case 'M':  // delete lines
        if (t->cur_row >= t->region_top && t->cur_row <= t->region_bottom) scroll(t->cur_row, t->region_bottom, n, true);
        break;
    case '@': case 'P': {  // insert blanks, or delete characters, in the line
        if (n > cols - t->cur_col) n = cols - t->cur_col;
        cell_t *line = t->cells[t->cur_row];
        if (final == '@') memmove(&line[t->cur_col + n], &line[t->cur_col], (cols - t->cur_col - n) * sizeof(cell_t));
        else memmove(&line[t->cur_col], &line[t->cur_col + n], (cols - t->cur_col - n) * sizeof(cell_t));
        for (uint32_t i = 0; i < n; i++) line[final == '@' ? t->cur_col + i : cols - 1 - i] = blank();
        mark(t->cur_row, t->cur_col, cols);
        break;
    }
    case 'X': erase(t->cur_row, t->cur_col, t->cur_col + n); break;
    case 'S': scroll(t->region_top, t->region_bottom, n, true); break;
    case 'T': scroll(t->region_top, t->region_bottom, n, false); break;
    case 'b':
        for (uint32_t i = 0; i < n && i < cols * rows; i++) put_char(t->last_char);
        break;
    case 'm': set_attributes(); break;
    case 'r':  // the rows that scroll; the cursor goes home
        t->region_top = n - 1 < rows ? n - 1 : 0;
        t->region_bottom = p1 && p1 - 1 < rows ? p1 - 1 : rows - 1;
        if (t->region_top >= t->region_bottom) t->region_top = 0, t->region_bottom = rows - 1;
        t->cur_col = t->cur_row = 0;
        break;
    case 's': save_cursor(); break;
    case 'u': restore_cursor(); break;
    case 'n':  // questions: are you all right? where is the cursor?
        if (p0 == 5) answer("\x1b[0n");
        if (p0 == 6) {
            ksnprintf(text, sizeof text, "\x1b[%u;%uR", t->cur_row + 1, (t->cur_col < cols ? t->cur_col : cols - 1) + 1);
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
    t->command[t->command_len] = '\0';
    char text[48];
    if (strcmp(t->command, "10;?") == 0 || strcmp(t->command, "11;?") == 0) {
        uint32_t color = t->command[1] == '0' ? DEFAULT_FG : DEFAULT_BG, r = color >> 16 & 0xff, g = color >> 8 & 0xff, b = color & 0xff;
        // The answer ends the way the question did.
        ksnprintf(text, sizeof text, "\x1b]1%c;rgb:%02x%02x/%02x%02x/%02x%02x%s", t->command[1], r, r, g, g, b, b, ended_by_bell ? "\a" : "\x1b\\");
        answer(text);
    }
}

static void put(uint8_t byte) {
    // Strings (commands and the like) run to a BEL or to "ESC \".
    if (t->state == COMMAND || t->state == STRING) {
        if (byte == 7 || (t->string_escape && byte == '\\')) {
            if (t->state == COMMAND) run_command(byte == 7);
            t->state = TEXT;
        } else if (byte == 0x1b) {
            t->string_escape = true;
            return;
        } else if (t->state == COMMAND && t->command_len < sizeof t->command - 1) {
            t->command[t->command_len++] = (char)byte;
        }
        t->string_escape = false;
        return;
    }
    if (t->state == CHARSET) {  // "ESC (" then a letter: which character set; '0' is line drawing
        if (t->charset_slot == '(') t->line_drawing = byte == '0';
        t->state = TEXT;
        return;
    }

    // Control characters act at once, even in the middle of a sequence.
    if (byte < 0x20 || byte == 0x7f) {
        switch (byte) {
        case 0x1b: t->state = ESCAPE; break;
        case '\n': case '\v': case '\f': line_feed(); break;
        case '\r': t->cur_col = 0; break;
        case '\b':
            if (t->cur_col >= cols) t->cur_col = cols - 1;
            if (t->cur_col > 0) t->cur_col--;
            break;
        case '\t':
            t->cur_col = (t->cur_col / 8 + 1) * 8;
            if (t->cur_col >= cols) t->cur_col = cols - 1;
            break;
        case 0x0e: t->line_drawing = true; break;
        case 0x0f: t->line_drawing = false; break;
        }
        t->utf_more = 0;
        return;
    }

    if (t->state == ESCAPE) {
        t->state = TEXT;
        switch (byte) {
        case '[':
            t->state = CONTROL;
            memset(t->params, 0, sizeof t->params);
            memset(t->joined, 0, sizeof t->joined);
            t->nparams = 0;
            t->marker = t->intermediate = 0;
            break;
        case ']': t->state = COMMAND; t->command_len = 0; t->string_escape = false; break;
        case 'P': case '_': case '^': case 'X': t->state = STRING; t->string_escape = false; break;
        case '(': case ')': case '*': case '+':  // choosing a character set: one more byte follows
            t->state = CHARSET;
            t->charset_slot = (char)byte;
            break;
        case '7': save_cursor(); break;
        case '8': restore_cursor(); break;
        case 'D': line_feed(); break;
        case 'E': t->cur_col = 0; line_feed(); break;
        case 'M': reverse_line_feed(); break;
        case 'c':  // full reset
            fbcon_reset_modes((int)(t - terms));
            for (uint32_t r = 0; r < rows; r++) erase(r, 0, cols);
            t->cur_col = t->cur_row = 0;
            forget_history();
            break;
        }
        return;
    }
    if (t->state == CONTROL) {
        if (byte >= '0' && byte <= '9') {
            if (!t->nparams) t->nparams = 1;
            if (t->nparams <= MAX_PARAMS && t->params[t->nparams - 1] < 100000) t->params[t->nparams - 1] = t->params[t->nparams - 1] * 10 + (byte - '0');
        } else if (byte == ';' || byte == ':') {
            if (!t->nparams) t->nparams = 1;
            if (t->nparams < MAX_PARAMS) t->joined[t->nparams++] = byte == ':';
        } else if (byte >= 0x3c && byte <= 0x3f) {
            t->marker = (char)byte;
        } else if (byte >= 0x20 && byte <= 0x2f) {
            t->intermediate = (char)byte;
        } else {
            t->state = TEXT;
            if (byte >= 0x40) control_sequence((char)byte);
        }
        return;
    }

    // Text, in UTF-8.
    if (byte < 0x80) {
        t->utf_more = 0;
        put_char(byte);
    } else if (byte >= 0xc0) {
        t->utf_more = byte >= 0xf0 ? 3 : byte >= 0xe0 ? 2 : 1;
        t->utf_char = byte & (0x3f >> t->utf_more);
    } else if (t->utf_more) {
        t->utf_char = t->utf_char << 6 | (byte & 0x3f);
        if (!--t->utf_more) put_char(t->utf_char);
    }
}

// ---- the interface ----

// The sizes text can be: each size the font comes in, drawn at each whole
// multiple, that leaves room for 80 columns and 24 lines, smallest first.
static struct { uint8_t w, h, scale; } sizes[16];
static unsigned nsizes;
static int size_chosen = -1;  // which of them was asked for; -1 for whichever suits the screen

static uint32_t columns_at(uint32_t cell_w) {
    return (fb->width - 2 * cell_w) / cell_w;
}

static void find_sizes(void) {
    unsigned w, h;
    for (unsigned i = 0; font_size(i, &w, &h); i++)
        for (uint32_t s = 1; s <= MAX_SCALE; s++) {
            uint32_t cell_w = w * s, cell_h = h * s;
            if (w > MAX_FONT_W || h > MAX_FONT_H || 2 * cell_w >= fb->width) continue;
            if (columns_at(cell_w) < 80 || (fb->height - 2 * cell_w) / cell_h < 25) continue;
            // In order of width. Two ways to the same width: the one that
            // magnifies less is the sharper.
            unsigned at = 0;
            while (at < nsizes && (uint32_t)sizes[at].w * sizes[at].scale < cell_w) at++;
            if (at < nsizes && (uint32_t)sizes[at].w * sizes[at].scale == cell_w) {
                if (s < sizes[at].scale) sizes[at].w = (uint8_t)w, sizes[at].h = (uint8_t)h, sizes[at].scale = (uint8_t)s;
                continue;
            }
            if (nsizes == sizeof sizes / sizeof sizes[0]) continue;
            for (unsigned k = nsizes++; k > at; k--) sizes[k] = sizes[k - 1];
            sizes[at].w = (uint8_t)w, sizes[at].h = (uint8_t)h, sizes[at].scale = (uint8_t)s;
        }
}

// Which size suits the screen: the one that comes closest to the number of
// columns wanted. A screen 1280 wide gets 8 by 16, one 2560 wide 16 by 32.
static int size_for_screen(void) {
    int best = -1;
    uint32_t best_off = ~0u;
    for (unsigned i = 0; i < nsizes; i++) {
        uint32_t n = columns_at((uint32_t)sizes[i].w * sizes[i].scale), off = n > COLUMNS_WANTED ? n - COLUMNS_WANTED : COLUMNS_WANTED - n;
        if (off < best_off) best_off = off, best = (int)i;
    }
    return best;
}

// Sets the text size (an index into sizes, or -1) and works out from it how
// many columns and rows there are and where they sit.
static void lay_out(int size) {
    size_chosen = size >= 0 && (unsigned)size < nsizes ? size : -1;
    int use = size_chosen >= 0 ? size_chosen : size_for_screen();
    if (use >= 0 && font_use(sizes[use].w, sizes[use].h)) {
        font_w = sizes[use].w, font_h = sizes[use].h, scale = sizes[use].scale;
    } else {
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
    rows = (fb->height - 2 * margin) / cell_h - 1;  // the last row is the status line
    if (cols > MAX_COLS) cols = MAX_COLS;
    if (rows > MAX_ROWS - 1) rows = MAX_ROWS - 1;
    origin_x = (uint32_t)(fb->width - cols * cell_w) / 2;
    origin_y = (uint32_t)(fb->height - (rows + 1) * cell_h) / 2;
}

void fbcon_init(struct limine_framebuffer *f) {
    if (!f || f->memory_model != LIMINE_FRAMEBUFFER_RGB || f->bpp != 32) return;
    fb = f;
    find_sizes();
    lay_out(-1);
    for (int i = 0; i < FBCON_CONSOLES; i++) {
        term_t *term = &terms[i];
        for (uint32_t r = 0; r < MAX_ROWS; r++)
            for (uint32_t c = 0; c < MAX_COLS; c++) term->main_screen[r][c] = term->alt_screen[r][c] = (cell_t){' ', DEFAULT_FG, DEFAULT_BG, 0};
        term->cells = term->main_screen;
        term->pen_fg = DEFAULT_FG, term->pen_bg = DEFAULT_BG;
        term->region_top = 0, term->region_bottom = rows - 1;
        term->last_char = ' ';
    }
    for (uint32_t c = 0; c < MAX_COLS; c++) status[c] = (cell_t){' ', DEFAULT_FG, STATUS_BG, 0};
    repaint();
}

bool fbcon_text_size(unsigned index, unsigned *width, unsigned *height) {
    if (!fb || index >= nsizes) return false;
    *width = (unsigned)sizes[index].w * sizes[index].scale, *height = (unsigned)sizes[index].h * sizes[index].scale;
    return true;
}

int fbcon_text_size_chosen(void) {
    return size_chosen;
}

void fbcon_text_size_now(unsigned *width, unsigned *height) {
    *width = font_w * scale, *height = font_h * scale;
}

// A terminal after the number of columns and rows has changed. Its text
// stays where it is, from the top left. If that would leave the cursor's
// line below the bottom, the text moves up far enough, the top of it going
// where lines that scroll off go. A program drawing the whole screen is
// about to be told, and will draw it again.
static void fit(term_t *term, uint32_t old_cols, uint32_t old_rows) {
    const cell_t empty = {' ', DEFAULT_FG, DEFAULT_BG, 0};
    bool alternate = term->cells == term->alt_screen;
    uint32_t *main_row = alternate ? &term->saved_main.row : &term->cur_row;
    if (*main_row >= rows) {
        uint32_t n = *main_row - (rows - 1);
        for (uint32_t i = 0; i < n; i++) {
            memcpy(history[term - terms][term->history_next], term->main_screen[i], sizeof term->main_screen[0]);
            term->history_next = (term->history_next + 1) % HISTORY;
            if (term->history_count < HISTORY) term->history_count++;
        }
        memmove(term->main_screen[0], term->main_screen[n], (old_rows - n) * sizeof term->main_screen[0]);
        for (uint32_t r = old_rows - n; r < old_rows; r++)
            for (uint32_t c = 0; c < MAX_COLS; c++) term->main_screen[r][c] = empty;
        *main_row -= n;
    }
    // Whatever lies outside what was in use is left over from longer ago.
    for (uint32_t r = 0; r < MAX_ROWS; r++)
        for (uint32_t c = r < old_rows ? old_cols : 0; c < MAX_COLS; c++) term->main_screen[r][c] = term->alt_screen[r][c] = empty;
    if (term->cur_row >= rows) term->cur_row = rows - 1;
    if (term->cur_col > cols) term->cur_col = cols;
    if (term->saved.row >= rows) term->saved.row = rows - 1;
    if (term->saved_main.row >= rows) term->saved_main.row = rows - 1;
    term->region_top = 0, term->region_bottom = rows - 1;
    term->view = 0;
}

bool fbcon_set_text_size(int size) {
    if (!fb || size >= (int)nsizes) return false;
    uint32_t old_cols = cols, old_rows = rows;
    lay_out(size);
    for (int i = 0; i < FBCON_CONSOLES; i++) fit(&terms[i], old_cols, old_rows);
    if (visible) repaint();
    return true;
}

// ---- looking back ----

void fbcon_look_back(int lines) {
    term_t *term = &terms[on_screen];
    if (!fb || term->cells == term->alt_screen) return;
    int64_t view = (int64_t)term->view + lines;
    if (view > term->history_count) view = term->history_count;
    if (view < 0) view = 0;
    if ((uint32_t)view == term->view) return;
    term->view = (uint32_t)view;
    term_t *writing = t;
    t = term;
    mark_everything();
    flush();
    t = writing;
}

unsigned fbcon_looking_back(void) {
    return terms[on_screen].view;
}

unsigned fbcon_pixels_wide(void) { return fb ? (unsigned)fb->width : 0; }
unsigned fbcon_pixels_high(void) { return fb ? (unsigned)fb->height : 0; }
unsigned fbcon_columns(void) { return fb ? cols : 80; }
unsigned fbcon_rows(void) { return fb ? rows : 25; }
unsigned fbcon_width(void) { return fb ? cols * font_w * scale : 640; }
unsigned fbcon_height(void) { return fb ? rows * font_h * scale : 400; }

void fbcon_write(int console, const char *data, size_t len) {
    if (!fb || console < 0 || console >= FBCON_CONSOLES) return;
    t = &terms[console];
    for (size_t i = 0; i < len; i++) put((uint8_t)data[i]);
    if (console != on_screen && len) t->unseen = true;
    flush();
}

void fbcon_putc(char c) {
    if (!fb) return;
    t = &terms[FBCON_LOG];
    if (c == '\n') put('\r');
    put((uint8_t)c);
    if (on_screen != FBCON_LOG) t->unseen = true;
    flush();
}

void fbcon_select(int console) {
    if (!fb || console < 0 || console >= FBCON_CONSOLES || console == on_screen) return;
    on_screen = console;
    terms[console].unseen = false;
    if (visible) repaint();
}

int fbcon_selected(void) {
    return on_screen;
}

bool fbcon_unseen(int console) {
    return terms[console].unseen;
}

void fbcon_mark_seen(int console) {
    terms[console].unseen = false;
}

bool fbcon_shown(void) {
    return visible;
}

// The status line: cleared, written piece by piece, then drawn.
void fbcon_status_clear(void) {
    for (uint32_t c = 0; c < MAX_COLS; c++) status[c] = (cell_t){' ', DEFAULT_FG, STATUS_BG, 0};
    status_dirty = true;
}

unsigned fbcon_status_text(unsigned col, const char *text, uint32_t fg, uint32_t bg, bool bold) {
    for (const uint8_t *p = (const uint8_t *)text; *p && col < cols;) {
        // UTF-8, well formed: it comes from the kernel itself.
        uint32_t ch = *p++;
        int more = ch >= 0xf0 ? 3 : ch >= 0xe0 ? 2 : ch >= 0xc0 ? 1 : 0;
        if (more) ch &= 0x3f >> more;
        while (more-- && *p) ch = ch << 6 | (*p++ & 0x3f);
        status[col++] = (cell_t){ch, fg, bg, bold ? BOLD : 0};
    }
    status_dirty = true;
    return col;
}

void fbcon_status_show(void) {
    draw_status();
}

void fbcon_show(bool on) {
    visible = on;
    if (on) repaint();
}
