// Mbed TLS configuration for ConjureOS, on top of MicroPython's common one.
#pragma once

#define MBEDTLS_ECP_NIST_OPTIM

// 128-bit division would need the compiler's runtime library.
#define MBEDTLS_NO_UDBL_DIVISION

// Time comes from the kernel's clock (see mbedtls_port.c).
#include <time.h>
time_t conjure_time(time_t *out);
#define MBEDTLS_PLATFORM_TIME_MACRO conjure_time
#define MBEDTLS_PLATFORM_MS_TIME_ALT
#define MBEDTLS_PLATFORM_GMTIME_R_ALT

// No operating system services: memory from MicroPython's heap, entropy from
// mbedtls_hardware_poll().
#define MICROPY_MBEDTLS_CONFIG_BARE_METAL (1)

#include "extmod/mbedtls/mbedtls_config_common.h"
