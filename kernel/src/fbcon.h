#pragma once
#include <limine.h>
#include <stdbool.h>

// Text console drawn on the boot framebuffer, with a block cursor. Besides
// plain text it understands what a line editor needs: backspace moves left,
// ESC [ n D and ESC [ n C move the cursor, ESC [ K erases to the end of the
// line. fbcon_putc does nothing until fbcon_init has a usable framebuffer.
void fbcon_init(struct limine_framebuffer *fb);
void fbcon_putc(char c);
unsigned fbcon_columns(void);  // characters per line; 80 if there is no screen
// Terminal modes a program has switched on with escape sequences.
bool fbcon_application_keys(void);  // cursor keys should send ESC O x instead of ESC [ x
void fbcon_reset_modes(void);

unsigned fbcon_rows(void);     // lines on the screen; 25 if there is none

// While hidden the console keeps recording text but draws nothing, so that a
// game can own the screen. Showing it again repaints everything.
void fbcon_show(bool on);
