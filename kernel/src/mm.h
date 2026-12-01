#pragma once
#include <stdint.h>

#define PAGE_SIZE 4096UL

void mm_init(void);

// One zeroed 4 KiB page of physical memory. Panics when memory runs out.
uint64_t pmm_alloc(void);
uint64_t pmm_alloc_contiguous(uint64_t count);  // that many pages in a row, zeroed; for devices that need it. Never freed.
void pmm_free(uint64_t phys);
uint64_t pmm_total_kb(void);
uint64_t pmm_free_kb(void);

// All RAM is mapped at a fixed offset; device memory is too once it has been
// through map_mmio().
void *phys_to_virt(uint64_t phys);
void *map_mmio(uint64_t phys, uint64_t size);

// Adds memory to the end of the kernel heap region and returns where the new
// part starts. For heap.c.
void *kheap_extend(uint64_t bytes);

// Address spaces. Each is a top-level page table: its upper half is the
// kernel's, shared by all of them; its lower half belongs to one process.
#define VM_PRESENT (1ULL << 0)
#define VM_WRITE   (1ULL << 1)
#define VM_USER    (1ULL << 2)
#define VM_NOEXEC  (1ULL << 63)

uint64_t vm_kernel(void);              // the kernel's own address space
uint64_t vm_create(void);              // a new one with an empty lower half
void vm_destroy(uint64_t space);       // frees its lower half and every page mapped there
void vm_activate(uint64_t space);
void vm_map(uint64_t space, uint64_t virt, uint64_t phys, uint64_t flags);
uint64_t vm_unmap(uint64_t space, uint64_t virt);  // returns the page that was there, or 0
uint64_t vm_entry(uint64_t space, uint64_t virt);  // the page table entry, or 0 if there is none
// The first address from virt on, below end, that has a page; end if there is none.
uint64_t vm_next_present(uint64_t space, uint64_t virt, uint64_t end);
void vm_reprotect(uint64_t space, uint64_t virt, uint64_t flags);  // no effect if nothing is mapped
