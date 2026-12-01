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
static uint64_t region, next_page, free_list, total_pages, used_pages;
static uint64_t kernel_space;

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

    // Every address space shares the kernel half by copying its 256 top-level
    // entries. Fill in all of them now, so that a kernel mapping made later
    // lands in a table every address space already points to.
    kernel_space = read_cr3() & PTE_ADDR;
    uint64_t *top = phys_to_virt(kernel_space);
    for (int i = 256; i < 512; i++)
        if (!(top[i] & PTE_PRESENT)) top[i] = pmm_alloc() | PTE_PRESENT | PTE_WRITE;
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
    used_pages++;
    return phys;
}

// Taken from memory that has never been handed out, where pages still lie
// one after another.
uint64_t pmm_alloc_contiguous(uint64_t count) {
    for (;;) {
        if (region >= boot_memmap->entry_count) panic("out of physical memory");
        struct limine_memmap_entry *e = boot_memmap->entries[region];
        uint64_t base = e->base < 0x100000 ? 0x100000 : e->base;
        if (next_page < base) next_page = base;
        if (region_usable(region) && next_page + count * PAGE_SIZE <= e->base + e->length) break;
        region++;
    }
    uint64_t phys = next_page;
    next_page += count * PAGE_SIZE;
    memset(phys_to_virt(phys), 0, count * PAGE_SIZE);
    used_pages += count;
    return phys;
}

uint64_t pmm_total_kb(void) { return total_pages * (PAGE_SIZE / 1024); }
uint64_t pmm_free_kb(void) { return (total_pages - used_pages) * (PAGE_SIZE / 1024); }

void pmm_free(uint64_t phys) {
    *(uint64_t *)phys_to_virt(phys) = free_list;
    free_list = phys;
    used_pages--;
}

// Finds the page table entry for an address, making the tables on the way
// down if asked to. NULL if there is none, or a large page is in the way.
static uint64_t *find_entry(uint64_t space, uint64_t virt, bool create, uint64_t table_flags) {
    uint64_t *table = phys_to_virt(space);
    for (int level = 3; level > 0; level--) {
        uint64_t *entry = &table[(virt >> (12 + 9 * level)) & 0x1ff];
        if (!(*entry & PTE_PRESENT)) {
            if (!create) return NULL;
            *entry = pmm_alloc() | table_flags;
        } else if (*entry & PTE_HUGE) {
            return NULL;
        }
        table = phys_to_virt(*entry & PTE_ADDR);
    }
    return &table[(virt >> 12) & 0x1ff];
}

static void flush(uint64_t virt) {
    __asm__ volatile("invlpg (%0)" : : "r"(virt) : "memory");
}

static void map_page(uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t *entry = find_entry(kernel_space, virt, true, PTE_PRESENT | PTE_WRITE);
    if (!entry || (*entry & PTE_PRESENT)) return;  // already mapped, perhaps by a large page
    *entry = phys | flags;
    flush(virt);
}

// The kernel heap lives in its own stretch of address space, clear of the
// direct map of physical memory and of the kernel image.
#define HEAP_BASE 0xffffd00000000000ULL

void *kheap_extend(uint64_t bytes) {
    static uint64_t end = HEAP_BASE;
    uint64_t start = end;
    for (; end < start + bytes; end += PAGE_SIZE) map_page(end, pmm_alloc(), PTE_PRESENT | PTE_WRITE | VM_NOEXEC);
    return (void *)start;
}

uint64_t vm_kernel(void) {
    return kernel_space;
}

uint64_t vm_create(void) {
    uint64_t space = pmm_alloc();
    memcpy((uint64_t *)phys_to_virt(space) + 256, (uint64_t *)phys_to_virt(kernel_space) + 256, 256 * 8);
    return space;
}

static void free_tables(uint64_t table_phys, int level) {
    uint64_t *table = phys_to_virt(table_phys);
    for (int i = 0; i < (level == 3 ? 256 : 512); i++) {
        if (!(table[i] & PTE_PRESENT)) continue;
        if (level > 0) free_tables(table[i] & PTE_ADDR, level - 1);
        else pmm_free(table[i] & PTE_ADDR);
    }
    if (level < 3) pmm_free(table_phys);
}

void vm_destroy(uint64_t space) {
    free_tables(space, 3);  // at the top level, only the lower (user) half
    pmm_free(space);
}

void vm_activate(uint64_t space) {
    write_cr3(space);
}

void vm_map(uint64_t space, uint64_t virt, uint64_t phys, uint64_t flags) {
    // Tables on the way down allow everything; the last level decides.
    uint64_t *entry = find_entry(space, virt, true, PTE_PRESENT | PTE_WRITE | VM_USER);
    if (!entry) panic("vm_map: large page in the way at 0x%lx", virt);
    *entry = phys | flags;
    flush(virt);
}

uint64_t vm_unmap(uint64_t space, uint64_t virt) {
    uint64_t *entry = find_entry(space, virt, false, 0);
    if (!entry || !(*entry & PTE_PRESENT)) return 0;
    uint64_t phys = *entry & PTE_ADDR;
    *entry = 0;
    flush(virt);
    return phys;
}

uint64_t vm_entry(uint64_t space, uint64_t virt) {
    uint64_t *entry = find_entry(space, virt, false, 0);
    return entry ? *entry : 0;
}

// Walks past whole missing page tables at a time, so that a huge mapping
// with few pages in it is quick to go through.
uint64_t vm_next_present(uint64_t space, uint64_t virt, uint64_t end) {
    while (virt < end) {
        uint64_t *table = phys_to_virt(space);
        int level = 3;
        for (; level > 0; level--) {
            uint64_t entry = table[(virt >> (12 + 9 * level)) & 0x1ff];
            if (!(entry & PTE_PRESENT) || (entry & PTE_HUGE)) break;
            table = phys_to_virt(entry & PTE_ADDR);
        }
        if (level == 0) {
            if (table[(virt >> 12) & 0x1ff] & PTE_PRESENT) return virt;
            virt += PAGE_SIZE;
        } else {
            uint64_t span = 1ULL << (12 + 9 * level);
            virt = (virt & ~(span - 1)) + span;
        }
    }
    return end;
}

void vm_reprotect(uint64_t space, uint64_t virt, uint64_t flags) {
    uint64_t *entry = find_entry(space, virt, false, 0);
    if (!entry || !(*entry & PTE_PRESENT)) return;
    *entry = (*entry & PTE_ADDR) | flags;
    flush(virt);
}

void *map_mmio(uint64_t phys, uint64_t size) {
    uint64_t start = phys & ~(PAGE_SIZE - 1);
    uint64_t end = (phys + size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    // PCD+PWT selects the uncached memory type in the default PAT.
    for (uint64_t p = start; p < end; p += PAGE_SIZE)
        map_page(hhdm_offset + p, p, PTE_PRESENT | PTE_WRITE | PTE_PCD | PTE_PWT);
    return phys_to_virt(phys);
}
