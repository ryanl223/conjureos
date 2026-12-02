#include "console.h"
#include "fbcon.h"
#include "lib.h"
#include "linux/consoles.h"
#include "linux/errno.h"
#include "linux/process.h"
#include "serial.h"

// The terminals Linux programs talk to: one for each console, with the line
// discipline in between. In its default "cooked" mode it collects a line with echo and
// simple editing before a program sees any of it; programs that do their own
// editing (shells, editors) switch that off and get each key as it is typed.

#define SIGINT  2
#define SIGQUIT 3

// Bits of the termios flags that are acted on.
#define ICRNL  0x100
#define ISIG   0x1
#define ICANON 0x2
#define ECHO   0x8
#define OPOST  0x1
#define ONLCR  0x4

enum { VINTR, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN, VSWTC, VSTART, VSTOP, VSUSP };  // indexes into cc

#define EOF_MARK 0x04  // ends a line in the queue without being part of it

// The newer form of the settings structure; the older one is the same
// without the two speeds.
struct termios {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line, cc[19];
    uint32_t ispeed, ospeed;
};
#define TERMIOS_OLD 36
#define TERMIOS_NEW 44

struct tty {
    struct termios tio;
    int foreground;       // the process group that owns the terminal; 0 when no Linux program has it
    char queue[4096];     // input ready to be read
    unsigned q_head, q_len;
    unsigned lines;       // complete lines in the queue (cooked mode)
    char edit[1024];      // the line being typed (cooked mode)
    unsigned edit_len;
    int escape;           // skipping a key's escape sequence in cooked mode
};

static struct tty ttys[CONSOLES];

static void terminal_answer(int console, const char *text, size_t len);

// Fresh settings, for a new session whose process group is given; with 0
// the terminal belongs to no program and typing is simply kept as typed,
// which is what the built-in prompt reads.
void tty_reset(int console, int pgid) {
    struct tty *tty = &ttys[console];
    tty->tio = (struct termios){
        .iflag = ICRNL, .oflag = 0x5, .cflag = 0xbf, .lflag = 0x8a3b,
        .cc = {[VINTR] = 3, [VQUIT] = 28, [VERASE] = 127, [VKILL] = 21, [VEOF] = 4, [VMIN] = 1, [VSTART] = 17, [VSTOP] = 19, [VSUSP] = 26},
        .ispeed = 38400, .ospeed = 38400,
    };
    tty->foreground = pgid;
    tty->q_head = tty->q_len = tty->lines = tty->edit_len = 0;
    tty->escape = 0;
    fbcon_set_reply(terminal_answer);
}

// What a terminal shows goes to its console, and to the serial port as well
// if that console is the one on the screen.
static void output(int console, const char *data, size_t len) {
    fbcon_write(console, data, len);
    if (console == fbcon_selected())
        for (size_t i = 0; i < len; i++) serial_putc(data[i]);
}

static void push(struct tty *tty, char c) {
    if (tty->q_len == sizeof tty->queue) return;  // typed far ahead of anyone reading: dropped
    tty->queue[(tty->q_head + tty->q_len++) % sizeof tty->queue] = c;
}

static void echo(int console, char c) {
    struct tty *tty = &ttys[console];
    if (!(tty->tio.lflag & ECHO)) return;
    if (c == '\n') output(console, "\r\n", 2);
    else if (c == '\t' || c >= 32) output(console, &c, 1);
    else {  // control characters are shown as ^X
        char shown[2] = {'^', (char)(c + 64)};
        output(console, shown, 2);
    }
}

static void rub_out(int console) {
    if (ttys[console].tio.lflag & ECHO) output(console, "\b \b", 3);
}

