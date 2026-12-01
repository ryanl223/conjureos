#include "io.h"
#include "lib.h"
#include "mm.h"
#include "net/nic.h"
#include "pci.h"
#include "time.h"

// Driver for the Intel 8254x gigabit family as emulated by QEMU ("e1000").
// Polled, legacy descriptors, one buffer per descriptor. Register layout from
// Intel's PCI/PCI-X Family of Gigabit Ethernet Controllers developer's manual.

#define REG_CTRL   0x0000
#define REG_STATUS 0x0008
#define REG_ICR    0x00c0
#define REG_IMC    0x00d8
#define REG_RCTL   0x0100
#define REG_TCTL   0x0400
#define REG_TIPG   0x0410
#define REG_RDBAL  0x2800
#define REG_RDBAH  0x2804
#define REG_RDLEN  0x2808
#define REG_RDH    0x2810
#define REG_RDT    0x2818
#define REG_TDBAL  0x3800
#define REG_TDBAH  0x3804
#define REG_TDLEN  0x3808
#define REG_TDH    0x3810
#define REG_TDT    0x3818
#define REG_MTA    0x5200
#define REG_RAL    0x5400
#define REG_RAH    0x5404

#define CTRL_ASDE  (1u << 5)   // detect speed automatically
#define CTRL_SLU   (1u << 6)   // set link up
#define CTRL_RST   (1u << 26)
#define STATUS_LU  (1u << 1)
#define RCTL_EN    (1u << 1)
#define RCTL_BAM   (1u << 15)  // accept broadcast
#define RCTL_SECRC (1u << 26)  // strip the checksum
#define TCTL_EN    (1u << 1)
#define TCTL_PSP   (1u << 3)   // pad short packets

#define DESC_DONE  (1u << 0)
#define RX_EOP     (1u << 1)
#define TX_EOP     (1u << 0)
#define TX_IFCS    (1u << 1)   // append the checksum
#define TX_RS      (1u << 3)   // report when sent

#define RX_COUNT 64
#define TX_COUNT 32
#define BUF_SIZE 2048

struct rx_desc {
    uint64_t addr;
    uint16_t length, checksum;
    uint8_t status, errors;
    uint16_t special;
} __attribute__((packed));

struct tx_desc {
    uint64_t addr;
    uint16_t length;
    uint8_t cso, cmd, status, css;
    uint16_t special;
} __attribute__((packed));

static uint8_t *regs;
static volatile struct rx_desc *rx;
static volatile struct tx_desc *tx;
static uint8_t *rx_buf[RX_COUNT], *tx_buf[TX_COUNT];
static unsigned rx_next, tx_next;
static uint8_t mac[6];
static bool present;

static uint32_t rd(uint32_t reg) { return *(volatile uint32_t *)(regs + reg); }
static void wr(uint32_t reg, uint32_t v) { *(volatile uint32_t *)(regs + reg) = v; }

bool nic_init(void) {
    const pci_dev_t *dev = NULL;
    for (int i = 0; i < pci_count(); i++) {
        const pci_dev_t *d = pci_get(i);
        if (d->vendor == 0x8086 && (d->device == 0x100e || d->device == 0x100f)) dev = d;
    }
    if (!dev) return false;

    uint64_t size = 0;
    uint64_t bar = pci_bar(dev, 0, &size);
    if (!bar) return false;
    pci_write16(dev, 0x04, pci_read16(dev, 0x04) | 0x0006 | 0x0400);  // memory, DMA, no legacy interrupt
    regs = map_mmio(bar, size);

    wr(REG_CTRL, rd(REG_CTRL) | CTRL_RST);
    mdelay(10);
    wr(REG_IMC, 0xffffffff);  // no interrupts: this driver is polled
    rd(REG_ICR);

    // The card loads its address from its EEPROM into the first receive filter.
    uint32_t lo = rd(REG_RAL), hi = rd(REG_RAH);
    for (int i = 0; i < 4; i++) mac[i] = lo >> (8 * i);
    mac[4] = hi;
    mac[5] = hi >> 8;
    for (int i = 0; i < 128; i++) wr(REG_MTA + 4 * i, 0);

    uint64_t rx_phys = pmm_alloc(), tx_phys = pmm_alloc();
    rx = phys_to_virt(rx_phys);
    tx = phys_to_virt(tx_phys);
    for (int i = 0; i < RX_COUNT; i++) {
        uint64_t page = pmm_alloc();
        rx_buf[i] = phys_to_virt(page);
        rx[i].addr = page;
    }
    for (int i = 0; i < TX_COUNT; i++) {
        uint64_t page = pmm_alloc();
        tx_buf[i] = phys_to_virt(page);
        tx[i].addr = page;
        tx[i].status = DESC_DONE;  // free to use
    }

    wr(REG_RDBAL, (uint32_t)rx_phys);
    wr(REG_RDBAH, rx_phys >> 32);
    wr(REG_RDLEN, RX_COUNT * sizeof(struct rx_desc));
    wr(REG_RDH, 0);
    wr(REG_RDT, RX_COUNT - 1);
    wr(REG_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);  // 2048-byte buffers is the default

    wr(REG_TDBAL, (uint32_t)tx_phys);
    wr(REG_TDBAH, tx_phys >> 32);
    wr(REG_TDLEN, TX_COUNT * sizeof(struct tx_desc));
    wr(REG_TDH, 0);
    wr(REG_TDT, 0);
    wr(REG_TIPG, 10 | (8 << 10) | (6 << 20));
    wr(REG_TCTL, TCTL_EN | TCTL_PSP | (0x10 << 4) | (0x40 << 12));

    wr(REG_CTRL, rd(REG_CTRL) | CTRL_SLU | CTRL_ASDE);
    present = true;
    kprintf("net: e1000 at %02x:%02x.%u, address %02x:%02x:%02x:%02x:%02x:%02x\n", dev->bus, dev->dev, dev->fn,
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return true;
}

bool nic_present(void) { return present; }
const uint8_t *nic_mac(void) { return mac; }
bool nic_link_up(void) { return present && (rd(REG_STATUS) & STATUS_LU); }

void nic_send(const void *frame, size_t len) {
    if (!present || len > BUF_SIZE) return;
    volatile struct tx_desc *d = &tx[tx_next];
    // Ring full: give the card a moment to send, then drop the frame.
    for (uint64_t end = time_us() + 10000; !(d->status & DESC_DONE);)
        if (time_us() > end) return;
    memcpy(tx_buf[tx_next], frame, len);
    d->length = len;
    d->status = 0;
    d->cmd = TX_EOP | TX_IFCS | TX_RS;
    tx_next = (tx_next + 1) % TX_COUNT;
    __asm__ volatile("" : : : "memory");
    wr(REG_TDT, tx_next);
}

size_t nic_receive(void *buf, size_t max) {
    if (!present) return 0;
    for (;;) {
        volatile struct rx_desc *d = &rx[rx_next];
        if (!(d->status & DESC_DONE)) return 0;
        size_t len = d->length;
        bool good = (d->status & RX_EOP) && !d->errors && len <= max;
        if (good) memcpy(buf, rx_buf[rx_next], len);
        d->status = 0;
        wr(REG_RDT, rx_next);  // hand the descriptor back
        rx_next = (rx_next + 1) % RX_COUNT;
        if (good) return len;
    }
}
