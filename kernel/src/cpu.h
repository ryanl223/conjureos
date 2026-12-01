#pragma once
#include <stdbool.h>
#include <stdint.h>

// Turns on the FPU and SSE so that code using floating point can run. The
// kernel itself is still built without it; nothing saves this state, which
// is fine while there are no interrupts and only one thread of execution.
void cpu_enable_fpu(void);

// 64 random bits from the CPU's hardware generator (RDRAND). False if the
// CPU has none or it failed, in which case *out is not random.
bool cpu_random(uint64_t *out);
