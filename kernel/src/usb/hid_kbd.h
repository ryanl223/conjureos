#pragma once
#include <stdint.h>

// Turns a HID boot-protocol keyboard report into key press and release
// events. state holds the previous report and is updated in place; start it
// zeroed. Passing an all-zero report releases everything still held.
void hid_kbd_report(uint8_t state[8], const uint8_t report[8]);
