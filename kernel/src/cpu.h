#pragma once

// Turns on the FPU and SSE so that code using floating point can run. The
// kernel itself is still built without it; nothing saves this state, which
// is fine while there are no interrupts and only one thread of execution.
void cpu_enable_fpu(void);
