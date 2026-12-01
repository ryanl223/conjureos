#include "lib.h"
#include "linux/errno.h"
#include "linux/process.h"
#include "rtc.h"
#include "time.h"

// A futex is a word of a program's memory that threads agree to treat as a
// lock or a counter. They change it themselves, and call the kernel only
// to sleep until it changes ("wait") or to rouse sleepers after changing it
// ("wake"). Mutexes, condition variables, semaphores and thread joins are
// all built on this by the C library.
//
// Only one thread runs at a time and never while the kernel is working, so
// there is nothing to lock here: checking the word and going to sleep
// cannot be interleaved with a wake.

#define FUTEX_WAIT        0
#define FUTEX_WAKE        1
#define FUTEX_REQUEUE     3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_CLOCK_REALTIME 256

static bool waiting_on(const process_t *p, const mm_t *mm, uint64_t addr) {
    return p->state == PROC_BLOCKED && p->wait == WAIT_FUTEX && !p->futex_woken && p->mm == mm && p->futex_addr == addr;
}

int futex_wake(const mm_t *mm, uint64_t addr, uint32_t count, uint32_t bits) {
    int woken = 0;
    for (process_t *p = process_first(); p && (uint32_t)woken < count; p = p->next)
        if (waiting_on(p, mm, addr) && (p->futex_bits & bits)) {
            p->futex_woken = true;
            woken++;
        }
    return woken;
}

int64_t futex_call(uint64_t addr, int op, uint32_t value, uint64_t timeout, uint64_t addr2, uint32_t value3) {
    int command = op & 0x7f;
    if (addr & 3) return -EINVAL;
    switch (command) {
    case FUTEX_WAIT: case FUTEX_WAIT_BITSET: {
        if (!process_range_ok(current, addr, 4, false)) return -EFAULT;
        if (*(const uint32_t *)addr != value) return -EAGAIN;  // it changed before we got here: no need to sleep
        uint64_t until = 0;
        if (timeout) {
            if (!process_range_ok(current, timeout, 16, false)) return -EFAULT;
            const int64_t *t = (const int64_t *)timeout;
            int64_t us = t[0] * 1000000 + t[1] / 1000;
            // A plain wait gives a length of time; the other form a moment,
            // by one clock or the other.
            if (command == FUTEX_WAIT) us += (int64_t)time_us();
            else if (op & FUTEX_CLOCK_REALTIME) us += (int64_t)time_us() - (int64_t)rtc_now_us();
            until = us > 1 ? (uint64_t)us : 1;
        }
        process_block(WAIT_FUTEX);
        current->futex_addr = addr;
        current->futex_bits = command == FUTEX_WAIT_BITSET ? value3 : ~0u;
        current->futex_woken = false;
        current->sleep_until = until;
        return 0;  // what the caller sees once woken; a timeout replaces it
    }
    case FUTEX_WAKE: return futex_wake(current->mm, addr, value, ~0u);
    case FUTEX_WAKE_BITSET: return futex_wake(current->mm, addr, value, value3);
    case FUTEX_REQUEUE: case FUTEX_CMP_REQUEUE: {
        // Wake some, and move others to wait on a second word instead.
        if (!process_range_ok(current, addr, 4, false)) return -EFAULT;
        if (command == FUTEX_CMP_REQUEUE && *(const uint32_t *)addr != value3) return -EAGAIN;
        int done = futex_wake(current->mm, addr, value, ~0u);
        uint32_t moved = 0;
        for (process_t *p = process_first(); p && moved < (uint32_t)timeout; p = p->next)
            if (waiting_on(p, current->mm, addr)) {
                p->futex_addr = addr2;
                moved++;
            }
        return done + (int64_t)moved;
    }
    }
    return -ENOSYS;
}
