#pragma once
#include <stdint.h>

typedef struct {
    uint8_t bus, dev, fn;
    uint16_t vendor, device;
    uint8_t class, subclass, prog_if;
} pci_dev_t;

// Finds every PCI function and logs it.
void pci_init(void);
int pci_count(void);
const pci_dev_t *pci_get(int index);

uint32_t pci_read32(const pci_dev_t *d, uint8_t off);
uint16_t pci_read16(const pci_dev_t *d, uint8_t off);
void pci_write32(const pci_dev_t *d, uint8_t off, uint32_t v);
void pci_write16(const pci_dev_t *d, uint8_t off, uint16_t v);

// Address and size of a memory BAR; returns 0 for an I/O or unassigned BAR.
uint64_t pci_bar(const pci_dev_t *d, int index, uint64_t *size);
