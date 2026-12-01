#pragma once
#include <limine.h>
#include <stdbool.h>

// Text console drawn on the boot framebuffer. fbcon_putc does nothing until
// fbcon_init has been given a usable framebuffer.
void fbcon_init(struct limine_framebuffer *fb);
void fbcon_putc(char c);

// While hidden the console keeps recording text but draws nothing, so that a
// game can own the screen. Showing it again repaints everything.
void fbcon_show(bool on);
