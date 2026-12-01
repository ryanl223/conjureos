#pragma once

// COM1 at 115200 8N1, used for the kernel log. Absent on most modern boards,
// in which case output is silently dropped.
void serial_init(void);
void serial_putc(char c);
