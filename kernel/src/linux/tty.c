#include "console.h"
#include "fbcon.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/process.h"

// The terminal Linux programs talk to: the console, with the line discipline
// in between. In its default "cooked" mode it collects a line with echo and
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

enum { VINTR, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN };  // indexes into cc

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

static struct termios tio;
static int foreground;         // the process group that owns the terminal
static char queue[4096];       // input ready for programs to read
static unsigned q_head, q_len;
static unsigned lines;         // complete lines in the queue (cooked mode)
static char edit[1024];        // the line being typed (cooked mode)
static unsigned edit_len;

static void terminal_answer(const char *text, size_t len);

void tty_reset(int pgid) {
    tio = (struct termios){
        .iflag = ICRNL, .oflag = 0x5, .cflag = 0xbf, .lflag = 0x8a3b,
        .cc = {[VINTR] = 3, [VQUIT] = 28, [VERASE] = 127, [VKILL] = 21, [VEOF] = 4, [VMIN] = 1},
        .ispeed = 38400, .ospeed = 38400,
    };
    foreground = pgid;
    q_head = q_len = lines = edit_len = 0;
    fbcon_set_reply(pgid ? terminal_answer : NULL);
}

static void push(char c) {
    if (q_len == sizeof queue) return;  // typed far ahead of anyone reading: dropped
    queue[(q_head + q_len++) % sizeof queue] = c;
}

static void echo(char c) {
    if (!(tio.lflag & ECHO)) return;
    if (c == '\n' || c == '\t' || c >= 32) kputc(c);
    else {  // control characters are shown as ^X
        kputc('^');
        kputc((char)(c + 64));
    }
}

static void input(int c) {
    static int escape;  // skipping a key's escape sequence in cooked mode
    if (c == '\r' && (tio.iflag & ICRNL)) c = '\n';
    if (tio.lflag & ISIG) {
        int sig = c == tio.cc[VINTR] ? SIGINT : c == tio.cc[VQUIT] ? SIGQUIT : 0;
        if (sig) {
            echo((char)c);
            edit_len = 0;
            signal_send_group(foreground, sig);
            return;
        }
    }
    if (!(tio.lflag & ICANON)) {
        push((char)c);
        echo((char)c);
        return;
    }

    // Arrow keys and the like mean nothing to a line being typed here.
    if (escape) {
        if (escape == 1) escape = c == '[' ? 2 : 0;
        else if (c >= 0x40 && c <= 0x7e) escape = 0;
        return;
    }
    if (c == 27) { escape = 1; return; }

    if (c == tio.cc[VERASE] || c == 8) {
        if (edit_len) {
            edit_len--;
            if (tio.lflag & ECHO) kprintf("\b \b");
        }
    } else if (c == tio.cc[VKILL]) {
        while (edit_len) {
            edit_len--;
            if (tio.lflag & ECHO) kprintf("\b \b");
        }
    } else if (c == '\n' || c == tio.cc[VEOF]) {
        for (unsigned i = 0; i < edit_len; i++) push(edit[i]);
        push(c == '\n' ? '\n' : EOF_MARK);
        lines++;
        edit_len = 0;
        if (c == '\n') echo('\n');
    } else if ((c >= 32 && c < 127) || c == '\t') {
        if (edit_len < sizeof edit) {
            edit[edit_len++] = (char)c;
            echo((char)c);
        }
    }
}

void tty_poll(void) {
    for (int c; (c = console_trygetc()) >= 0;) input(c);
}

// Is a program reading keys as they come, as full-screen programs do?
// Kernel messages then go to the serial port only, not over its display.
bool tty_raw(void) {
    return foreground && !(tio.lflag & ICANON);
}

bool tty_readable(void) {
    return (tio.lflag & ICANON) ? lines > 0 : q_len > 0;
}

int64_t tty_read(void *buf, uint64_t len) {
    tty_poll();
    if (!tty_readable()) {
        if (!(tio.lflag & ICANON) && tio.cc[VMIN] == 0) return 0;  // asked not to wait
        process_block(WAIT_TTY);
        return -ERESTARTSYS;
    }
    uint64_t n = 0;
    while (n < len && q_len) {
        char c = queue[q_head];
        q_head = (q_head + 1) % sizeof queue;
        q_len--;
        if (tio.lflag & ICANON) {
            if (c == EOF_MARK) { lines--; break; }  // nothing before it means end of input
            ((char *)buf)[n++] = c;
            if (c == '\n') { lines--; break; }
        } else {
            ((char *)buf)[n++] = c;
        }
    }
    return (int64_t)n;
}

int64_t tty_write(const void *buf, uint64_t len) {
    // Unless the program has turned output processing off, a newline is
    // sent to the terminal as carriage return and line feed.
    const char *text = buf;
    bool add_return = (tio.oflag & OPOST) && (tio.oflag & ONLCR);
    uint64_t start = 0;
    for (uint64_t i = 0; add_return && i < len; i++) {
        if (text[i] != '\n') continue;
        kwrite(text + start, i - start);
        kwrite("\r\n", 2);
        start = i + 1;
    }
    kwrite(text + start, len - start);
    return (int64_t)len;
}

// What the terminal says back when a program asks it something (the cursor
// position, its colours) arrives as if typed. Only a program reading keys
// as they come can be the one asking.
static void terminal_answer(const char *text, size_t len) {
    if (tio.lflag & ICANON) return;
    for (size_t i = 0; i < len; i++) push(text[i]);
}

int64_t tty_ioctl(uint64_t request, uint64_t arg) {
    switch (request) {
    case 0x5401: case 0x802c542a: {  // TCGETS, TCGETS2
        uint64_t size = request == 0x5401 ? TERMIOS_OLD : TERMIOS_NEW;
        if (!process_range_ok(current, arg, size, true)) return -EFAULT;
        memcpy((void *)arg, &tio, size);
        return 0;
    }
    case 0x5402: case 0x5403: case 0x5404:              // TCSETS, TCSETSW, TCSETSF
    case 0x402c542b: case 0x402c542c: case 0x402c542d: {  // and the same three for the newer structure
        uint64_t size = request < 0x10000 ? TERMIOS_OLD : TERMIOS_NEW;
        if (!process_range_ok(current, arg, size, false)) return -EFAULT;
        memcpy(&tio, (const void *)arg, size);
        if ((request & 0xff) == 0x04 || (request & 0xff) == 0x2d) q_head = q_len = lines = edit_len = 0;  // "flush": drop unread input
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
        *(int *)arg = foreground;
        return 0;
    case 0x5410:  // TIOCSPGRP
        if (!process_range_ok(current, arg, 4, false)) return -EFAULT;
        foreground = *(const int *)arg;
        return 0;
    case 0x541b:  // FIONREAD
        if (!process_range_ok(current, arg, 4, true)) return -EFAULT;
        *(int *)arg = (int)q_len;
        return 0;
    case 0x540e:  // TIOCSCTTY
    case 0x5414:  // TIOCSWINSZ: the screen is the size it is
        return 0;
    case 0x540b:  // TCFLSH: drop unread input
        q_head = q_len = lines = edit_len = 0;
        return 0;
    }
    if (request == 0x80045430) return -ENOTTY;  // TIOCGPTN: "which pseudo-terminal is this?" It is not one.
    // Reported once each, to show what is still missing.
    static uint64_t seen[8];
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
