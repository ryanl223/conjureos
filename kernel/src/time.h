#pragma once
#include <stdint.h>

// Monotonic time from the CPU timestamp counter, calibrated at boot.
void time_init(void);
uint64_t time_us(void);
void udelay(uint64_t us);
static inline void mdelay(uint64_t ms) { udelay(ms * 1000); }
