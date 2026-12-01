#include "cpu.h"
#include "io.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/fs.h"
#include "linux/process.h"
#include "mm.h"
#include "rtc.h"
#include "time.h"

// The Linux x86-64 system calls implemented so far. Numbers and argument
// layouts are Linux's; anything not listed returns ENOSYS and is logged once,
// which is how the next thing to implement gets found. The file calls are in
// fs.c, the memory and process calls in process.c, signals in signal.c.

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
    SYS_poll = 7, SYS_rt_sigreturn = 15, SYS_pipe = 22, SYS_select = 23, SYS_pause = 34, SYS_clone = 56,
    SYS_fork = 57, SYS_vfork = 58, SYS_execve = 59, SYS_wait4 = 61, SYS_kill = 62, SYS_getrusage = 98,
    SYS_sysinfo = 99, SYS_times = 100, SYS_setuid = 105, SYS_setgid = 106, SYS_setreuid = 113,
    SYS_setregid = 114, SYS_getgroups = 115, SYS_setgroups = 116, SYS_setresuid = 117, SYS_getresuid = 118,
    SYS_setresgid = 119, SYS_getresgid = 120, SYS_getsid = 124, SYS_rt_sigpending = 127,
    SYS_rt_sigsuspend = 130, SYS_getpriority = 140, SYS_setpriority = 141, SYS_tkill = 200, SYS_futex = 202,
    SYS_sched_getaffinity = 204, SYS_clock_nanosleep = 230, SYS_tgkill = 234, SYS_pselect6 = 270,
    SYS_ppoll = 271, SYS_pipe2 = 293, SYS_clone3 = 435, SYS_mremap = 25, SYS_flock = 73, SYS_setfsuid = 122,
    SYS_setfsgid = 123, SYS_fallocate = 285,
};

static bool user_ok(uint64_t ptr, uint64_t len) {
    return ptr && ptr < USER_TOP && len <= USER_TOP - ptr;
}

static int64_t sys_clock_gettime(uint64_t clock, uint64_t out) {
    if (!user_ok(out, 16)) return -EFAULT;
    uint64_t us = time_us();
    // Clock 0 is the wall clock; the rest count from boot.
    if (clock == 0 || clock == 5) us = rtc_now_us();  // CLOCK_REALTIME and its coarse variant
    int64_t ts[2] = {(int64_t)(us / 1000000), (int64_t)(us % 1000000) * 1000};
    memcpy((void *)out, ts, sizeof ts);
    return 0;
}

// For the calls that wait by looking again: parks the process until its next
// turn, or reports that the time it was willing to wait (negative: for ever)
// has run out.
static int64_t wait_or_time_out(int64_t timeout_us) {
    uint64_t now = time_us();
    if (timeout_us >= 0) {
        if (!current->timeout_at) current->timeout_at = now + (uint64_t)timeout_us;
        else if (now >= current->timeout_at) {
            current->timeout_at = 0;
            return 0;
        }
    }
    process_block(WAIT_RETRY);
    return -ERESTARTSYS;
}

// A struct timespec (or timeval, with a different unit) as microseconds.
static int64_t user_time(uint64_t ptr, int64_t unit_per_us_divisor, int64_t multiplier) {
    const int64_t *t = (const int64_t *)ptr;
    return t[0] * 1000000 + t[1] * multiplier / unit_per_us_divisor;
}

static int64_t sys_poll(uint64_t fds, uint64_t count, int64_t timeout_us) {
    struct pollfd { int fd; short events, revents; } *list = (struct pollfd *)fds;
    if (count > MAX_FDS) return -EINVAL;
    if (count && !user_ok(fds, count * sizeof *list)) return -EFAULT;
    int ready = 0;
    for (uint64_t i = 0; i < count; i++) {
        list[i].revents = 0;
        if (list[i].fd < 0) continue;
        list[i].revents = (short)(fs_poll_events((uint64_t)list[i].fd) & (list[i].events | 0x38));  // errors always reported
        if (list[i].revents) ready++;
    }
    if (ready || timeout_us == 0) {
        current->timeout_at = 0;
        return ready;
    }
    return wait_or_time_out(timeout_us);
}

