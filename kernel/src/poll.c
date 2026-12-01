#include "poll.h"
#include "lib.h"
#include "usb/xhci.h"

static void (*extra[8])(void);
static unsigned nextra;

void poll_add(void (*fn)(void)) {
    if (nextra == sizeof extra / sizeof extra[0]) panic("poll: too many handlers");
    extra[nextra++] = fn;
}

void poll_devices(void) {
    xhci_poll();
    for (unsigned i = 0; i < nextra; i++) extra[i]();
}
