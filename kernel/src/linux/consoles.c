#include "linux/consoles.h"
#include "io.h"
#include "lib.h"
#include "linux/process.h"
#include "linux/store.h"
#include "linux/vfs.h"
#include "mm.h"
#include "rtc.h"
#include "time.h"
#include <stdarg.h>

// Colours of the status line.
#define BLUE   0x61afef
#define GREEN  0x98c379
#define ORANGE 0xd77757
#define SOFT   0x9aa0ab
#define GREY   0x5c6370
#define DARK   0x101218

static struct {
    const char *name;
    int pid;  // of the program running on it; 0 for none
} consoles[CONSOLES] = {{"home", 0}, {"claude", 0}, {"shell", 0}, {"python", 0}};

static int wanted = -1;          // a console asked for, to be shown at the next tick
static char typed[256];          // something to type at the built-in prompt once it is shown
static int utc_offset;           // minutes to add to UTC for the clock
static uint64_t home_retry_at;   // the start screen is restarted if it ends, but not in a tight loop
static uint64_t home_started_at;
static bool home_own;            // the start screen running is the user's own copy
static bool home_own_broken;     // which ended as soon as it was started, so is not used again
static uint64_t status_at;
static uint32_t status_seen;
static bool started;
static uint64_t started_at;
static char zone[64] = "UTC";    // the time zone, as a name under /usr/share/zoneinfo

// Requests to carry out at start-up, in the form /dev/conjure takes them.
// The Settings page of the start screen writes this file.
#define SETTINGS  "/root/.config/conjure/settings"
#define ZONE_INFO "/usr/share/zoneinfo/"

#define HOME_OWN      "/root/.config/conjure/home.py"
#define HOME_BUILT_IN "/boot/apps/home.py"

static bool exists(const char *path) {
    inode_t *inode;
    return vfs_lookup(vfs_root(), path, true, &inode) == 0;
}

static void say(int console, const char *text) {
    fbcon_write(console, text, strlen(text));
}

// Starts the program that belongs on a console, on a cleared screen.
static void start(int console) {
    const char *argv[4];
    int argc = 0;
    const char *shell = exists("/bin/bash") ? "bash" : "sh";
    switch (console) {
    case CONSOLE_HOME:
        // The start screen is a Python program; a copy under /root, which
        // is kept and can be changed, is preferred to the one built in.
        home_own = !home_own_broken && exists(HOME_OWN);
        home_started_at = time_us();
        if (exists("/usr/bin/python3") && (home_own || exists(HOME_BUILT_IN))) {
            argv[argc++] = "python3";
            argv[argc++] = home_own ? HOME_OWN : HOME_BUILT_IN;
        } else {
            argv[argc++] = shell;
        }
        break;
    case CONSOLE_CLAUDE:
        if (exists("/usr/bin/claude")) {
            argv[argc++] = "claude";
        } else {
            argv[argc++] = "sh";
            argv[argc++] = "-c";
            argv[argc++] = "echo 'Claude Code is not part of this system image.'; echo 'Build it in with:  make run CLAUDE_CODE=1'; echo; "
                           "echo 'Press Enter to go back.'; read line";
        }
        break;
    default:
        argv[argc++] = shell;
    }
    say(console, "\x1b" "c");
    int pid = linux_spawn(console, argc, argv, "/root");
    if (pid < 0) {
        char text[96];
        ksnprintf(text, sizeof text, "Could not start %s (error %d).\r\n", argv[0], -pid);
        say(console, text);
        return;
    }
    consoles[console].pid = pid;
}

void console_switch(int console) {
    if (console >= 0 && console < CONSOLES) wanted = console;
}

bool consoles_linux_focused(void) {
    int shown = fbcon_selected();
    return shown != CONSOLE_PYTHON || tty_owned(shown);
}

// ---- the status line ----

