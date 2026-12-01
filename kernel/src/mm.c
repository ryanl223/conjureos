#include "mm.h"
#include "boot.h"
#include "io.h"
#include "lib.h"

#define PTE_PRESENT  (1ULL << 0)
#define PTE_WRITE    (1ULL << 1)
#define PTE_PWT      (1ULL << 3)
#define PTE_PCD      (1ULL << 4)
#define PTE_HUGE     (1ULL << 7)
#define PTE_ADDR     0x000ffffffffff000ULL

// Pages are handed out in ascending order from the usable regions of the
// boot memory map; freed pages go on a list threaded through the pages
// themselves and are reused first.
static uint64_t region, next_page, free_list, total_pages;

void *phys_to_virt(uint64_t phys) {
    return (void *)(phys + hhdm_offset);
}

static bool region_usable(uint64_t i) {
    return boot_memmap->entries[i]->type == LIMINE_MEMMAP_USABLE;
}

void mm_init(void) {
    if (read_cr4() & (1ULL << 12)) panic("5-level paging is not supported");
    for (uint64_t i = 0; i < boot_memmap->entry_count; i++)
        if (region_usable(i)) total_pages += boot_memmap->entries[i]->length / PAGE_SIZE;
    region = 0;
    next_page = 0;
    kprintf("mm: %lu MiB usable\n", total_pages * PAGE_SIZE >> 20);
}

uint64_t pmm_alloc(void) {
    uint64_t phys;
    if (free_list) {
        phys = free_list;
        free_list = *(uint64_t *)phys_to_virt(phys);
    } else {
        for (;;) {
            if (region >= boot_memmap->entry_count) panic("out of physical memory");
            struct limine_memmap_entry *e = boot_memmap->entries[region];
            uint64_t base = e->base < 0x100000 ? 0x100000 : e->base;  // leave the first MiB alone
            if (next_page < base) next_page = base;
            if (region_usable(region) && next_page + PAGE_SIZE <= e->base + e->length) break;
            region++;
        }
        phys = next_page;
        next_page += PAGE_SIZE;
    }
    memset(phys_to_virt(phys), 0, PAGE_SIZE);
    return phys;
}

void pmm_free(uint64_t phys) {
    *(uint64_t *)phys_to_virt(phys) = free_list;
    free_list = phys;
}

static void map_page(uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t *table = phys_to_virt(read_cr3() & PTE_ADDR);
    for (int level = 3; level > 0; level--) {
        uint64_t *entry = &table[(virt >> (12 + 9 * level)) & 0x1ff];
        if (!(*entry & PTE_PRESENT)) *entry = pmm_alloc() | PTE_PRESENT | PTE_WRITE;
        else if (*entry & PTE_HUGE) return;  // already covered by a large page
        table = phys_to_virt(*entry & PTE_ADDR);
    }
    uint64_t *entry = &table[(virt >> 12) & 0x1ff];
    if (*entry & PTE_PRESENT) return;
    *entry = phys | flags;
    __asm__ volatile("invlpg (%0)" : : "r"(virt) : "memory");
}

void *map_mmio(uint64_t phys, uint64_t size) {
    uint64_t start = phys & ~(PAGE_SIZE - 1);
    uint64_t end = (phys + size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    // PCD+PWT selects the uncached memory type in the default PAT.
    for (uint64_t p = start; p < end; p += PAGE_SIZE)
        map_page(hhdm_offset + p, p, PTE_PRESENT | PTE_WRITE | PTE_PCD | PTE_PWT);
    return phys_to_virt(phys);
}
