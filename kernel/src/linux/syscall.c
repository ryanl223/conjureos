#include "cpu.h"
#include "io.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/fs.h"
#include "linux/process.h"
#include "poll.h"
#include "rtc.h"
#include "time.h"

// The Linux x86-64 system calls implemented so far. Numbers and argument
// layouts are Linux's; anything not listed returns ENOSYS and is logged once,
// which is how the next thing to implement gets found. The file calls are in
// fs.c and the memory calls in process.c.

#define USER_TOP 0x0000800000000000ULL
#define AT_FDCWD (-100)
#define AT_REMOVEDIR 0x200
#define AT_SYMLINK_NOFOLLOW 0x100

enum {
    SYS_read = 0, SYS_write = 1, SYS_open = 2, SYS_close = 3, SYS_stat = 4, SYS_fstat = 5, SYS_lstat = 6,
    SYS_lseek = 8, SYS_mmap = 9, SYS_mprotect = 10, SYS_munmap = 11, SYS_brk = 12, SYS_rt_sigaction = 13,
    SYS_rt_sigprocmask = 14, SYS_ioctl = 16, SYS_pread64 = 17, SYS_pwrite64 = 18, SYS_readv = 19,
    SYS_writev = 20, SYS_access = 21, SYS_sched_yield = 24, SYS_madvise = 28, SYS_dup = 32, SYS_dup2 = 33,
    SYS_nanosleep = 35, SYS_getpid = 39, SYS_sendfile = 40, SYS_exit = 60, SYS_uname = 63, SYS_fcntl = 72,
    SYS_fsync = 74, SYS_fdatasync = 75, SYS_truncate = 76, SYS_ftruncate = 77, SYS_getcwd = 79,
    SYS_chdir = 80, SYS_fchdir = 81, SYS_rename = 82, SYS_mkdir = 83, SYS_rmdir = 84, SYS_creat = 85,
    SYS_link = 86, SYS_unlink = 87, SYS_symlink = 88, SYS_readlink = 89, SYS_chmod = 90, SYS_fchmod = 91,
    SYS_chown = 92, SYS_fchown = 93, SYS_lchown = 94, SYS_umask = 95, SYS_gettimeofday = 96,
    SYS_getuid = 102, SYS_getgid = 104, SYS_geteuid = 107, SYS_getegid = 108, SYS_getppid = 110,
    SYS_getpgrp = 111, SYS_setsid = 112, SYS_getpgid = 121, SYS_setpgid = 109, SYS_sigaltstack = 131,
    SYS_statfs = 137, SYS_fstatfs = 138, SYS_prctl = 157, SYS_arch_prctl = 158, SYS_gettid = 186,
    SYS_time = 201, SYS_getdents64 = 217, SYS_set_tid_address = 218, SYS_clock_gettime = 228,
    SYS_exit_group = 231, SYS_openat = 257, SYS_mkdirat = 258, SYS_fchownat = 260, SYS_newfstatat = 262,
    SYS_unlinkat = 263, SYS_renameat = 264, SYS_linkat = 265, SYS_symlinkat = 266, SYS_readlinkat = 267,
    SYS_fchmodat = 268, SYS_faccessat = 269, SYS_set_robust_list = 273, SYS_utimensat = 280, SYS_dup3 = 292,
    SYS_prlimit64 = 302, SYS_renameat2 = 316, SYS_getrandom = 318, SYS_statx = 332, SYS_rseq = 334,
    SYS_faccessat2 = 439,
};