static void status_line(void) {
    char text[32];
    unsigned c = 0, cols = fbcon_columns();
    int shown = fbcon_selected();
    fbcon_status_clear();
    for (int i = 0; i < CONSOLES; i++) {
        bool on = i == shown;
        ksnprintf(text, sizeof text, " %d ", i + 1);
        c = fbcon_status_text(c, text, on ? DARK : GREY, on ? BLUE : FBCON_STATUS_BG, false);
        ksnprintf(text, sizeof text, "%s ", consoles[i].name);
        c = fbcon_status_text(c, text, on ? DARK : SOFT, on ? BLUE : FBCON_STATUS_BG, on);
        // Something has been written there since it was last looked at.
        // (Not the start screen: it redraws its clock, which is not news.)
        if (!on && i != CONSOLE_HOME && fbcon_unseen(i)) c = fbcon_status_text(c, i == CONSOLE_CLAUDE ? "✻ " : "• ", ORANGE, FBCON_STATUS_BG, false);
        c++;
    }
    if (fbcon_looking_back() && cols >= 100) {
        ksnprintf(text, sizeof text, " ↑ %u lines back ", fbcon_looking_back());
        fbcon_status_text(c + 1, text, DARK, ORANGE, false);
    }
    if (cols < 80) {
        fbcon_status_show();
        return;
    }
    uint64_t now = rtc_now() + (uint64_t)((int64_t)utc_offset * 60);
    ksnprintf(text, sizeof text, "%02lu:%02lu", now / 3600 % 24, now / 60 % 60);
    fbcon_status_text(cols - 7, text, 0xd0d0d0, FBCON_STATUS_BG, true);
    unsigned at = cols - 10;
    if (store_active()) {
        ksnprintf(text, sizeof text, "%lu MiB", store_used_kib() >> 10);
        at -= (unsigned)strlen(text);
        fbcon_status_text(at, text, SOFT, FBCON_STATUS_BG, false);
        fbcon_status_text(at - 2, "▪", BLUE, FBCON_STATUS_BG, false);
        at -= 5;
    }
    bool online = socket_address() != 0;
    at -= online ? 6 : 7;
    fbcon_status_text(at, online ? "online" : "offline", SOFT, FBCON_STATUS_BG, false);
    fbcon_status_text(at - 2, online ? "●" : "○", online ? GREEN : GREY, FBCON_STATUS_BG, false);
    fbcon_status_show();
}

// Everything the status line shows, squeezed into a number, to tell when it
// needs drawing again.
static uint32_t status_signature(void) {
    uint32_t s = (uint32_t)fbcon_selected() | (uint32_t)(rtc_now() / 60 % 1440) << 4 | (uint32_t)(socket_address() != 0) << 16;
    for (int i = 0; i < CONSOLES; i++) s |= (uint32_t)fbcon_unseen(i) << (17 + i);
    return s ^ (uint32_t)(store_active() ? store_used_kib() >> 10 : 0) << 21 ^ (uint32_t)utc_offset << 8 ^ fbcon_looking_back() * 2654435761u ^
           fbcon_columns() << 24;
}

// ---- looking after the consoles ----

// The whole of a small text file; false if there is none.
static bool read_text(const char *path, char *buf, size_t size) {
    inode_t *inode;
    if (vfs_lookup(vfs_root(), path, true, &inode) != 0 || !inode_is(inode, S_IFREG)) return false;
    int64_t n = vfs_read(inode, 0, buf, size - 1);
    if (n < 0) return false;
    buf[n] = '\0';
    return true;
}

// The time zone programs find in /etc/localtime. False for a name there is
// no zone of in the image.
static bool set_zone(const char *name, size_t len) {
    char path[sizeof ZONE_INFO + sizeof zone];
    inode_t *inode;
    if (!len || len >= sizeof zone || name[0] == '/') return false;
    for (size_t i = 0; i < len; i++) {
        char ch = name[i];
        bool letter = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
        if (!letter && ch != '_' && ch != '-' && ch != '+' && ch != '/') return false;  // (no dots: nothing leads out of the directory)
    }
    ksnprintf(path, sizeof path, "%s%.*s", ZONE_INFO, (int)len, name);
    if (vfs_lookup(vfs_root(), path, true, &inode) != 0 || !inode_is(inode, S_IFREG)) return false;
    vfs_set_link("/etc/localtime", path);
    memcpy(zone, name, len);
    zone[len] = '\0';
    return true;
}

