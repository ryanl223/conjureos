#include "rtc.h"
#include "io.h"
#include "lib.h"
#include "time.h"

static uint64_t boot_unix, boot_us;

static uint8_t cmos(uint8_t reg) {
    outb(0x70, reg);
    return inb(0x71);
}

static unsigned from_bcd(unsigned v) {
    return (v >> 4) * 10 + (v & 0xf);
}

// Days from 1970-01-01 to the given date (proleptic Gregorian calendar).
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

void rtc_init(void) {
    unsigned sec, min, hour, day, month, year, last[6] = {0};
    // Read until two passes agree, so as not to catch the clock mid-update.
    for (int tries = 0; tries < 10; tries++) {
        while (cmos(0x0a) & 0x80) cpu_pause();
        unsigned now[6] = {cmos(0x00), cmos(0x02), cmos(0x04), cmos(0x07), cmos(0x08), cmos(0x09)};
        if (tries && memcmp(now, last, sizeof now) == 0) break;
        memcpy(last, now, sizeof now);
    }
    sec = last[0], min = last[1], hour = last[2], day = last[3], month = last[4], year = last[5];

    uint8_t format = cmos(0x0b);
    bool pm = hour & 0x80;
    hour &= 0x7f;
    if (!(format & 0x04)) {  // values are BCD
        sec = from_bcd(sec), min = from_bcd(min), hour = from_bcd(hour);
        day = from_bcd(day), month = from_bcd(month), year = from_bcd(year);
    }
    if (!(format & 0x02)) hour = hour % 12 + (pm ? 12 : 0);  // 12-hour clock
    year += 2000;

    boot_unix = (uint64_t)days_from_civil(year, month, day) * 86400 + hour * 3600 + min * 60 + sec;
    boot_us = time_us();
    kprintf("rtc: %u-%02u-%02u %02u:%02u:%02u UTC\n", year, month, day, hour, min, sec);
}

uint64_t rtc_now(void) {
    return boot_unix + (time_us() - boot_us) / 1000000;
}

uint64_t rtc_now_us(void) {
    return boot_unix * 1000000 + (time_us() - boot_us);
}
