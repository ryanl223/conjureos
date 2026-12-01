#include "idt.h"
#include "io.h"
#include "lib.h"

struct idt_entry {
    uint16_t offset_lo, selector;
    uint8_t ist, type;
    uint16_t offset_mid;
    uint32_t offset_hi, reserved;
} __attribute__((packed));

struct interrupt_frame {
    uint64_t rip, cs, rflags, rsp, ss;
};

static struct idt_entry idt[32];

static const char *const names[32] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range", "invalid opcode",
    "device not available", "double fault", "coprocessor overrun", "invalid TSS",
    "segment not present", "stack fault", "general protection", "page fault", "reserved",
    "x87 FP", "alignment check", "machine check", "SIMD FP", "virtualization", "control protection",
};

static _Noreturn void exception(unsigned vec, uint64_t err, struct interrupt_frame *f) {
    kprintf("\nEXCEPTION %u (%s) err=0x%lx\n  rip=0x%016lx rsp=0x%016lx rflags=0x%lx cr2=0x%016lx\n",
            vec, names[vec] ? names[vec] : "?", err, f->rip, f->rsp, f->rflags, read_cr2());
    halt_forever();
}

#define EXC(n) \
    __attribute__((interrupt)) static void exc##n(struct interrupt_frame *f) { exception(n, 0, f); }
#define EXC_ERR(n) \
    __attribute__((interrupt)) static void exc##n(struct interrupt_frame *f, uint64_t err) { exception(n, err, f); }

EXC(0) EXC(1) EXC(2) EXC(3) EXC(4) EXC(5) EXC(6) EXC(7) EXC_ERR(8) EXC(9) EXC_ERR(10) EXC_ERR(11)
EXC_ERR(12) EXC_ERR(13) EXC_ERR(14) EXC(15) EXC(16) EXC_ERR(17) EXC(18) EXC(19) EXC(20) EXC_ERR(21)

static void set_gate(unsigned vec, void *handler, uint16_t cs) {
    uint64_t addr = (uint64_t)handler;
    idt[vec] = (struct idt_entry){
        .offset_lo = addr & 0xffff, .selector = cs, .ist = 0, .type = 0x8e,
        .offset_mid = (addr >> 16) & 0xffff, .offset_hi = addr >> 32,
    };
}

void idt_init(void) {
    // Keep using the code segment the bootloader set up.
    uint16_t cs;
    __asm__ volatile("mov %%cs, %0" : "=r"(cs));

    void *const handlers[] = {exc0, exc1, exc2, exc3, exc4, exc5, exc6, exc7, exc8, exc9, exc10,
                              exc11, exc12, exc13, exc14, exc15, exc16, exc17, exc18, exc19, exc20, exc21};
    for (unsigned i = 0; i < sizeof handlers / sizeof handlers[0]; i++) set_gate(i, handlers[i], cs);

    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) idtr = {sizeof idt - 1, (uint64_t)idt};
    __asm__ volatile("lidt %0" : : "m"(idtr));
}