void consoles_init(void) {
    static char text[2048];
    for (int i = 0; i < CONSOLES; i++) tty_reset(i, 0);
    started = true;
    started_at = time_us();
    wanted = CONSOLE_HOME;

    // The zone the image was built with, unless the settings name another.
    if (read_text("/etc/timezone", text, sizeof text)) {
        size_t len = 0;
        while (text[len] && text[len] != '\n') len++;
        set_zone(text, len);
    }
    if (read_text(SETTINGS, text, sizeof text)) {
        for (char *line = text; *line;) {
            char *end = line;
            while (*end && *end != '\n') end++;
            if (end > line && *line != '#' && consoles_control(line, (uint64_t)(end - line)) < 0)
                kprintf("consoles: %s: not understood: %.*s\n", SETTINGS, (int)(end - line), line);
            line = *end ? end + 1 : end;
        }
    }
}

void consoles_tick(void) {
    if (!started) return;
    uint64_t now = time_us();

    // Programs that have ended. Leaving one returns to the start screen;
    // the start screen itself is simply started again.
    for (int i = 0; i < CONSOLES; i++) {
        int status;
        if (!consoles[i].pid || !linux_collect(consoles[i].pid, &status)) continue;
        linux_end_session(consoles[i].pid);
        consoles[i].pid = 0;
        tty_reset(i, 0);
        fbcon_reset_modes(i);
        if (i == CONSOLE_HOME) {
            home_retry_at = now + 1000000;
            // A start screen of the user's own that fails at once (a slip
            // while changing it, most likely) must not leave the machine
            // without one: the built-in one takes over until a restart.
            if (home_own && status != 0 && now - home_started_at < 3000000) {
                home_own_broken = true;
                kprintf("consoles: %s ended with status %d as soon as it started; using the built-in start screen\n", HOME_OWN, status);
            }
        } else if (i == fbcon_selected()) {
            wanted = CONSOLE_HOME;
        }
    }
    if (!consoles[CONSOLE_HOME].pid && now >= home_retry_at) {
        home_retry_at = now + 1000000;
        start(CONSOLE_HOME);
    }

    // A game has the whole screen while it runs; switching waits for it.
    if (wanted >= 0 && fbcon_shown()) {
        int console = wanted;
        wanted = -1;
        if (console != CONSOLE_PYTHON && !consoles[console].pid) start(console);
        fbcon_select(console);
        status_at = 0;
        if (console == CONSOLE_PYTHON && typed[0]) {
            tty_inject(CONSOLE_PYTHON, typed);
            typed[0] = '\0';
        }
    }

    // The built-in prompt prints its greeting just as the start screen
    // takes over; that is not news worth a mark in the status line.
    if (now - started_at < 1000000) fbcon_mark_seen(CONSOLE_PYTHON);

    if (now >= status_at) {
        status_at = now + 250000;
        uint32_t signature = status_signature() + 1;
        if (signature != status_seen) {
            status_seen = signature;
            status_line();
        }
    }
}

// ---- what the start screen can ask for, and find out ----

static bool starts_with(const char *text, uint64_t len, const char *word) {
    size_t n = strlen(word);
    return len >= n && memcmp(text, word, n) == 0;
}

int64_t consoles_control(const char *text, uint64_t len) {
    uint64_t n = len;
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r' || text[n - 1] == ' ')) n--;
    if (starts_with(text, n, "switch ") && n == 8 && text[7] >= '1' && text[7] < '1' + CONSOLES) {
        console_switch(text[7] - '1');
    } else if (starts_with(text, n, "python ") && n - 7 < sizeof typed - 1) {
        memcpy(typed, text + 7, n - 7);
        typed[n - 7] = '\r';
        typed[n - 6] = '\0';
        console_switch(CONSOLE_PYTHON);
    } else if (starts_with(text, n, "text-size ")) {
        // "auto", or the width and height of a character in pixels, as
        // /proc/conjure lists them: "12x24".
        const char *want = text + 10;
        uint64_t len = n - 10;
        int size = -2;
        unsigned w, h;
        char name[16];
        if (len == 4 && memcmp(want, "auto", 4) == 0) size = -1;
        for (unsigned i = 0; size == -2 && fbcon_text_size(i, &w, &h); i++) {
            ksnprintf(name, sizeof name, "%ux%u", w, h);
            if (strlen(name) == len && memcmp(name, want, len) == 0) size = (int)i;
        }
        if (size == -2 || !fbcon_set_text_size(size)) return -22;
        tty_resized();
        status_at = 0;
    } else if (starts_with(text, n, "time-zone ")) {
        if (!set_zone(text + 10, n - 10)) return -22;
    } else if (n == 8 && memcmp(text, "trace on", 8) == 0) {
        linux_trace = true;
    } else if (n == 9 && memcmp(text, "trace off", 9) == 0) {
        linux_trace = false;
    } else if (starts_with(text, n, "utc-offset ")) {
        int sign = 1, value = 0;
        uint64_t i = 11;
        if (i < n && text[i] == '-') sign = -1, i++;
        for (; i < n && text[i] >= '0' && text[i] <= '9'; i++) value = value * 10 + (text[i] - '0');
        if (value <= 24 * 60) utc_offset = sign * value;
    } else {
        return -22;  // EINVAL
    }
    return (int64_t)len;
}

