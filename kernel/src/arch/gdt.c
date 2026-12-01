#include "arch/gdt.h"
#include "lib.h"

struct tss {
    uint32_t reserved0;
    uint64_t rsp[3];  // stacks for entry to rings 0-2; only rsp[0] is used
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3, io_map;
} __attribute__((packed));

static struct tss tss;
static uint64_t gdt[7];  // null, four segments, and the 16-byte TSS descriptor

void gdt_set_interrupt_stack(uint64_t top) {
    tss.rsp[0] = top;
}

void gdt_init(void) {
    uint64_t base = (uint64_t)&tss, limit = sizeof tss - 1;
    tss.io_map = sizeof tss;  // no I/O permission bitmap

    gdt[1] = 0x00af9a000000ffffULL;  // kernel code, 64-bit
    gdt[2] = 0x00cf92000000ffffULL;  // kernel data
    gdt[3] = 0x00cff2000000ffffULL;  // user data
    gdt[4] = 0x00affa000000ffffULL;  // user code, 64-bit
    gdt[5] = limit | ((base & 0xffffff) << 16) | (0x89ULL << 40) | (((base >> 24) & 0xff) << 56);
    gdt[6] = base >> 32;

    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) gdtr = {sizeof gdt - 1, (uint64_t)gdt};
    // Load it, then reload every segment register; the code segment can only
    // be changed with a far return.
    __asm__ volatile(
        "lgdt %0\n"
        "pushq $0x08\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        "movl $0x10, %%eax\n"
        "movl %%eax, %%ds\n"
        "movl %%eax, %%es\n"
        "movl %%eax, %%ss\n"
        "xorl %%eax, %%eax\n"
        "movl %%eax, %%fs\n"
        "movl %%eax, %%gs\n"
        "movl $0x28, %%eax\n"
        "ltr %%ax\n"
        : : "m"(gdtr) : "rax", "memory");
}
