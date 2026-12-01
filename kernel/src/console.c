#include "console.h"
#include "fbcon.h"
#include "input.h"
#include "io.h"
#include "lib.h"
#include "linux/consoles.h"
#include "time.h"
#include "poll.h"
#include "serial.h"

#define REPEAT_DELAY_US 400000
#define REPEAT_EVERY_US 33000

static char pending[12];
static unsigned npending, next;
static uint8_t repeat_key, repeat_mods;
static uint64_t repeat_at;

static void emit(const char *s) {
    npending = next = 0;
    while (*s && npending < sizeof pending) pending[npending++] = *s++;
}

// Queues the characters a key produces; false if it produces none.
// The cursor keys have two sets of codes; full-screen programs commonly ask
// the terminal for the second.
// With Shift, Alt or Ctrl held, a cursor or function key says so in its
// sequence, as a number: 1 plus 1 for Shift, 2 for Alt, 4 for Ctrl.
static int modifier_code(uint8_t mods) {
    return 1 + ((mods & MOD_SHIFT) ? 1 : 0) + ((mods & MOD_ALT) ? 2 : 0) + ((mods & MOD_CTRL) ? 4 : 0);
}

static void cursor_key(char letter, uint8_t mods) {
    char sequence[8];
    if (modifier_code(mods) > 1) ksnprintf(sequence, sizeof sequence, "\x1b[1;%d%c", modifier_code(mods), letter);
    else ksnprintf(sequence, sizeof sequence, "\x1b%c%c", fbcon_application_keys() ? 'O' : '[', letter);
    emit(sequence);
}

// The keys whose sequence is a number and a tilde: Insert, Delete, Page Up
// and Down, and the function keys from F5 on.
static void numbered_key(int number, uint8_t mods) {
    char sequence[12];
    if (modifier_code(mods) > 1) ksnprintf(sequence, sizeof sequence, "\x1b[%d;%d~", number, modifier_code(mods));
    else ksnprintf(sequence, sizeof sequence, "\x1b[%d~", number);
    emit(sequence);
}

// Function keys, Escape and Alt are passed on to Linux programs. The
// built-in prompt's line editing would only be confused by them.
#define escape_key consoles_linux_focused()

static bool translate(uint8_t key, uint8_t mods) {
    char one[2] = {0, 0};
    switch (key) {
    case KEY_UP:        cursor_key('A', mods); return true;
    case KEY_DOWN:      cursor_key('B', mods); return true;
    case KEY_RIGHT:     cursor_key('C', mods); return true;
    case KEY_LEFT:      cursor_key('D', mods); return true;
    case KEY_HOME:      cursor_key('H', mods); return true;
    case KEY_END:       cursor_key('F', mods); return true;
    case KEY_DELETE:    numbered_key(3, mods); return true;
    case 0x49:          numbered_key(2, mods); return true;  // Insert
    case 0x4b: case 0x4e:  // Page Up and Page Down
        if ((mods & MOD_SHIFT) && !(mods & (MOD_ALT | MOD_CTRL))) {  // with Shift: look back through what has scrolled away
            int page = (int)fbcon_rows() - 2;
            fbcon_look_back(key == 0x4b ? page : -page);
            return false;
        }
        numbered_key(key == 0x4b ? 5 : 6, mods);
        return true;
    case 0x3a: case 0x3b: case 0x3c: case 0x3d:              // F1 to F4
        if (mods & MOD_ALT) {                                // with Alt: show that console
            console_switch(key - 0x3a);
            return false;
        }
        if (!escape_key) return false;                       // (the function keys are for Linux programs)
        if (modifier_code(mods) > 1) {
            cursor_key((char)('P' + key - 0x3a), mods);
        } else {  // unmodified they are "ESC O P" and so on, whatever mode the cursor keys are in
            char sequence[4] = {'\x1b', 'O', (char)('P' + key - 0x3a), '\0'};
            emit(sequence);
        }
        return true;
    case 0x3e: case 0x3f: case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: {  // F5 to F12
        static const uint8_t number[8] = {15, 17, 18, 19, 20, 21, 23, 24};
        if (!escape_key) return false;
        numbered_key(number[key - 0x3e], mods);
        return true;
    }
    case KEY_TAB:
        if (mods & MOD_SHIFT) { emit("\x1b[Z"); return true; }
        one[0] = '\t';
        break;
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
    if ((mods & MOD_ALT) && escape_key) {  // Alt sends the key with an escape in front
        char sequence[3] = {'\x1b', one[0], '\0'};
        emit(sequence);
    } else {
        emit(one);
    }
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
        return serial_getc();  // typing at the serial port counts too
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
