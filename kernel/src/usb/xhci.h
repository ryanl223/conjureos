#pragma once
#include <stdbool.h>
#include "pci.h"

// Takes over an xHCI USB host controller and sets up the devices plugged
// into it, directly or through hubs. Keyboards feed the input layer.
bool xhci_init(const pci_dev_t *pd);

// Handles whatever the controllers have reported since the last call: key
// reports, devices plugged in or pulled. Call it often.
void xhci_poll(void);