static int64_t sys_select(uint64_t count, uint64_t sets[3], int64_t timeout_us) {
    static const int wanted[3] = {0x19, 0x0c, 0};  // readable (or closed, or broken); writable; nothing is ever "exceptional"
    uint8_t result[3][MAX_FDS / 8];
    if (count > 1024) return -EINVAL;
    uint64_t bytes = (count + 7) / 8;
    for (int s = 0; s < 3; s++)
        if (sets[s] && !user_ok(sets[s], bytes)) return -EFAULT;
    memset(result, 0, sizeof result);
    int ready = 0;
    for (uint64_t fd = 0; fd < count; fd++)
        for (int s = 0; s < 3; s++) {
            if (!sets[s] || !(((const uint8_t *)sets[s])[fd / 8] & (1 << (fd % 8)))) continue;
            int events = fd < MAX_FDS ? fs_poll_events(fd) : 0x20;
            if (events & 0x20) return -EBADF;
            if (events & wanted[s]) {
                result[s][fd / 8] |= (uint8_t)(1 << (fd % 8));
                ready++;
            }
        }
    if (!ready && timeout_us != 0) return wait_or_time_out(timeout_us);
    current->timeout_at = 0;
    for (int s = 0; s < 3; s++)
        if (sets[s]) {
            memset((void *)sets[s], 0, bytes);
            memcpy((void *)sets[s], result[s], bytes < sizeof result[s] ? bytes : sizeof result[s]);
        }
    return ready;
}

static void unimplemented(const struct user_regs *r) {
    static uint64_t seen[8];
    if (r->rax < 512) {
        if (seen[r->rax / 64] & (1ULL << (r->rax % 64))) return;
        seen[r->rax / 64] |= 1ULL << (r->rax % 64);
    }
    kprintf("linux: %s: system call %lu is not implemented (arguments 0x%lx, 0x%lx, 0x%lx)\n", current->name,
            r->rax, r->rdi, r->rsi, r->rdx);
}

_Noreturn void user_leave(int status);  // arch/usermode.S

