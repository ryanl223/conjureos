#pragma once
#include <limine.h>
#include <stdbool.h>
#include <stddef.h>

// The console: a terminal emulator drawn on the boot framebuffer. It takes
// a stream of bytes, as text in UTF-8 with the escape sequences of an
// xterm-style terminal (colour, cursor movement, scrolling regions, the
// alternate screen and so on), and keeps the picture up to date.
void fbcon_init(struct limine_framebuffer *fb);

// Bytes exactly as a terminal receives them: a line feed moves down
// without returning to the left margin.
void fbcon_write(const char *data, size_t len);

// One character of kernel or prompt output, for which a newline also
// returns to the left margin.
void fbcon_putc(char c);

unsigned fbcon_columns(void);  // characters per line; 80 if there is no screen
unsigned fbcon_rows(void);     // lines on the screen; 25 if there is none
unsigned fbcon_width(void);    // the text area in pixels
unsigned fbcon_height(void);

// Some sequences ask the terminal a question (where is the cursor? what
// colour is the background?). The answers go to this function, to be read
// by the program as if typed. NULL to drop them.
void fbcon_set_reply(void (*reply)(const char *text, size_t len));

// Terminal modes a program has switched on with escape sequences.
bool fbcon_application_keys(void);  // cursor keys should send ESC O x instead of ESC [ x
void fbcon_reset_modes(void);       // back to how a fresh terminal behaves; the text stays

// While hidden the console keeps recording text but draws nothing, so that a
// game can own the screen. Showing it again repaints everything.
void fbcon_show(bool on);
