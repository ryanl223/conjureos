#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The network card, whichever driver is behind it. Frames are whole Ethernet
// frames without the checksum.

// Finds a supported card and brings it up. False if there is none.
bool nic_init(void);
bool nic_present(void);
const uint8_t *nic_mac(void);  // six bytes
bool nic_link_up(void);

void nic_send(const void *frame, size_t len);

// Copies the next received frame into buf and returns its length, or 0 when
// nothing is waiting.
size_t nic_receive(void *buf, size_t max);
