// Shared between the two halves of the port.
#pragma once

// Services USB and turns Ctrl-C into a KeyboardInterrupt for running code.
void conjure_poll(void);

// Hands the screen back to the text console if a script was drawing on it.
void conjure_text_mode(void);

// Tells conjure_poll that a Ctrl-C held right now has been dealt with.
void conjure_ctrl_c_handled(void);

// Starts the network stack if there is a network card. Safe to call again.
void conjure_net_init(void);
