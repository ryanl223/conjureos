#pragma once
#include <stdbool.h>

// Blocks until a key is typed and returns its character. Enter is '\r' and
// Backspace is 127, as on a serial terminal; arrows, Home, End and Delete
// arrive as VT100 escape sequences, one byte per call; Ctrl with a letter
// gives the control code. Keys held down repeat. Devices are kept serviced
// while waiting (poll_devices).
int console_getc(void);

// The same without waiting: -1 if no key is ready. Does not service devices.
int console_trygetc(void);

// Whether the Escape key produces its character (27) or nothing. Off at
// first; full-screen programs need it on.
void console_escape_key(bool on);
