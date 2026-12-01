#pragma once

// Drivers here are polled, not interrupt-driven, so anything that waits must
// keep calling this: it services USB and whatever else has registered.
void poll_devices(void);

// Adds a function to be called from every poll_devices().
void poll_add(void (*fn)(void));
