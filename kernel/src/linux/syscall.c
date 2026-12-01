#include "console.h"
#include "cpu.h"
#include "fbcon.h"
#include "io.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/process.h"
#include "poll.h"
#include "rtc.h"
#include "time.h"

// The Linux x86-64 system calls implemented so far. Numbers and argument
// layouts are Linux's; anything not listed returns ENOSYS and is logged once,
// which is how the next thing to implement gets found.

#define USER_TOP 0x0000800000000000ULL

enum {
    SYS_read = 0, SYS_write = 1, SYS_open = 2, SYS_close = 3, SYS_stat = 4, SYS_fstat = 5, SYS_lstat = 6,
    SYS_lseek = 8, SYS_mmap = 9, SYS_mprotect = 10, SYS_munmap = 11, SYS_brk = 12, SYS_rt_sigaction = 13,
    SYS_rt_sigprocmask = 14, SYS_ioctl = 16, SYS_writev = 20, SYS_access = 21, SYS_sched_yield = 24,
    SYS_madvise = 28, SYS_nanosleep = 35, SYS_getpid = 39, SYS_exit = 60, SYS_uname = 63, SYS_fcntl = 72,
    SYS_getcwd = 79, SYS_readlink = 89, SYS_gettimeofday = 96, SYS_getuid = 102, SYS_getgid = 104,
    SYS_geteuid = 107, SYS_getegid = 108, SYS_getppid = 110, SYS_sigaltstack = 131, SYS_prctl = 157, SYS_arch_prctl = 158,
    SYS_gettid = 186, SYS_time = 201, SYS_set_tid_address = 218, SYS_clock_gettime = 228,
    SYS_exit_group = 231, SYS_openat = 257, SYS_newfstatat = 262, SYS_readlinkat = 267, SYS_faccessat = 269,
    SYS_set_robust_list = 273, SYS_prlimit64 = 302, SYS_getrandom = 318, SYS_rseq = 334,
};

static bool user_ok(uint64_t ptr, uint64_t len) {
    return ptr && ptr < USER_TOP && len <= USER_TOP - ptr;
}

// ---- the terminal: file descriptors 0, 1 and 2 ----

static char line[512];  // input typed but not yet read by the program
static unsigned line_len, line_pos;

static int64_t tty_write(uint64_t buf, uint64_t len) {
    if (!len) return 0;
    if (!user_ok(buf, len)) return -EFAULT;
    for (uint64_t i = 0; i < len; i++) kputc(((const char *)buf)[i]);
    return (int64_t)len;
}

// Line-at-a-time input with echo, as a terminal in its default mode gives:
// Backspace edits, Enter delivers the line, Ctrl-D ends the input, Ctrl-C
// ends the program.
static int64_t tty_read(uint64_t buf, uint64_t len) {
    if (!len) return 0;
    if (!user_ok(buf, len)) return -EFAULT;
    if (line_pos == line_len) {
        line_len = line_pos = 0;
        for (;;) {
            int c = console_getc();
            if (c == 27) {  // an arrow key or similar: skip the whole sequence
                if (console_getc() == '[')
                    do c = console_getc(); while (c < 0x40 || c > 0x7e);
                continue;
            }
            if (c == 3) {
                kprintf("^C\n");
                linux_exit(128 + 2);
            }
            if (c == 4) {
                if (!line_len) return 0;
                break;
            }
            if (c == 127 || c == 8) {
                if (line_len) {
                    line_len--;
                    kprintf("\b \b");
                }
                continue;
            }
            if (c == '\r') c = '\n';
            if (c != '\n' && c != '\t' && (c < 32 || c > 126)) continue;
            if (line_len == sizeof line - 1 && c != '\n') continue;
            line[line_len++] = (char)c;
            kputc((char)c);
            if (c == '\n') break;
        }
    }
    uint64_t n = line_len - line_pos;
    if (n > len) n = len;
    memcpy((void *)buf, line + line_pos, n);
    line_pos += n;
    return (int64_t)n;
}

static int64_t tty_stat(uint64_t out) {
    // struct stat, 144 bytes: a character device, as a terminal is.
    if (!user_ok(out, 144)) return -EFAULT;
    uint64_t st[18] = {0};
    st[1] = 3;                     // st_ino
    st[2] = 1;                     // st_nlink
    st[3] = 0020000 | 0620;        // st_mode (and st_uid in the upper half: 0)
    st[5] = (136 << 8) | 0;        // st_rdev: a pseudo-terminal
    st[7] = 1024;                  // st_blksize
    memcpy((void *)out, st, sizeof st);
    return 0;
}

