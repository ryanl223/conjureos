#pragma once
#include <stdbool.h>
#include <stdint.h>

// Keys are identified by their USB HID usage code (page 7), whatever kind of
// keyboard they come from: 0x04 is A, 0x28 Enter, 0x4f-0x52 the arrows,
// 0xe0-0xe7 the modifiers.
enum {
    KEY_A = 0x04, KEY_Z = 0x1d, KEY_1 = 0x1e, KEY_0 = 0x27,
    KEY_ENTER = 0x28, KEY_ESC = 0x29, KEY_BACKSPACE = 0x2a, KEY_TAB = 0x2b, KEY_SPACE = 0x2c,
    KEY_HOME = 0x4a, KEY_DELETE = 0x4c, KEY_END = 0x4d,
    KEY_RIGHT = 0x4f, KEY_LEFT = 0x50, KEY_DOWN = 0x51, KEY_UP = 0x52,
    KEY_LCTRL = 0xe0, KEY_LSHIFT = 0xe1, KEY_LALT = 0xe2, KEY_LGUI = 0xe3,
    KEY_RCTRL = 0xe4, KEY_RSHIFT = 0xe5, KEY_RALT = 0xe6, KEY_RGUI = 0xe7,
};

enum { MOD_SHIFT = 1, MOD_CTRL = 2, MOD_ALT = 4 };

typedef struct {
    uint8_t key;
    bool pressed;
    uint8_t mods;  // MOD_ bits for the modifiers held at that moment
} key_event_t;

// Called by keyboard drivers.
void input_key(uint8_t key, bool pressed);

// For games: is this key held right now?
bool input_key_down(uint8_t key);

// A loop that only samples input_key_down() once a frame would miss a tap
// shorter than a frame. Call input_next_frame() once per frame; then
// input_key_tapped() says whether the key went down during the frame before.
bool input_key_tapped(uint8_t key);
void input_next_frame(void);

// For text: the next press or release in order; false when there is none.
bool input_pop(key_event_t *ev);

// Forgets presses and releases not yet read (keys held stay held).
void input_flush(void);

// The modifiers held right now, as MOD_ bits.
uint8_t input_mods(void);

// The character a key produces with the given modifiers (US layout), or 0.
char input_ascii(uint8_t key, uint8_t mods);
