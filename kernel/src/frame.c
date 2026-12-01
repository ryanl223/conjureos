#include "frame.h"
#include "io.h"
#include "time.h"
#include "usb/xhci.h"

#define FRAME_US (1000000 / 60)

static uint64_t next_frame;

void frame_wait(void) {
    uint64_t now = time_us();
    // On the first call, or after falling far behind, start counting afresh
    // instead of racing to catch up.
    if (!next_frame || now > next_frame + 5 * FRAME_US) next_frame = now;
    next_frame += FRAME_US;
    do {
        xhci_poll();
        cpu_pause();
    } while (time_us() < next_frame);
}
