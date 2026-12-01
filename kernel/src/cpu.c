#include "cpu.h"
#include "io.h"

bool cpu_random(uint64_t *out) {
    uint32_t a, b, c, d;
    cpuid(1, 0, &a, &b, &c, &d);
    if (!(c & (1u << 30))) return false;
    for (int tries = 0; tries < 16; tries++) {
        uint8_t ok;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(*out), "=qm"(ok));
        if (ok) return true;
    }
    return false;
}

void cpu_enable_fpu(void) {
    uint64_t cr0 = read_cr0();
    cr0 &= ~((1ULL << 2) | (1ULL << 3));  // no emulation, no lazy-switch trap
    cr0 |= (1ULL << 1) | (1ULL << 5);     // monitor the coprocessor, native error reporting
    write_cr0(cr0);
    write_cr4(read_cr4() | (1ULL << 9) | (1ULL << 10));  // SSE state and SSE exceptions supported

    uint32_t mxcsr = 0x1f80;  // all SSE exceptions masked, round to nearest
    __asm__ volatile("fninit; ldmxcsr %0" : : "m"(mxcsr));
}
