#include "lib.h"
#include "linux/consoles.h"
#include "linux/process.h"
#include "mm.h"
#include "time.h"

// The files under /proc whose contents describe the system, the process
// reading them, or (under /proc/PID) some other process, at that moment.
// Each is written out afresh when opened.

static const struct { const char *name; int which; } per_process[] = {
    {"stat", PROC_STAT}, {"status", PROC_STATUS}, {"statm", PROC_STATM},
    {"cmdline", PROC_CMDLINE}, {"comm", PROC_COMM}, {"environ", PROC_ENVIRON},
};

void proc_add(int pid) {
    char path[48];
    for (unsigned i = 0; i < sizeof per_process / sizeof per_process[0]; i++) {
        ksnprintf(path, sizeof path, "/proc/%d/%s", pid, per_process[i].name);
        inode_t *node = vfs_add_file(path, NULL, 0, S_IFREG | 0444, false);
        if (node) node->dev = per_process[i].which | pid << 8;
    }
}

void proc_set_exe(int pid, const char *path) {
    char link[48];
    ksnprintf(link, sizeof link, "/proc/%d/exe", pid);
    vfs_set_link(link, path);
}

void proc_remove(int pid) {
    char name[16], leaf[256];
    inode_t *proc = vfs_find(vfs_root(), "proc"), *dir, *inode;
    ksnprintf(name, sizeof name, "%d", pid);
    if (!proc || !(dir = vfs_find(proc, name)) || !inode_is(dir, S_IFDIR)) return;
    for (const char *entry; vfs_entry(dir, 2, &entry, &inode);) {
        size_t len = strlen(entry);
        if (len >= sizeof leaf) break;
        memcpy(leaf, entry, len + 1);
        if (vfs_unlink(dir, leaf, inode_is(inode, S_IFDIR)) != 0) break;
    }
    vfs_unlink(proc, name, true);
}

// One letter for what a process is doing, as ps shows it.
static char state_of(const process_t *p) {
    return p->state == PROC_ZOMBIE ? 'Z' : process_stopped(p) ? 'T' : p->state == PROC_RUNNABLE ? 'R' : 'S';
}

inode_t *proc_snapshot(int dev) {
    static char text[2048];
    int which = dev & 0xff, pid = dev >> 8;
    inode_t *out = vfs_new_unlinked(S_IFREG | 0444);
    process_t *about = pid ? process_find(pid) : current;
    if (!about) return out;  // it ended after its name was looked up
    int n = 0, threads = 0, processes = 0;
    uint64_t cpu_us = 0;
    for (process_t *p = process_first(); p; p = p->next) {
        if (p->tgid == about->tgid) {
            cpu_us += p->cpu_us;
            if (process_alive(p)) threads++;
        }
        if (p->pid == p->tgid) processes++;
    }
    bool ended = about->state == PROC_ZOMBIE;
    uint64_t size_kb = ended ? 0 : process_memory_size(about) / 1024, uptime = time_us();
    char state = state_of(about);
    switch (which) {
    case PROC_MAPS:
        process_write_maps(out);
        return out;
    case PROC_STATUS:
        n = ksnprintf(text, sizeof text,
                      "Name:\t%s\nUmask:\t0022\nState:\t%c (%s)\nTgid:\t%d\nNgid:\t0\nPid:\t%d\nPPid:\t%d\nTracerPid:\t0\n"
                      "Uid:\t0\t0\t0\t0\nGid:\t0\t0\t0\t0\nFDSize:\t256\nGroups:\t0\n"
                      "VmPeak:\t%lu kB\nVmSize:\t%lu kB\nVmRSS:\t%lu kB\nThreads:\t%d\n",
                      about->name, state, state == 'Z' ? "zombie" : state == 'T' ? "stopped" : state == 'R' ? "running" : "sleeping", about->tgid, about->tgid,
                      about->ppid, size_kb, size_kb, size_kb, threads);
        break;
    case PROC_STAT:
        // The fields programs look at: the first eight (the seventh is the
        // terminal, as a device number, and the eighth the process group in
        // front on it), the times (14th and 15th, in hundredths of a
        // second), the thread count (20th), when it started (22nd) and the
        // sizes (23rd and 24th). The rest are zero.
        n = ksnprintf(text, sizeof text, "%d (%s) %c %d %d %d %d %d 0 0 0 0 0 %lu 0 0 0 20 0 %d 0 %lu %lu %lu "
                      "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
                      about->tgid, about->name, state, about->ppid, about->pgid, about->sid, (4 << 8) | (about->console + 1),
                      tty_foreground(about->console), cpu_us / 10000, threads, about->started_us / 10000, size_kb * 1024, size_kb / 4);
        break;
    case PROC_CMDLINE:
        if (!ended) vfs_write(out, 0, about->cmdline, about->cmdline_len);
        return out;
    case PROC_COMM:
        n = ksnprintf(text, sizeof text, "%s\n", about->name);
        break;
    case PROC_ENVIRON:
        return out;  // nobody's business
    case PROC_STATM:  // sizes in pages: total, resident, shared, code, (unused), data, (unused)
        n = ksnprintf(text, sizeof text, "%lu %lu 0 0 0 %lu 0\n", size_kb / 4, size_kb / 4, size_kb / 4);
        break;
    case PROC_MEMINFO:
        n = ksnprintf(text, sizeof text, "MemTotal:       %lu kB\nMemFree:        %lu kB\nMemAvailable:   %lu kB\nBuffers:        0 kB\n"
                      "Cached:         0 kB\nSwapTotal:      0 kB\nSwapFree:       0 kB\n", pmm_total_kb(), pmm_free_kb(), pmm_free_kb());
        break;
    case PROC_UPTIME:
        n = ksnprintf(text, sizeof text, "%lu.%02lu 0.00\n", uptime / 1000000, uptime % 1000000 / 10000);
        break;
    case PROC_LOADAVG:
        n = ksnprintf(text, sizeof text, "0.00 0.00 0.00 1/%d %d\n", processes, about->tgid);
        break;
    case PROC_RESOLV: {
        // Where to ask for names: whatever the network set-up was told.
        uint32_t dns = socket_dns_server();
        if (dns) n = ksnprintf(text, sizeof text, "nameserver %u.%u.%u.%u\n", dns & 0xff, dns >> 8 & 0xff, dns >> 16 & 0xff, dns >> 24);
        break;
    }
    case PROC_CONJURE:
        n = consoles_describe(text, sizeof text);
        break;
    case PROC_CPU_STAT:
        n = ksnprintf(text, sizeof text, "cpu  %lu 0 0 0 0 0 0 0 0 0\ncpu0 %lu 0 0 0 0 0 0 0 0 0\nbtime 0\nprocesses %d\n",
                      uptime / 10000, uptime / 10000, processes);
        break;
    }
    if (n > 0) vfs_write(out, 0, text, (uint64_t)n);
    return out;
}
