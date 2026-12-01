#pragma once
#include <limine.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The console: several terminals drawn on the boot framebuffer, one at a
// time. Each takes a stream of bytes, as text in UTF-8 with the escape
// sequences of an xterm-style terminal (colour, cursor movement, scrolling
// regions, the alternate screen and so on), and keeps its own picture of
// what it shows; the one on the screen is kept up to date as it changes.
// Below them is one more row, the status line, which the kernel writes.

#define FBCON_CONSOLES 4
#define FBCON_LOG      3  // the one the kernel's own messages go to

void fbcon_init(struct limine_framebuffer *fb);

// Bytes exactly as a terminal receives them: a line feed moves down
// without returning to the left margin.
void fbcon_write(int console, const char *data, size_t len);

// One character of kernel or prompt output, to the log console. For this a
// newline also returns to the left margin.
void fbcon_putc(char c);

// Which terminal is on the screen.
void fbcon_select(int console);
int fbcon_selected(void);
bool fbcon_unseen(int console);  // has it been written to since it was last on the screen?
void fbcon_mark_seen(int console);

// Each terminal keeps the last thousand lines that scrolled off its top.
// This moves the one on the screen back through them by so many lines
// (forward again if negative), and says how far back it is: 0 when showing
// the present. Full-screen programs on the alternate screen have no past.
void fbcon_look_back(int lines);
unsigned fbcon_looking_back(void);

// The sizes text can be drawn in, smallest first, as the width and height
// of a character in pixels; false past the last. Setting one (by index, or
// -1 for whichever suits the screen) changes the number of columns and
// rows of every terminal at once: whoever cares must be told.
bool fbcon_text_size(unsigned index, unsigned *width, unsigned *height);
bool fbcon_set_text_size(int index);
int fbcon_text_size_chosen(void);                           // the index asked for, or -1
void fbcon_text_size_now(unsigned *width, unsigned *height);  // what is in use

unsigned fbcon_pixels_wide(void);  // the whole screen; 0 if there is none
unsigned fbcon_pixels_high(void);
unsigned fbcon_columns(void);  // characters per line; 80 if there is no screen
unsigned fbcon_rows(void);     // lines of a terminal; 25 if there is none
unsigned fbcon_width(void);    // the text area in pixels
unsigned fbcon_height(void);

// Some sequences ask the terminal a question (where is the cursor? what
// colour is the background?). The answers go to this function, to be read
// by the program as if typed. NULL to drop them.
void fbcon_set_reply(void (*reply)(int console, const char *text, size_t len));

// Terminal modes a program has switched on with escape sequences.
bool fbcon_application_keys(void);    // on the terminal shown: cursor keys should send ESC O x instead of ESC [ x
void fbcon_reset_modes(int console);  // back to how a fresh terminal behaves; the text stays

// The status line: clear it, write text (UTF-8) at a column in colours
// given as 0xRRGGBB, which returns the column after it, then show it.
void fbcon_status_clear(void);
unsigned fbcon_status_text(unsigned col, const char *text, uint32_t fg, uint32_t bg, bool bold);
void fbcon_status_show(void);
#define FBCON_STATUS_BG 0x1c1f26

// While hidden the console keeps recording text but draws nothing, so that a
// game can own the screen. Showing it again repaints everything.
void fbcon_show(bool on);
bool fbcon_shown(void);
