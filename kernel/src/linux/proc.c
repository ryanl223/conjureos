#include "lib.h"
#include "linux/consoles.h"
#include "linux/process.h"
#include "mm.h"
#include "time.h"

// The files under /proc whose contents describe the system or the process
// reading them at that moment. Each is written out afresh when opened.

inode_t *proc_snapshot(int which) {
    static char text[2048];
    inode_t *out = vfs_new_unlinked(S_IFREG | 0444);
    int n = 0, threads = 0, processes = 0;
    for (process_t *p = process_first(); p; p = p->next) {
        if (p->tgid == current->tgid && process_alive(p)) threads++;
        if (p->pid == p->tgid) processes++;
    }
    uint64_t size_kb = process_memory_size(current) / 1024, uptime = time_us();
    switch (which) {
    case PROC_MAPS:
        process_write_maps(out);
        return out;
    case PROC_STATUS:
        n = ksnprintf(text, sizeof text,
                      "Name:\t%s\nState:\tR (running)\nTgid:\t%d\nPid:\t%d\nPPid:\t%d\nUid:\t0\t0\t0\t0\nGid:\t0\t0\t0\t0\n"
                      "VmSize:\t%lu kB\nVmRSS:\t%lu kB\nThreads:\t%d\n",
                      current->name, current->tgid, current->pid, current->ppid, size_kb, size_kb, threads);
        break;
    case PROC_STAT:
        // The fields programs look at are the first few, the thread count
        // (20th) and the sizes (23rd and 24th); the rest are zero.
        n = ksnprintf(text, sizeof text, "%d (%s) R %d %d %d 0 %d 0 0 0 0 0 0 0 0 0 20 0 %d 0 0 %lu %lu "
                      "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
                      current->tgid, current->name, current->ppid, current->pgid, current->sid, current->pgid, threads,
                      size_kb * 1024, size_kb / 4);
        break;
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
        n = ksnprintf(text, sizeof text, "0.00 0.00 0.00 1/%d %d\n", processes, current->tgid);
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
