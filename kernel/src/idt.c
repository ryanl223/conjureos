#include "idt.h"
#include "arch/apic.h"
#include "io.h"
#include "lib.h"
#include "linux/process.h"

struct idt_entry {
    uint16_t offset_lo, selector;
    uint8_t ist, type;
    uint16_t offset_mid;
    uint32_t offset_hi, reserved;
} __attribute__((packed));

struct interrupt_frame {
    uint64_t rip, cs, rflags, rsp, ss;
};

static struct idt_entry idt[256];

void timer_entry(void);              // arch/usermode.S
void ignored_interrupt_entry(void);

static const char *const names[32] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range", "invalid opcode",
    "device not available", "double fault", "coprocessor overrun", "invalid TSS",
    "segment not present", "stack fault", "general protection", "page fault", "reserved",
    "x87 FP", "alignment check", "machine check", "SIMD FP", "virtualization", "control protection",
};

static _Noreturn void exception(unsigned vec, uint64_t err, struct interrupt_frame *f) {
    // A fault in a user program, or caused by an address it handed the
    // kernel, ends that program the way the matching signal would.
    uint64_t addr = vec == 14 ? read_cr2() : 0;
    if (linux_owns_fault(vec == 14 ? addr : ~0ULL, f->cs & 3)) {
        int signal = vec == 0 ? 8 : vec == 6 ? 4 : vec == 3 ? 5 : 11;  // SIGFPE, SIGILL, SIGTRAP, else SIGSEGV
        linux_kill(signal, names[vec] ? names[vec] : "fault", addr, f->rip);
    }
    kprintf("\nEXCEPTION %u (%s) err=0x%lx\n  rip=0x%016lx rsp=0x%016lx rflags=0x%lx cr2=0x%016lx\n",
            vec, names[vec] ? names[vec] : "?", err, f->rip, f->rsp, f->rflags, read_cr2());
    halt_forever();
}

#define EXC(n) \
    __attribute__((interrupt)) static void exc##n(struct interrupt_frame *f) { exception(n, 0, f); }
#define EXC_ERR(n) \
    __attribute__((interrupt)) static void exc##n(struct interrupt_frame *f, uint64_t err) { exception(n, err, f); }

EXC(0) EXC(1) EXC(2) EXC(3) EXC(4) EXC(5) EXC(6) EXC(7) EXC_ERR(8) EXC(9) EXC_ERR(10) EXC_ERR(11)
EXC_ERR(12) EXC_ERR(13) EXC(15) EXC(16) EXC_ERR(17) EXC(18) EXC(19) EXC(20) EXC_ERR(21)

// Most page faults in a user program are its first touch of a page it is
// entitled to; those are satisfied and the program carries on.
__attribute__((interrupt)) static void exc14(struct interrupt_frame *f, uint64_t err) {
    if (linux_page_fault(read_cr2(), err)) return;
    exception(14, err, f);
}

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
    for (unsigned i = 32; i < 256; i++) set_gate(i, ignored_interrupt_entry, cs);
    set_gate(VECTOR_TIMER, timer_entry, cs);

    struct { uint16_t limit; uint64_t base; } __attribute__((packed)) idtr = {sizeof idt - 1, (uint64_t)idt};
    __asm__ volatile("lidt %0" : : "m"(idtr));
}
