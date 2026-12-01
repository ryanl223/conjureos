#include "input.h"

#define QUEUE 64

static bool down[256];
static key_event_t queue[QUEUE];
static unsigned head, tail;

void input_key(uint8_t key, bool pressed) {
    down[key] = pressed;
    if (tail - head == QUEUE) head++;  // full: drop the oldest
    queue[tail++ % QUEUE] = (key_event_t){key, pressed};
}

bool input_key_down(uint8_t key) {
    return down[key];
}

bool input_pop(key_event_t *ev) {
    if (head == tail) return false;
    *ev = queue[head++ % QUEUE];
    return true;
}

char input_ascii(uint8_t key) {
    // Usages 0x04..0x38 in order.
    static const char plain[] = "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\#;'`,./";
    static const char shift[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}|~:\"~<>?";
    if (key < 0x04 || key > 0x38) return 0;
    bool shifted = down[KEY_LSHIFT] || down[KEY_RSHIFT];
    return (shifted ? shift : plain)[key - 0x04];
}