// Adds a line to the description, if it fits.
static void line(char *buf, size_t size, int *n, const char *fmt, ...) {
    if ((size_t)*n + 1 >= size) return;
    va_list args;
    va_start(args, fmt);
    int more = kvsnprintf(buf + *n, size - (size_t)*n, fmt, args);
    va_end(args);
    if (more > 0) *n = (size_t)*n + (size_t)more < size ? *n + more : (int)size - 1;
}

int consoles_describe(char *buf, size_t size) {
    int n = 0;
    unsigned w, h;
    line(buf, size, &n, "shown: %d\n", fbcon_selected() + 1);
    for (int i = 0; i < CONSOLES; i++)
        line(buf, size, &n, "console %d: %s %s\n", i + 1, consoles[i].name, i == CONSOLE_PYTHON || consoles[i].pid ? "running" : "idle");
    uint32_t ip = socket_address(), gateway = socket_gateway(), dns = socket_dns_server();
    if (ip) line(buf, size, &n, "address: %u.%u.%u.%u\n", ip & 0xff, ip >> 8 & 0xff, ip >> 16 & 0xff, ip >> 24);
    if (ip && gateway) line(buf, size, &n, "gateway: %u.%u.%u.%u\n", gateway & 0xff, gateway >> 8 & 0xff, gateway >> 16 & 0xff, gateway >> 24);
    if (ip && dns) line(buf, size, &n, "dns: %u.%u.%u.%u\n", dns & 0xff, dns >> 8 & 0xff, dns >> 16 & 0xff, dns >> 24);
    const uint8_t *mac = socket_hardware_address();
    if (mac) line(buf, size, &n, "network-card: %02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    if (store_active()) line(buf, size, &n, "storage: %lu %lu\n", store_used_kib(), store_size_kib());
    line(buf, size, &n, "memory: %lu %lu\n", pmm_total_kb() - pmm_free_kb(), pmm_total_kb());
    line(buf, size, &n, "claude: %s\n", exists("/usr/bin/claude") ? "installed" : "absent");
    line(buf, size, &n, "screen: %u %u\n", fbcon_columns(), fbcon_rows());
    line(buf, size, &n, "resolution: %u %u\n", fbcon_pixels_wide(), fbcon_pixels_high());
    fbcon_text_size_now(&w, &h);
    line(buf, size, &n, "text-size: %ux%u %s\n", w, h, fbcon_text_size_chosen() < 0 ? "auto" : "set");
    line(buf, size, &n, "text-sizes:");
    for (unsigned i = 0; fbcon_text_size(i, &w, &h); i++) line(buf, size, &n, " %ux%u", w, h);
    line(buf, size, &n, "\n");
    line(buf, size, &n, "time-zone: %s\n", zone);
    line(buf, size, &n, "uptime: %lu\n", time_us() / 1000000);

    // The processor's name for itself, if it has one.
    uint32_t regs[13] = {0}, top, unused;
    cpuid(0x80000000, 0, &top, &unused, &unused, &unused);
    if (top >= 0x80000004) {
        for (uint32_t i = 0; i < 3; i++) cpuid(0x80000002 + i, 0, &regs[4 * i], &regs[4 * i + 1], &regs[4 * i + 2], &regs[4 * i + 3]);
        const char *name = (const char *)regs;
        while (*name == ' ') name++;
        line(buf, size, &n, "processor: %s\n", name);
    }
    return n;
}
