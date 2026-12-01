#pragma once
#include <stdint.h>

// Wall-clock time: read once from the battery-backed clock at boot, then
// counted with the TSC. Assumes the clock is kept in UTC.
void rtc_init(void);
uint64_t rtc_now(void);     // seconds since 1970-01-01 00:00 UTC
uint64_t rtc_now_us(void);  // the same in microseconds
