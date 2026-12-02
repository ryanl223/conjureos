#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "fbcon.h"

// The consoles: four terminals side by side, switched with Alt+F1 to F4.
// Three run a Linux program each, started the first time the console is
// shown and again whenever it is shown after the program has ended; the
// fourth is the built-in Python prompt, where the kernel's messages also go.

#define CONSOLES FBCON_CONSOLES
enum { CONSOLE_HOME, CONSOLE_CLAUDE, CONSOLE_SHELL, CONSOLE_PYTHON = FBCON_LOG };

void consoles_init(void);

// Looks after the consoles: starts and collects their programs, carries
// out switches that were asked for, keeps the status line current. To be
// called often, from outside any Linux program's system call.
void consoles_tick(void);

// Asks for a console to be shown; it happens at the next tick.
void console_switch(int console);

// Is the console on the screen one whose keys go to a Linux program?
bool consoles_linux_focused(void);

// Requests written to /dev/conjure, one to a line:
//   switch N           show console N (1 to 4), starting its program
//   python TEXT        type TEXT at the built-in Python prompt, and show it
//   utc-offset MINUTES what to add to UTC for the clock in the status line
//   text-size WxH      the size of a character in pixels, one of those
//                      /proc/conjure lists, or "auto" for what suits the screen
//   time-zone NAME     as under /usr/share/zoneinfo: "Europe/Lisbon"
//   trace on | off     log every system call programs make to the serial port
// Lines of the same form in /root/.config/conjure/settings are carried out
// at start-up.
int64_t consoles_control(const char *text, uint64_t len);

// The text of /proc/conjure: what a start screen wants to know, as lines
// of "name: values".
int consoles_describe(char *buf, size_t size);
