#include "time.h"
#include "io.h"
#include "lib.h"

static uint64_t tsc_per_us, tsc_base;

// Time 10 ms on PIT channel 2 and count TSC ticks across it. Returns 0 if the
// PIT does not seem to be counting (some firmware gates its clock).
static uint64_t calibrate_with_pit(void) {
    const uint32_t count = 11932;  // 1193182 Hz / 100
    outb(0x61, (inb(0x61) & ~0x02) | 0x01);  // gate on, speaker off
    outb(0x43, 0xb0);                         // channel 2, lo/hi, one-shot
    outb(0x42, count & 0xff);
    outb(0x42, count >> 8);
    uint64_t start = rdtsc();
    for (uint32_t spins = 0; spins < 500000; spins++)
        if (inb(0x61) & 0x20) return (rdtsc() - start) / 10000;
    return 0;
}

static uint64_t calibrate_with_cpuid(void) {
    uint32_t a, b, c, d;
    cpuid(0, 0, &a, &b, &c, &d);
    uint32_t max_leaf = a;
    if (max_leaf >= 0x15) {
        cpuid(0x15, 0, &a, &b, &c, &d);
        if (a && b && c) return (uint64_t)c * b / a / 1000000;
    }
    if (max_leaf >= 0x16) {
        cpuid(0x16, 0, &a, &b, &c, &d);
        if (a & 0xffff) return a & 0xffff;  // base frequency in MHz
    }
    return 0;
}

void time_init(void) {
    const char *source = "PIT";
    tsc_per_us = calibrate_with_pit();
    if (tsc_per_us < 100) { tsc_per_us = calibrate_with_cpuid(); source = "CPUID"; }
    if (tsc_per_us < 100) { tsc_per_us = 3000; source = "a guess"; }
    tsc_base = rdtsc();
    kprintf("time: TSC at %lu MHz (from %s)\n", tsc_per_us, source);
}

uint64_t time_us(void) {
    return (rdtsc() - tsc_base) / tsc_per_us;
}

void udelay(uint64_t us) {
    uint64_t end = time_us() + us;
    while (time_us() < end) cpu_pause();
}
