// What Mbed TLS needs from the platform: the time, for checking certificate
// dates. (Random numbers reach it through mp_hal_get_random in port.c.)

#include <time.h>

#include "mbedtls/build_info.h"
#include "mbedtls/platform_time.h"
#include "mbedtls/platform_util.h"

#include "rtc.h"
#include "time.h"

time_t conjure_time(time_t *out) {
    time_t now = rtc_now();
    if (out) *out = now;
    return now;
}

mbedtls_ms_time_t mbedtls_ms_time(void) {
    return time_us() / 1000;
}

struct tm *mbedtls_platform_gmtime_r(const mbedtls_time_t *tt, struct tm *out) {
    // Days since 1970 to a calendar date (proleptic Gregorian).
    long days = *tt / 86400, rem = *tt % 86400;
    if (rem < 0) { rem += 86400; days--; }
    long z = days + 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned day = doy - (153 * mp + 2) / 5 + 1;
    unsigned month = mp < 10 ? mp + 3 : mp - 9;
    long year = (long)yoe + era * 400 + (month <= 2);

    out->tm_sec = rem % 60;
    out->tm_min = rem / 60 % 60;
    out->tm_hour = rem / 3600;
    out->tm_mday = day;
    out->tm_mon = month - 1;
    out->tm_year = year - 1900;
    out->tm_wday = (int)((days % 7 + 11) % 7);  // 1970-01-01 was a Thursday
    out->tm_yday = 0;
    out->tm_isdst = 0;
    return out;
}
