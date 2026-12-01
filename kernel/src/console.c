#include "console.h"
#include "input.h"
#include "io.h"
#include "lib.h"
#include "time.h"
#include "poll.h"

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
static bool escape_key;

void console_escape_key(bool on) {
    escape_key = on;
}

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
    case 0x49:          emit("\x1b[2~"); return true;  // Insert
    case 0x4b:          emit("\x1b[5~"); return true;  // Page Up
    case 0x4e:          emit("\x1b[6~"); return true;  // Page Down
    case KEY_ENTER:     one[0] = '\r'; break;
    case KEY_BACKSPACE: one[0] = 127; break;
    case KEY_ESC:
        if (!escape_key) return false;  // a lone escape would only confuse the Python prompt's line editing
        one[0] = 27;
        break;
    default:
        one[0] = input_ascii(key, mods);
        if (mods & MOD_CTRL) {
            if (key >= KEY_A && key <= KEY_Z) one[0] = key - KEY_A + 1;
            else if (one[0] >= '[' && one[0] <= '_') one[0] &= 0x1f;  // Ctrl-[ is Escape, Ctrl-\ quits, and so on
        }
    }
    if (!one[0]) return false;
    emit(one);
    return true;
}

int console_trygetc(void) {
    for (;;) {
        if (next < npending) return (unsigned char)pending[next++];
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
        if (repeat_key && !input_key_down(repeat_key)) repeat_key = 0;
        if (repeat_key && time_us() >= repeat_at && translate(repeat_key, repeat_mods)) {
            repeat_at = time_us() + REPEAT_EVERY_US;
            continue;
        }
        return -1;
    }
}

int console_getc(void) {
    for (;;) {
        poll_devices();
        int c = console_trygetc();
        if (c >= 0) return c;
        cpu_pause();
    }
}
