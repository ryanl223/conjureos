#include "cpu.h"
#include "io.h"

void cpu_enable_fpu(void) {
    uint64_t cr0 = read_cr0();
    cr0 &= ~((1ULL << 2) | (1ULL << 3));  // no emulation, no lazy-switch trap
    cr0 |= (1ULL << 1) | (1ULL << 5);     // monitor the coprocessor, native error reporting
    write_cr0(cr0);
    write_cr4(read_cr4() | (1ULL << 9) | (1ULL << 10));  // SSE state and SSE exceptions supported

    uint32_t mxcsr = 0x1f80;  // all SSE exceptions masked, round to nearest
    __asm__ volatile("fninit; ldmxcsr %0" : : "m"(mxcsr));
}