static int64_t tty_ioctl(uint64_t request, uint64_t arg) {
    switch (request) {
    case 0x5401: {  // TCGETS: the default cooked mode
        if (!user_ok(arg, 36)) return -EFAULT;
        struct { uint32_t iflag, oflag, cflag, lflag; uint8_t line, cc[19]; } t = {
            .iflag = 0x100, .oflag = 0x5, .cflag = 0xbf, .lflag = 0x803b,
            .cc = {3, 28, 127, 21, 4, 0, 1},  // interrupt, quit, erase, kill, end of file, time, min
        };
        memcpy((void *)arg, &t, 36);
        return 0;
    }
    case 0x5402: case 0x5403: case 0x5404:  // TCSETS and friends: accepted, not acted on yet
        return 0;
    case 0x5413: {  // TIOCGWINSZ
        if (!user_ok(arg, 8)) return -EFAULT;
        uint16_t size[4] = {(uint16_t)fbcon_rows(), (uint16_t)fbcon_columns(), 0, 0};
        memcpy((void *)arg, size, sizeof size);
        return 0;
    }
    }
    return -ENOTTY;
}

// ---- everything else ----

static int64_t copy_out_string(uint64_t buf, uint64_t size, const char *s) {
    uint64_t n = strlen(s);
    if (!user_ok(buf, size)) return -EFAULT;
    if (n > size) n = size;
    memcpy((void *)buf, s, n);
    return (int64_t)n;
}

static int64_t sys_clock_gettime(uint64_t clock, uint64_t out) {
    if (!user_ok(out, 16)) return -EFAULT;
    uint64_t us = time_us();
    // Clock 0 is the wall clock; the rest count from boot.
    int64_t ts[2] = {(int64_t)(clock == 0 ? rtc_now() : us / 1000000), (int64_t)(us % 1000000) * 1000};
    memcpy((void *)out, ts, sizeof ts);
    return 0;
}

static void unimplemented(const struct user_regs *r) {
    static uint64_t seen[8];
    if (r->rax < 512) {
        if (seen[r->rax / 64] & (1ULL << (r->rax % 64))) return;
        seen[r->rax / 64] |= 1ULL << (r->rax % 64);
    }
    kprintf("linux: %s: system call %lu is not implemented (arguments 0x%lx, 0x%lx, 0x%lx)\n", linux_name(),
            r->rax, r->rdi, r->rsi, r->rdx);
}

void linux_syscall_reset(void) {
    line_len = line_pos = 0;
}

