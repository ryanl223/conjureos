#include "serial.h"
#include "io.h"
#include "lib.h"

#define COM1 0x3f8

static bool present;

void serial_init(void) {
    outb(COM1 + 1, 0x00);  // no interrupts
    outb(COM1 + 3, 0x80);  // divisor latch
    outb(COM1 + 0, 0x01);  // 115200 baud
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);  // 8N1
    outb(COM1 + 2, 0xc7);  // FIFOs on and cleared
    outb(COM1 + 4, 0x1e);  // loopback, to test that a UART is really there
    outb(COM1 + 0, 0xae);
    present = inb(COM1 + 0) == 0xae;
    outb(COM1 + 4, 0x0f);  // normal operation
}

// The next byte that has arrived, or -1.
int serial_getc(void) {
    if (!present || !(inb(COM1 + 5) & 0x01)) return -1;
    return inb(COM1);
}

void serial_putc(char c) {
    if (!present) return;
    if (c == '\n') serial_putc('\r');
    while (!(inb(COM1 + 5) & 0x20)) cpu_pause();
    outb(COM1, (uint8_t)c);
}
