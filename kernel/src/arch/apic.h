#pragma once
#include <stdint.h>

// The CPU's local interrupt controller, used for one thing: a periodic timer
// interrupt, which is what lets the kernel take the CPU back from a program.
void apic_init(void);
void apic_timer_start(unsigned hz);
void apic_timer_stop(void);
void apic_end_of_interrupt(void);

#define VECTOR_TIMER    32
#define VECTOR_SPURIOUS 255