static void input(int console, int c) {
    struct tty *tty = &ttys[console];
    if (!tty->foreground) {  // nobody's terminal: for the built-in prompt, as typed
        push(tty, (char)c);
        return;
    }
    if (c == '\r' && (tty->tio.iflag & ICRNL)) c = '\n';
    if (tty->tio.lflag & ISIG) {
        int sig = c == tty->tio.cc[VINTR] ? SIGINT : c == tty->tio.cc[VQUIT] ? SIGQUIT : c == tty->tio.cc[VSUSP] ? 20 : 0;  // 20: SIGTSTP
        if (sig) {
            echo(console, (char)c);
            tty->edit_len = 0;
            signal_send_group(tty->foreground, sig);
            return;
        }
    }
    if (!(tty->tio.lflag & ICANON)) {
        push(tty, (char)c);
        echo(console, (char)c);
        return;
    }

    // Arrow keys and the like mean nothing to a line being typed here.
    if (tty->escape) {
        if (tty->escape == 1) tty->escape = c == '[' ? 2 : 0;
        else if (c >= 0x40 && c <= 0x7e) tty->escape = 0;
        return;
    }
    if (c == 27) { tty->escape = 1; return; }

    if (c == tty->tio.cc[VERASE] || c == 8) {
        if (tty->edit_len) {
            tty->edit_len--;
            rub_out(console);
        }
    } else if (c == tty->tio.cc[VKILL]) {
        while (tty->edit_len) {
            tty->edit_len--;
            rub_out(console);
        }
    } else if (c == '\n' || c == tty->tio.cc[VEOF]) {
        for (unsigned i = 0; i < tty->edit_len; i++) push(tty, tty->edit[i]);
        push(tty, c == '\n' ? '\n' : EOF_MARK);
        tty->lines++;
        tty->edit_len = 0;
        if (c == '\n') echo(console, '\n');
    } else if ((c >= 32 && c < 127) || c == '\t') {
        if (tty->edit_len < sizeof tty->edit) {
            tty->edit[tty->edit_len++] = (char)c;
            echo(console, (char)c);
        }
    }
}

// What is typed goes to the terminal on the screen. While a game has the
// screen the keys are the game's, and are left for it.
void tty_poll(void) {
    if (!fbcon_shown()) return;
    for (int c; (c = console_trygetc()) >= 0;) {
        fbcon_look_back(-1000000);  // typing returns to the present
        input(fbcon_selected(), c);
    }
}

// Forgets what has been typed and not yet read.
void tty_flush(int console) {
    struct tty *tty = &ttys[console];
    tty->q_head = tty->q_len = tty->lines = tty->edit_len = 0;
    tty->escape = 0;
}

// The number of columns and rows has changed: the programs in front on
// each terminal are told, as full-screen ones need to draw again.
void tty_resized(void) {
    for (int i = 0; i < CONSOLES; i++)
        if (ttys[i].foreground) signal_send_group(ttys[i].foreground, 28);  // SIGWINCH
}

int tty_foreground(int console) {
    return ttys[console].foreground;
}

// Does a Linux program have this terminal?
bool tty_owned(int console) {
    return ttys[console].foreground != 0;
}

// As if typed there.
void tty_inject(int console, const char *text) {
    for (; *text; text++) input(console, (unsigned char)*text);
}

// For the built-in prompt: the next character typed at a terminal no
// program owns, or -1.
int tty_take(int console) {
    struct tty *tty = &ttys[console];
    if (!tty->q_len) return -1;
    int c = (unsigned char)tty->queue[tty->q_head];
    tty->q_head = (tty->q_head + 1) % sizeof tty->queue;
    tty->q_len--;
    return c;
}

// Is a program reading keys as they come, as full-screen programs do?
bool tty_raw(int console) {
    return ttys[console].foreground && !(ttys[console].tio.lflag & ICANON);
}

bool tty_readable(int console) {
    struct tty *tty = &ttys[console];
    return (tty->tio.lflag & ICANON) ? tty->lines > 0 : tty->q_len > 0;
}

int64_t tty_read(int console, void *buf, uint64_t len) {
    struct tty *tty = &ttys[console];
    tty_poll();
    // Typing is for the job in front. One in the background that reads is
    // stopped until it is brought forward; a program of some other session
    // (one that has cut itself loose from the terminal) is refused.
    if (tty->foreground && current->pgid != tty->foreground) {
        const process_t *front = process_find(tty->foreground);
        if (front && front->sid != current->sid) return -EIO;
        if (front) {
            if (!signal_would_stop(current, 21)) return -EIO;  // SIGTTIN
            signal_send_group(current->pgid, 21);
            return -ERESTARTSYS;
        }
    }
    if (!tty_readable(console)) {
        if (!(tty->tio.lflag & ICANON) && tty->tio.cc[VMIN] == 0) return 0;  // asked not to wait
        process_block(WAIT_TTY);
        return -ERESTARTSYS;
    }
    uint64_t n = 0;
    while (n < len && tty->q_len) {
        char c = tty->queue[tty->q_head];
        tty->q_head = (tty->q_head + 1) % sizeof tty->queue;
        tty->q_len--;
        if (tty->tio.lflag & ICANON) {
            if (c == EOF_MARK) { tty->lines--; break; }  // nothing before it means end of input
            ((char *)buf)[n++] = c;
            if (c == '\n') { tty->lines--; break; }
        } else {
            ((char *)buf)[n++] = c;
        }
    }
    return (int64_t)n;
}

