#include "usb/hid_kbd.h"
#include "input.h"
#include "lib.h"

// Boot report layout: byte 0 modifier bits, byte 1 reserved, bytes 2-7 the
// usage codes of up to six keys held down.

static bool holds(const uint8_t *report, uint8_t key) {
    for (int i = 2; i < 8; i++)
        if (report[i] == key) return true;
    return false;
}

void hid_kbd_report(uint8_t state[8], const uint8_t report[8]) {
    if (report[2] == 0x01) return;  // more keys held than the report can carry

    // Modifiers first, so that a key arriving together with Shift is shifted.
    for (int bit = 0; bit < 8; bit++) {
        bool was = state[0] & (1 << bit), is = report[0] & (1 << bit);
        if (was != is) input_key(KEY_LCTRL + bit, is);
    }
    for (int i = 2; i < 8; i++)
        if (state[i] >= 4 && !holds(report, state[i])) input_key(state[i], false);
    for (int i = 2; i < 8; i++)
        if (report[i] >= 4 && !holds(state, report[i])) input_key(report[i], true);
    memcpy(state, report, 8);
}
