#include "console.h"
#include "input.h"
#include "io.h"
#include "lib.h"
#include "time.h"
#include "usb/xhci.h"

#define REPEAT_DELAY_US 400000
#define REPEAT_EVERY_US 33000

static char pending[8];
static unsigned npending, next;
static uint8_t repeat_key, repeat_mods;
static uint64_t repeat_at;

static void emit(const char *s) {
    npending = next = 0;
    while (*s && npending < sizeof pending) pending[npending++] = *s++;
}

// Queues the characters a key produces; false if it produces none.
static bool translate(uint8_t key, uint8_t mods) {
    char one[2] = {0, 0};
    switch (key) {
    case KEY_UP:        emit("\x1b[A"); return true;
    case KEY_DOWN:      emit("\x1b[B"); return true;
    case KEY_RIGHT:     emit("\x1b[C"); return true;
    case KEY_LEFT:      emit("\x1b[D"); return true;
    case KEY_HOME:      emit("\x1b[H"); return true;
    case KEY_END:       emit("\x1b[F"); return true;
    case KEY_DELETE:    emit("\x1b[3~"); return true;
    case KEY_ENTER:     one[0] = '\r'; break;
    case KEY_BACKSPACE: one[0] = 127; break;
    case KEY_ESC:       return false;  // a lone escape would only confuse line editing
    default:
        if ((mods & MOD_CTRL) && key >= KEY_A && key <= KEY_Z) one[0] = key - KEY_A + 1;
        else one[0] = input_ascii(key, mods);
    }
    if (!one[0]) return false;
    emit(one);
    return true;
}

int console_getc(void) {
    for (;;) {
        if (next < npending) return (unsigned char)pending[next++];
        xhci_poll();
        key_event_t ev;
        if (input_pop(&ev)) {
            if (!ev.pressed) {
                if (ev.key == repeat_key) repeat_key = 0;
            } else if (translate(ev.key, ev.mods)) {
                repeat_key = ev.key;
                repeat_mods = ev.mods;
                repeat_at = time_us() + REPEAT_DELAY_US;
            }
            continue;
        }
        if (repeat_key) {
            if (!input_key_down(repeat_key)) repeat_key = 0;
            else if (time_us() >= repeat_at && translate(repeat_key, repeat_mods)) repeat_at = time_us() + REPEAT_EVERY_US;
            else cpu_pause();
            continue;
        }
        cpu_pause();
    }
}
