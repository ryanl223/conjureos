// Shared between the two halves of the port.
#pragma once
#include <stdint.h>

#include <stdbool.h>

// Services the devices, gives Linux programs and the consoles their turn,
// and turns Ctrl-C into a KeyboardInterrupt for running code. Returns true
// if a Linux program had something to do.
bool conjure_poll(void);

// Hands the screen back to the text console if a script was drawing on it.
void conjure_text_mode(void);

// Finds a script or data file by path, or by name among the boot files.
// NULL if there is none.
const uint8_t *conjure_find_file(const char *name, uint64_t *size);

// Tells conjure_poll that a Ctrl-C held right now has been dealt with.
void conjure_ctrl_c_handled(void);

// Starts the network stack if there is a network card. Safe to call again.
void conjure_net_init(void);