void syscall_dispatch(struct user_regs *r) {
    // Drivers are polled, so a busy program has to give them a turn here.
    static uint64_t next_poll;
    uint64_t now = time_us();
    if (now >= next_poll) {
        next_poll = now + 2000;
        poll_devices();
    }

    uint64_t a = r->rdi, b = r->rsi, c = r->rdx, d = r->r10;
    int64_t ret;
    switch (r->rax) {
    case SYS_read: ret = a == 0 ? tty_read(b, c) : -EBADF; break;
    case SYS_write: ret = (a == 1 || a == 2) ? tty_write(b, c) : -EBADF; break;
    case SYS_writev: {
        if (a != 1 && a != 2) { ret = -EBADF; break; }
        if (c > 1024 || !user_ok(b, c * 16)) { ret = -EFAULT; break; }
        const uint64_t *iov = (const uint64_t *)b;
        ret = 0;
        for (uint64_t i = 0; i < c; i++) {
            int64_t n = tty_write(iov[2 * i], iov[2 * i + 1]);
            if (n < 0) { if (!ret) ret = n; break; }
            ret += n;
        }
        break;
    }
    case SYS_close: ret = a <= 2 ? 0 : -EBADF; break;
    case SYS_fstat: ret = a <= 2 ? tty_stat(b) : -EBADF; break;
    case SYS_newfstatat:
        // Only the "this descriptor itself" form; there are no files to name yet.
        ret = ((d & 0x1000) && a <= 2 && user_ok(b, 1) && *(const char *)b == '\0') ? tty_stat(c) : -ENOENT;
        break;
    case SYS_ioctl: ret = a <= 2 ? tty_ioctl(b, c) : -EBADF; break;
    case SYS_fcntl: ret = a <= 2 ? (b == 3 ? 2 : 0) : -EBADF; break;  // F_GETFL says read/write
    case SYS_lseek: ret = -ESPIPE; break;

    case SYS_open: case SYS_openat: case SYS_stat: case SYS_lstat: case SYS_access: case SYS_faccessat:
        ret = -ENOENT;  // no filesystem yet
        break;
    case SYS_readlink: case SYS_readlinkat: {
        // The one link programs ask about: their own executable.
        uint64_t path = r->rax == SYS_readlink ? a : b, buf = r->rax == SYS_readlink ? b : c;
        uint64_t size = r->rax == SYS_readlink ? c : d;
        if (!user_ok(path, 15)) { ret = -EFAULT; break; }
        if (memcmp((const char *)path, "/proc/self/exe", 15) != 0) { ret = -ENOENT; break; }
        char exe[80];
        ksnprintf(exe, sizeof exe, "/bin/%s", linux_name());
        ret = copy_out_string(buf, size, exe);
        break;
    }
    case SYS_getcwd:
        if (b < 2) { ret = -ERANGE; break; }
        ret = copy_out_string(a, 2, "/") < 0 ? -EFAULT : 2;
        if (ret == 2) ((char *)a)[1] = '\0';
        break;

    case SYS_mmap: ret = linux_mmap(a, b, (int)c, (int)d); break;
    case SYS_munmap: ret = linux_munmap(a, b); break;
    case SYS_mprotect: ret = linux_mprotect(a, b, (int)c); break;
    case SYS_brk: ret = linux_brk(a); break;
    case SYS_madvise: ret = 0; break;

    case SYS_arch_prctl:
        if (a == 0x1002) { wrmsr(MSR_FS_BASE, b); ret = 0; }  // ARCH_SET_FS: thread-local storage
        else if (a == 0x1003 && user_ok(b, 8)) { *(uint64_t *)b = rdmsr(MSR_FS_BASE); ret = 0; }
        else ret = -EINVAL;
        break;
    case SYS_prctl:
        if (a == 15) ret = 0;  // PR_SET_NAME: accepted and forgotten
        else if (a == 16 && user_ok(b, 16)) {  // PR_GET_NAME
            memset((void *)b, 0, 16);
            memcpy((void *)b, linux_name(), strlen(linux_name()) < 15 ? strlen(linux_name()) : 15);
            ret = 0;
        } else ret = -EINVAL;
        break;
    case SYS_set_tid_address: case SYS_gettid: case SYS_getpid: ret = 1; break;
    case SYS_getppid: case SYS_getuid: case SYS_geteuid: case SYS_getgid: case SYS_getegid: ret = 0; break;
    case SYS_set_robust_list: case SYS_sigaltstack: case SYS_sched_yield: ret = 0; break;
    case SYS_rseq: ret = -ENOSYS; break;  // optional; the C library copes without

    // Signals are not delivered yet. Registering handlers is accepted so that
    // programs get through their start-up.
    case SYS_rt_sigaction:
        if (c && user_ok(c, 32)) memset((void *)c, 0, 32);
        ret = 0;
        break;
    case SYS_rt_sigprocmask:
        if (c && user_ok(c, 8)) memset((void *)c, 0, 8);
        ret = 0;
        break;

    case SYS_prlimit64:
        if (d) {
            if (!user_ok(d, 16)) { ret = -EFAULT; break; }
            uint64_t limit[2] = {a == 3 ? 8ULL << 20 : ~0ULL, ~0ULL};  // resource 3 is the stack size
            memcpy((void *)d, limit, sizeof limit);
        }
        ret = 0;
        break;
    case SYS_uname: {
        if (!user_ok(a, 6 * 65)) { ret = -EFAULT; break; }
        static const char *const fields[6] = {"Linux", "conjureos", "6.1.0-conjureos", "ConjureOS", "x86_64", ""};
        memset((void *)a, 0, 6 * 65);
        for (int i = 0; i < 6; i++) memcpy((char *)a + i * 65, fields[i], strlen(fields[i]));
        ret = 0;
        break;
    }
    case SYS_getrandom: {
        if (!user_ok(a, b)) { ret = -EFAULT; break; }
        for (uint64_t i = 0; i < b;) {
            uint64_t v;
            if (!cpu_random(&v)) v = rdtsc() * 0x9e3779b97f4a7c15ULL;
            for (int k = 0; k < 8 && i < b; k++) ((uint8_t *)a)[i++] = v >> (8 * k);
        }
        ret = (int64_t)b;
        break;
    }
    case SYS_clock_gettime: ret = sys_clock_gettime(a, b); break;
    case SYS_gettimeofday:
        if (a) {
            if (!user_ok(a, 16)) { ret = -EFAULT; break; }
            int64_t tv[2] = {(int64_t)rtc_now(), (int64_t)(time_us() % 1000000)};
            memcpy((void *)a, tv, sizeof tv);
        }
        ret = 0;
        break;
    case SYS_time:
        ret = (int64_t)rtc_now();
        if (a && user_ok(a, 8)) *(int64_t *)a = ret;
        break;
    case SYS_nanosleep: {
        if (!user_ok(a, 16)) { ret = -EFAULT; break; }
        const int64_t *ts = (const int64_t *)a;
        uint64_t end = time_us() + (uint64_t)ts[0] * 1000000 + (uint64_t)ts[1] / 1000;
        while (time_us() < end) {
            poll_devices();
            cpu_pause();
        }
        ret = 0;
        break;
    }

    case SYS_exit: case SYS_exit_group: linux_exit((int)(a & 0xff));
    default:
        unimplemented(r);
        ret = -ENOSYS;
    }
    r->rax = (uint64_t)ret;
}
