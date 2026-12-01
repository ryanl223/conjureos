#pragma once
#include <stdint.h>

// Segment selectors. The order is the one the syscall/sysret instructions
// need: kernel code, kernel data, user data, user code.
#define KERNEL_CS 0x08
#define KERNEL_DS 0x10
#define USER_DS   0x1b
#define USER_CS   0x23

// Replaces the bootloader's segment table with our own, which adds user-mode
// segments and a task state segment.
void gdt_init(void);

// The stack the CPU switches to when an interrupt arrives in user mode.
void gdt_set_interrupt_stack(uint64_t top);
