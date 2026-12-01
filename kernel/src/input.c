#include "input.h"
#include "lib.h"

// Room for a line typed ahead while the system is busy.
#define QUEUE 256

static bool down[256];
static bool tapped[256], tapping[256];  // went down last frame; going down this frame
static key_event_t queue[QUEUE];
static unsigned head, tail;

uint8_t input_mods(void) {
    return ((down[KEY_LSHIFT] || down[KEY_RSHIFT]) ? MOD_SHIFT : 0) |
           ((down[KEY_LCTRL] || down[KEY_RCTRL]) ? MOD_CTRL : 0) |
           ((down[KEY_LALT] || down[KEY_RALT]) ? MOD_ALT : 0);
}

void input_key(uint8_t key, bool pressed) {
    down[key] = pressed;
    if (pressed) tapping[key] = true;
    if (tail - head == QUEUE) head++;  // full: drop the oldest
    // The modifiers are recorded with the event because it may be read much
    // later, when they are no longer held.
    queue[tail++ % QUEUE] = (key_event_t){key, pressed, input_mods()};
}

bool input_key_down(uint8_t key) {
    return down[key];
}

bool input_key_tapped(uint8_t key) {
    return tapped[key];
}

void input_next_frame(void) {
    memcpy(tapped, tapping, sizeof tapped);
    memset(tapping, 0, sizeof tapping);
}

bool input_pop(key_event_t *ev) {
    if (head == tail) return false;
    *ev = queue[head++ % QUEUE];
    return true;
}

void input_flush(void) {
    head = tail;
}

char input_ascii(uint8_t key, uint8_t mods) {
    // Usages 0x04..0x38 in order.
    static const char plain[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\#;'`,./";
    static const char shift[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}|~:\"~<>?";
    if (key < 0x04 || key > 0x38) return 0;
    return ((mods & MOD_SHIFT) ? shift : plain)[key - 0x04];
}