static bool user_ok(uint64_t ptr, uint64_t len) {
    return ptr && ptr < USER_TOP && len <= USER_TOP - ptr;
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

void syscall_dispatch(struct user_regs *r) {
    // Drivers are polled, so a busy program has to give them a turn here.
    static uint64_t next_poll;
    uint64_t now = time_us();
    if (now >= next_poll) {
        next_poll = now + 2000;
        poll_devices();
    }

    uint64_t a = r->rdi, b = r->rsi, c = r->rdx, d = r->r10, e = r->r8, f = r->r9;
    int64_t ret;
    switch (r->rax) {
    // Files and directories.
    case SYS_open: ret = fs_open(AT_FDCWD, a, (int)b, (uint32_t)c); break;
    case SYS_openat: ret = fs_open((int)a, b, (int)c, (uint32_t)d); break;
    case SYS_creat: ret = fs_open(AT_FDCWD, a, 0x241, (uint32_t)b); break;  // write, create, truncate
    case SYS_close: ret = fs_close(a); break;
    case SYS_read: ret = fs_read(a, b, c); break;
    case SYS_write: ret = fs_write(a, b, c); break;
    case SYS_pread64: ret = fs_pread(a, b, c, d); break;
    case SYS_pwrite64: ret = fs_pwrite(a, b, c, d); break;
    case SYS_readv: ret = fs_vector(a, b, c, false); break;
    case SYS_writev: ret = fs_vector(a, b, c, true); break;
    case SYS_lseek: ret = fs_lseek(a, (int64_t)b, (int)c); break;
    case SYS_stat: ret = fs_stat(AT_FDCWD, a, b, 0); break;
    case SYS_lstat: ret = fs_stat(AT_FDCWD, a, b, AT_SYMLINK_NOFOLLOW); break;
    case SYS_fstat: ret = fs_fstat(a, b); break;
    case SYS_newfstatat: ret = fs_stat((int)a, b, c, (int)d); break;
    case SYS_statx: ret = fs_statx((int)a, b, (int)c, e); break;
    case SYS_statfs: case SYS_fstatfs: ret = fs_statfs(b); break;
    case SYS_getdents64: ret = fs_getdents(a, b, c); break;
    case SYS_access: ret = fs_access(AT_FDCWD, a); break;
    case SYS_faccessat: case SYS_faccessat2: ret = fs_access((int)a, b); break;
    case SYS_readlink: ret = fs_readlink(AT_FDCWD, a, b, c); break;
    case SYS_readlinkat: ret = fs_readlink((int)a, b, c, d); break;
    case SYS_mkdir: ret = fs_mkdir(AT_FDCWD, a, (uint32_t)b); break;
    case SYS_mkdirat: ret = fs_mkdir((int)a, b, (uint32_t)c); break;
    case SYS_unlink: ret = fs_unlink(AT_FDCWD, a, 0); break;
    case SYS_rmdir: ret = fs_unlink(AT_FDCWD, a, AT_REMOVEDIR); break;
    case SYS_unlinkat: ret = fs_unlink((int)a, b, (int)c); break;
    case SYS_rename: ret = fs_rename(AT_FDCWD, a, AT_FDCWD, b); break;
    case SYS_renameat: case SYS_renameat2: ret = fs_rename((int)a, b, (int)c, d); break;
    case SYS_symlink: ret = fs_symlink(a, AT_FDCWD, b); break;
    case SYS_symlinkat: ret = fs_symlink(a, (int)b, c); break;
    case SYS_link: ret = fs_link(AT_FDCWD, a, AT_FDCWD, b); break;
    case SYS_linkat: ret = fs_link((int)a, b, (int)c, d); break;
    case SYS_chmod: ret = fs_chmod(AT_FDCWD, a, (uint32_t)b); break;
    case SYS_fchmodat: ret = fs_chmod((int)a, b, (uint32_t)c); break;
    case SYS_truncate: ret = fs_truncate(a, b); break;
    case SYS_ftruncate: ret = fs_ftruncate(a, b); break;
    case SYS_chdir: ret = fs_chdir(a); break;
    case SYS_fchdir: ret = fs_fchdir(a); break;
    case SYS_getcwd: ret = fs_getcwd(a, b); break;
    case SYS_dup: ret = fs_dup(a, 0, false); break;
    case SYS_dup2: ret = fs_dup2(a, b, false); break;
    case SYS_dup3: ret = a == b ? -EINVAL : fs_dup2(a, b, c & 0x80000); break;
    case SYS_fcntl: ret = fs_fcntl(a, b, c); break;
    case SYS_ioctl: ret = fs_ioctl(a, b, c); break;
    case SYS_umask: ret = fs_umask((uint32_t)a); break;
    // There is one user and nothing to flush to, so these have nothing to do.
    case SYS_fchmod: case SYS_chown: case SYS_fchown: case SYS_lchown: case SYS_fchownat: case SYS_utimensat:
    case SYS_fsync: case SYS_fdatasync:
        ret = 0;
        break;
    case SYS_sendfile: ret = -ENOSYS; break;  // optional; programs fall back to read and write

    // Memory.
    case SYS_mmap: ret = linux_mmap(a, b, (int)c, (int)d, (int64_t)(int)e, f); break;
    case SYS_munmap: ret = linux_munmap(a, b); break;
    case SYS_mprotect: ret = linux_mprotect(a, b, (int)c); break;
    case SYS_brk: ret = linux_brk(a); break;
    case SYS_madvise: ret = 0; break;

    // The process itself. There is only one, and it is everyone's ancestor.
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
    case SYS_set_tid_address: case SYS_gettid: case SYS_getpid: case SYS_getpgrp: case SYS_getpgid: case SYS_setsid:
        ret = 1;
        break;
    case SYS_getppid: case SYS_getuid: case SYS_geteuid: case SYS_getgid: case SYS_getegid: ret = 0; break;
    case SYS_set_robust_list: case SYS_sigaltstack: case SYS_sched_yield: case SYS_setpgid: ret = 0; break;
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
            uint64_t limit[2] = {a == 3 ? 8ULL << 20 : a == 7 ? 256 : ~0ULL, a == 7 ? 256 : ~0ULL};  // 3: stack, 7: open files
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

    // Time.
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
