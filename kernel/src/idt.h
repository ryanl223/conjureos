#pragma once

// Installs handlers for CPU exceptions that print what happened and stop.
// Hardware interrupts stay masked for now; drivers poll.
void idt_init(void);
