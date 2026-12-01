#include "pci.h"
#include "io.h"
#include "lib.h"

// Legacy configuration access through ports 0xcf8/0xcfc. It reaches the first
// 256 bytes of every function, which is all that is needed so far.

#define MAX_DEVS 128

static pci_dev_t devs[MAX_DEVS];
static int ndevs;

static void select(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    outl(0xcf8, 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) | ((uint32_t)fn << 8) | (off & 0xfc));
}

static uint32_t read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    select(bus, dev, fn, off);
    return inl(0xcfc);
}

uint32_t pci_read32(const pci_dev_t *d, uint8_t off) { return read32(d->bus, d->dev, d->fn, off); }
uint16_t pci_read16(const pci_dev_t *d, uint8_t off) { return pci_read32(d, off) >> ((off & 2) * 8); }

void pci_write32(const pci_dev_t *d, uint8_t off, uint32_t v) {
    select(d->bus, d->dev, d->fn, off);
    outl(0xcfc, v);
}

void pci_write16(const pci_dev_t *d, uint8_t off, uint16_t v) {
    select(d->bus, d->dev, d->fn, off);
    outw(0xcfc + (off & 2), v);
}

uint64_t pci_bar(const pci_dev_t *d, int index, uint64_t *size) {
    uint8_t off = 0x10 + index * 4;
    uint32_t lo = pci_read32(d, off);
    if (lo & 1) return 0;
    bool is64 = ((lo >> 1) & 3) == 2;
    uint32_t hi = is64 ? pci_read32(d, off + 4) : 0;

    // Size it by writing all ones, with decoding off while the BAR is bogus.
    uint16_t cmd = pci_read16(d, 0x04);
    pci_write16(d, 0x04, cmd & ~3);
    pci_write32(d, off, 0xffffffff);
    uint32_t size_lo = pci_read32(d, off);
    pci_write32(d, off, lo);
    uint32_t size_hi = 0xffffffff;
    if (is64) {
        pci_write32(d, off + 4, 0xffffffff);
        size_hi = pci_read32(d, off + 4);
        pci_write32(d, off + 4, hi);
    }
    pci_write16(d, 0x04, cmd);

    *size = ~(((uint64_t)size_hi << 32) | (size_lo & ~0xfu)) + 1;
    return ((uint64_t)hi << 32) | (lo & ~0xfu);
}

static const char *describe(const pci_dev_t *d) {
    switch ((d->class << 8) | d->subclass) {
    case 0x0101: case 0x0106: return "storage (ATA/SATA)";
    case 0x0108: return "storage (NVMe)";
    case 0x0200: return "ethernet";
    case 0x0280: return "network";
    case 0x0300: return "display (VGA)";
    case 0x0380: return "display";
    case 0x0401: case 0x0403: return "audio";
    case 0x0600: return "host bridge";
    case 0x0601: return "ISA bridge";
    case 0x0604: return "PCI bridge";
    case 0x0c03: return d->prog_if == 0x30 ? "USB (xHCI)" : "USB";
    case 0x0c05: return "SMBus";
    default: return "";
    }
}

void pci_init(void) {
    for (unsigned bus = 0; bus < 256; bus++) {
        for (unsigned dev = 0; dev < 32; dev++) {
            if ((read32(bus, dev, 0, 0) & 0xffff) == 0xffff) continue;
            unsigned fns = (read32(bus, dev, 0, 0x0c) & 0x00800000) ? 8 : 1;
            for (unsigned fn = 0; fn < fns; fn++) {
                uint32_t id = read32(bus, dev, fn, 0);
                if ((id & 0xffff) == 0xffff || ndevs == MAX_DEVS) continue;
                uint32_t cls = read32(bus, dev, fn, 0x08);
                pci_dev_t *d = &devs[ndevs++];
                *d = (pci_dev_t){bus, dev, fn, id & 0xffff, id >> 16, cls >> 24, (cls >> 16) & 0xff, (cls >> 8) & 0xff};
                kprintf("pci: %02x:%02x.%u %04x:%04x class %02x%02x %s\n", bus, dev, fn, d->vendor,
                        d->device, d->class, d->subclass, describe(d));
            }
        }
    }
}

int pci_count(void) { return ndevs; }
const pci_dev_t *pci_get(int index) { return &devs[index]; }
