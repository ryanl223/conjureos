#pragma once
#include <limine.h>
#include "lib.h"

// What the bootloader handed over. Valid after boot_init().
extern struct limine_framebuffer *boot_fb;
extern struct limine_memmap_response *boot_memmap;
extern uint64_t hhdm_offset;  // virtual address at which physical address 0 is mapped

void boot_init(void);
