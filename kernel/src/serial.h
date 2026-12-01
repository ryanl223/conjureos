#pragma once

// COM1 at 115200 8N1. Everything the console shows is sent here too, and
// what arrives is treated as typing, so a terminal at the other end (the
// one QEMU was started from, say) works as a second screen and keyboard,
// one that can copy and paste. Absent on most modern boards, in which case
// output is silently dropped and nothing ever arrives.
void serial_init(void);
void serial_putc(char c);
int serial_getc(void);  // a byte typed (or pasted) at the other end, or -1 if there is none
