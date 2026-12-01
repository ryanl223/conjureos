// What MicroPython's hardware abstraction layer needs from this port beyond
// the functions py/mphal.h already declares (they are in port.c).
#include <stddef.h>
#include <stdint.h>
#include "shared/runtime/interrupt_char.h"

// Cryptographic-quality random bytes; TLS takes its entropy from here.
void mp_hal_get_random(size_t n, uint8_t *buf);