int64_t tty_write(int console, const void *buf, uint64_t len) {
    // Unless the program has turned output processing off, a newline is
    // sent to the terminal as carriage return and line feed.
    struct tty *tty = &ttys[console];
    const char *text = buf;
    bool add_return = (tty->tio.oflag & OPOST) && (tty->tio.oflag & ONLCR);
    uint64_t start = 0;
    for (uint64_t i = 0; add_return && i < len; i++) {
        if (text[i] != '\n') continue;
        output(console, text + start, i - start);
        output(console, "\r\n", 2);
        start = i + 1;
    }
    output(console, text + start, len - start);
    return (int64_t)len;
}

// What the terminal says back when a program asks it something (the cursor
// position, its colours) arrives as if typed. Only a program reading keys
// as they come can be the one asking.
static void terminal_answer(int console, const char *text, size_t len) {
    struct tty *tty = &ttys[console];
    if (!tty->foreground || (tty->tio.lflag & ICANON)) return;
    for (size_t i = 0; i < len; i++) push(tty, text[i]);
}

int64_t tty_ioctl(int console, uint64_t request, uint64_t arg) {
    struct tty *tty = &ttys[console];
    switch (request) {
    case 0x5401: case 0x802c542a: {  // TCGETS, TCGETS2
        uint64_t size = request == 0x5401 ? TERMIOS_OLD : TERMIOS_NEW;
        if (!process_range_ok(current, arg, size, true)) return -EFAULT;
        memcpy((void *)arg, &tty->tio, size);
        return 0;
    }
    case 0x5402: case 0x5403: case 0x5404:              // TCSETS, TCSETSW, TCSETSF
    case 0x402c542b: case 0x402c542c: case 0x402c542d: {  // and the same three for the newer structure
        uint64_t size = request < 0x10000 ? TERMIOS_OLD : TERMIOS_NEW;
        if (!process_range_ok(current, arg, size, false)) return -EFAULT;
        memcpy(&tty->tio, (const void *)arg, size);
        if ((request & 0xff) == 0x04 || (request & 0xff) == 0x2d) tty->q_head = tty->q_len = tty->lines = tty->edit_len = 0;  // "flush": drop unread input
        return 0;
    }
    case 0x5413: {  // TIOCGWINSZ
        if (!process_range_ok(current, arg, 8, true)) return -EFAULT;
        uint16_t size[4] = {(uint16_t)fbcon_rows(), (uint16_t)fbcon_columns(), (uint16_t)fbcon_width(), (uint16_t)fbcon_height()};
        memcpy((void *)arg, size, sizeof size);
        return 0;
    }
    case 0x540f:  // TIOCGPGRP
        if (!process_range_ok(current, arg, 4, true)) return -EFAULT;
        *(int *)arg = tty->foreground;
        return 0;
    case 0x5410:  // TIOCSPGRP
        if (!process_range_ok(current, arg, 4, false)) return -EFAULT;
        tty->foreground = *(const int *)arg;
        return 0;
    case 0x541b:  // FIONREAD
        if (!process_range_ok(current, arg, 4, true)) return -EFAULT;
        *(int *)arg = (int)tty->q_len;
        return 0;
    case 0x540e:  // TIOCSCTTY
    case 0x5414:  // TIOCSWINSZ: the screen is the size it is
        return 0;
    case 0x540a: return 0;  // TCXONC: holding output back and letting it go, which nothing here does
    case 0x540b:  // TCFLSH: drop unread input
        tty->q_head = tty->q_len = tty->lines = tty->edit_len = 0;
        return 0;
    }
    if (request == 0x80045430) return -ENOTTY;  // TIOCGPTN: "which pseudo-terminal is this?" It is not one.
    // Reported once each, to show what is still missing.
    static uint64_t seen[8];
    // Requests meant for a PC's own console (its keyboard mode, its virtual
    // terminals) are asked on the off chance: "not that kind of terminal".
    if ((request >> 8) == 0x4b || (request >> 8) == 0x56) return -ENOTTY;
    for (int i = 0; i < 8; i++) {
        if (seen[i] == request) break;
        if (!seen[i]) {
            seen[i] = request;
            linux_note("linux: %s: terminal request 0x%lx is not implemented\n", current->name, request);
            break;
        }
    }
    return -ENOTTY;
}
