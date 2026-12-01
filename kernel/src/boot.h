#pragma once
#include <limine.h>
#include "lib.h"

// What the bootloader handed over. Valid after boot_init().
extern struct limine_framebuffer *boot_fb;
extern struct limine_memmap_response *boot_memmap;
extern uint64_t hhdm_offset;  // virtual address at which physical address 0 is mapped

void boot_init(void);

#define KERNEL_STACK_SIZE (1024 * 1024)
uint64_t boot_stack_size(void);  // what the bootloader actually gave us

// Files loaded by the bootloader from the boot volume, by index. The name is
// the last component of the path.
unsigned boot_file_count(void);
const char *boot_file_name(unsigned index);
const char *boot_file_path(unsigned index);  // as on the boot volume, e.g. /boot/bin/hello
const void *boot_file_data(unsigned index, uint64_t *size);
