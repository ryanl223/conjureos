#pragma once
#include <stdint.h>

#define PAGE_SIZE 4096UL

void mm_init(void);

// One zeroed 4 KiB page of physical memory. Panics when memory runs out.
uint64_t pmm_alloc(void);
void pmm_free(uint64_t phys);

// All RAM is mapped at a fixed offset; device memory is too once it has been
// through map_mmio().
void *phys_to_virt(uint64_t phys);
void *map_mmio(uint64_t phys, uint64_t size);