void syscall_dispatch(struct user_regs *r) {
    // Drivers are polled, so a busy program has to give them a turn here.
    static uint64_t next_poll;
    uint64_t now = time_us();
    if (now >= next_poll) {
        next_poll = now + 2000;
        process_poll();
    }
    current->restarting = false;
    bool yield = false;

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
    case SYS_fallocate: ret = fs_fallocate(a, (int)b, c, d); break;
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
    case SYS_fsync: case SYS_fdatasync: case SYS_flock: case SYS_setfsuid: case SYS_setfsgid:
        ret = 0;
        break;
    case SYS_sendfile: ret = -ENOSYS; break;  // optional; programs fall back to read and write

    // Memory.
    case SYS_mmap: ret = linux_mmap(a, b, (int)c, (int)d, (int64_t)(int)e, f); break;
    case SYS_munmap: ret = linux_munmap(a, b); break;
    case SYS_mremap: ret = linux_mremap(a, b, c, (int)d); break;
    case SYS_mprotect: ret = linux_mprotect(a, b, (int)c); break;
    case SYS_brk: ret = linux_brk(a); break;
    case SYS_madvise: ret = 0; break;

    // Processes.
    // After a fork the child goes first: it is usually about to become
    // another program, and its parent usually expects that to have happened.
    case SYS_fork:
        ret = process_clone(r, 0, 0, 0, 0, 0);
        yield = ret > 0;
        break;
    case SYS_vfork: ret = process_clone(r, 0x4100, 0, 0, 0, 0); break;  // CLONE_VM | CLONE_VFORK
    case SYS_clone:  // (flags, stack, where to note the id for the parent, the same for the child, thread-local storage)
        ret = process_clone(r, a, b, c, d, e);
        yield = ret > 0 && !(a & 0x10000);  // a new process goes first; a new thread waits its turn
        break;
    case SYS_clone3: ret = -ENOSYS; break;  // the C library falls back to clone
    case SYS_execve: ret = process_exec(r, a, b, c); break;
    case SYS_wait4:
        if (d && user_ok(d, 144)) memset((void *)d, 0, 144);  // resource usage: none recorded
        ret = process_wait((int64_t)(int)a, b, (int)c);
        break;
    case SYS_exit: thread_exit((int)a);
    case SYS_exit_group: process_exit((int)(a & 0xff) << 8);
    case SYS_getpid: ret = current->tgid; break;
    case SYS_gettid: ret = current->pid; break;
    case SYS_getppid: ret = current->ppid; break;
    case SYS_getpgrp: ret = current->pgid; break;
    case SYS_getpgid: case SYS_getsid: {
        process_t *p = a ? process_find((int)a) : current;
        ret = !p ? -ESRCH : r->rax == SYS_getsid ? p->sid : p->pgid;
        break;
    }
    case SYS_setpgid: {
        process_t *p = a ? process_find((int)a) : current;
        if (!p || (p->tgid != current->tgid && p->ppid != current->tgid)) { ret = -ESRCH; break; }
        for (process_t *q = process_first(); q; q = q->next)
            if (q->tgid == p->tgid) q->pgid = b ? (int)b : p->tgid;
        ret = 0;
        break;
    }
    case SYS_setsid: ret = current->sid = current->pgid = current->tgid; break;
    case SYS_set_tid_address:
        current->clear_child_tid = a;
        ret = current->pid;
        break;
    case SYS_sched_yield:
        yield = true;
        ret = 0;
        break;

    // Pipes, and waiting for descriptors to have something.
    case SYS_pipe: ret = fs_pipe(a, 0); break;
    case SYS_pipe2: ret = fs_pipe(a, (int)b); break;
    case SYS_poll: ret = sys_poll(a, b, (int)c < 0 ? -1 : (int64_t)(int)c * 1000); break;
    case SYS_ppoll:
        if (c && !user_ok(c, 16)) { ret = -EFAULT; break; }
        ret = sys_poll(a, b, c ? user_time(c, 1000, 1) : -1);
        break;
    case SYS_select: case SYS_pselect6: {
        if (e && !user_ok(e, 16)) { ret = -EFAULT; break; }
        uint64_t sets[3] = {b, c, d};
        ret = sys_select(a, sets, !e ? -1 : r->rax == SYS_select ? user_time(e, 1, 1) : user_time(e, 1000, 1));
        break;
    }

    // Signals.
    case SYS_rt_sigaction: ret = signal_action((int)a, b, c); break;
    case SYS_rt_sigprocmask: ret = signal_mask((int)a, b, c); break;
    case SYS_rt_sigpending: ret = signal_pending(a); break;
    case SYS_rt_sigsuspend: ret = signal_suspend(a); break;
    case SYS_rt_sigreturn: ret = signal_return(r); break;
    case SYS_kill: ret = signal_kill((int64_t)(int)a, (int)b); break;
    case SYS_tkill: ret = signal_kill_thread((int)a, (int)b); break;
    case SYS_tgkill: ret = signal_kill_thread((int)b, (int)c); break;
    case SYS_pause:  // until a signal handler has run; the mask stays as it is
        if (!current->in_sigsuspend) {
            current->saved_blocked = current->blocked;
            current->in_sigsuspend = true;
        }
        process_block(WAIT_SIGNAL);
        ret = -ERESTARTSYS;
        break;

    // The rest of what a process can ask about itself. There is one user.
    case SYS_arch_prctl:
        if (a == 0x1002) {  // ARCH_SET_FS: thread-local storage
            current->fs_base = b;
            wrmsr(MSR_FS_BASE, b);
            ret = 0;
        }
        else if (a == 0x1003 && user_ok(b, 8)) { *(uint64_t *)b = rdmsr(MSR_FS_BASE); ret = 0; }
        else ret = -EINVAL;
        break;
    case SYS_prctl:
        if (a == 15) ret = 0;  // PR_SET_NAME: accepted and forgotten
        else if (a == 16 && user_ok(b, 16)) {  // PR_GET_NAME
            memset((void *)b, 0, 16);
            memcpy((void *)b, current->name, strlen(current->name) < 15 ? strlen(current->name) : 15);
            ret = 0;
        } else ret = -EINVAL;
        break;
    case SYS_getuid: case SYS_geteuid: case SYS_getgid: case SYS_getegid: case SYS_getgroups: ret = 0; break;
    case SYS_setuid: case SYS_setgid: case SYS_setreuid: case SYS_setregid: case SYS_setgroups:
    case SYS_setresuid: case SYS_setresgid: case SYS_setpriority:
    case SYS_set_robust_list: case SYS_sigaltstack:
        ret = 0;
        break;
    case SYS_getresuid: case SYS_getresgid:
        if (!user_ok(a, 4) || !user_ok(b, 4) || !user_ok(c, 4)) { ret = -EFAULT; break; }
        *(uint32_t *)a = *(uint32_t *)b = *(uint32_t *)c = 0;
        ret = 0;
        break;
    case SYS_getpriority: ret = 20; break;
    case SYS_rseq: ret = -ENOSYS; break;  // optional; the C library copes without
    case SYS_futex:
        ret = futex_call(a, (int)b, (uint32_t)c, d, e, (uint32_t)f);
        if (ret == -ENOSYS) unimplemented(r);
        break;
    case SYS_sched_getaffinity:
        if (b < 8 || !user_ok(c, b)) { ret = -EINVAL; break; }
        memset((void *)c, 0, b);
        *(uint8_t *)c = 1;  // one CPU
        ret = 8;
        break;
    case SYS_getrusage:
        if (!user_ok(b, 144)) { ret = -EFAULT; break; }
        memset((void *)b, 0, 144);
        ret = 0;
        break;
    case SYS_times:
        if (a && user_ok(a, 32)) memset((void *)a, 0, 32);
        ret = (int64_t)(time_us() / 10000);
        break;
    case SYS_sysinfo: {
        if (!user_ok(a, 112)) { ret = -EFAULT; break; }
        uint64_t *info = (uint64_t *)a;
        memset(info, 0, 112);
        info[0] = time_us() / 1000000;       // uptime
        info[4] = pmm_total_kb() * 1024;     // total and free memory
        info[5] = pmm_free_kb() * 1024;
        uint16_t count = 0;
        for (process_t *p = process_first(); p; p = p->next) count++;
        memcpy((char *)a + 80, &count, 2);   // processes
        *(uint32_t *)((char *)a + 104) = 1;  // the unit of the sizes above, in bytes
        ret = 0;
        break;
    }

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
            uint64_t us = rtc_now_us();
            int64_t tv[2] = {(int64_t)(us / 1000000), (int64_t)(us % 1000000)};
            memcpy((void *)a, tv, sizeof tv);
        }
        ret = 0;
        break;
    case SYS_time:
        ret = (int64_t)rtc_now();
        if (a && user_ok(a, 8)) *(int64_t *)a = ret;
        break;
    case SYS_nanosleep:
        if (!user_ok(a, 16)) { ret = -EFAULT; break; }
        process_sleep(time_us() + (uint64_t)user_time(a, 1000, 1));
        ret = 0;
        break;
    case SYS_clock_nanosleep: {  // (clock, flags, time, remaining); flag 1: the time is a moment, not a length
        if (!user_ok(c, 16)) { ret = -EFAULT; break; }
        int64_t us = user_time(c, 1000, 1);
        if (b & 1) us -= a == 0 ? (int64_t)rtc_now_us() : (int64_t)time_us();
        if (us > 0) process_sleep(time_us() + (uint64_t)us);
        ret = 0;
        break;
    }

    default:
        unimplemented(r);
        ret = -ENOSYS;
    }

    if (ret == -ERESTARTSYS) {
        // The call has to wait. The process is put aside with its registers
        // set to make the same call again when whatever it waits for happens.
        current->regs = *r;
        current->regs.rip -= 2;  // back onto the syscall instruction; rax still holds the number
        current->restarting = true;
        user_leave(0);
    }
    if (ret != -EKEEPREGS) r->rax = (uint64_t)ret;
    if (yield || current->state != PROC_RUNNABLE || signal_deliverable(current)) {
        current->regs = *r;
        user_leave(0);
    }
}
