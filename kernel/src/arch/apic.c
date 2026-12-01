#include "arch/apic.h"
#include "io.h"
#include "lib.h"
#include "mm.h"
#include "time.h"

#define MSR_APIC_BASE 0x1b
#define REG_EOI       0x0b0
#define REG_SPURIOUS  0x0f0
#define REG_LVT_TIMER 0x320
#define REG_INITIAL   0x380
#define REG_CURRENT   0x390
#define REG_DIVIDE    0x3e0

static uint8_t *mmio;        // NULL in x2APIC mode, where the registers are MSRs instead
static uint64_t ticks_per_second;

static uint32_t apic_read(uint32_t reg) {
    return mmio ? *(volatile uint32_t *)(mmio + reg) : (uint32_t)rdmsr(0x800 + (reg >> 4));
}

static void apic_write(uint32_t reg, uint32_t value) {
    if (mmio) *(volatile uint32_t *)(mmio + reg) = value;
    else wrmsr(0x800 + (reg >> 4), value);
}

void apic_init(void) {
    // Nothing here uses the legacy interrupt controllers; silence them.
    outb(0x21, 0xff);
    outb(0xa1, 0xff);

    uint64_t base = rdmsr(MSR_APIC_BASE);
    if (!(base & (1 << 10))) mmio = map_mmio(base & 0xfffffffffffff000ULL, 0x1000);
    apic_write(REG_SPURIOUS, 0x100 | VECTOR_SPURIOUS);  // enabled
    apic_write(REG_LVT_TIMER, 1 << 16);                 // timer masked until wanted
    apic_write(REG_DIVIDE, 0x3);                        // count at 1/16 of the bus clock

    // See how fast it counts, against the already calibrated TSC.
    apic_write(REG_INITIAL, 0xffffffff);
    udelay(10000);
    uint32_t elapsed = 0xffffffff - apic_read(REG_CURRENT);
    apic_write(REG_INITIAL, 0);
    ticks_per_second = (uint64_t)elapsed * 100;
    kprintf("apic: %s mode, timer at %lu kHz\n", mmio ? "xAPIC" : "x2APIC", ticks_per_second / 1000);
}

void apic_timer_start(unsigned hz) {
    apic_write(REG_LVT_TIMER, VECTOR_TIMER | (1 << 17));  // periodic
    apic_write(REG_INITIAL, (uint32_t)(ticks_per_second / hz));
}

void apic_timer_stop(void) {
    apic_write(REG_LVT_TIMER, 1 << 16);
    apic_write(REG_INITIAL, 0);
}

void apic_end_of_interrupt(void) {
    apic_write(REG_EOI, 0);
}
