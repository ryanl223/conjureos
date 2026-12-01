#include "block/block.h"
#include "heap.h"
#include "io.h"
#include "lib.h"
#include "mm.h"
#include "pci.h"
#include "time.h"

// virtio block devices: the disks a virtual machine is given. This uses
// the older ("legacy") register layout, through I/O ports, which QEMU's
// default virtio-blk-pci device still offers alongside the newer one. As
// everywhere here, requests are waited for rather than interrupt-driven.

// Registers, as offsets from the device's I/O port base.
enum {
    REG_DEVICE_FEATURES = 0x00, REG_DRIVER_FEATURES = 0x04, REG_QUEUE_ADDRESS = 0x08, REG_QUEUE_SIZE = 0x0c,
    REG_QUEUE_SELECT = 0x0e, REG_QUEUE_NOTIFY = 0x10, REG_STATUS = 0x12, REG_CAPACITY = 0x14,
};
enum { STATUS_ACKNOWLEDGE = 1, STATUS_DRIVER = 2, STATUS_DRIVER_OK = 4 };
enum { FEATURE_READ_ONLY = 1 << 5, FEATURE_FLUSH = 1 << 9 };
enum { REQUEST_READ = 0, REQUEST_WRITE = 1, REQUEST_FLUSH = 4 };
enum { DESC_NEXT = 1, DESC_DEVICE_WRITES = 2 };

#define MAX_SECTORS 128  // per request: what the transfer buffer holds

// A request is a chain of buffers described in a table shared with the
// device: here always a header, the data, and a byte for the result.
struct descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};

struct request_header {
    uint32_t type, reserved;
    uint64_t sector;
};

struct disk {
    blockdev_t dev;
    uint16_t io;
    uint16_t queue_size;
    struct descriptor *descriptors;
    volatile uint16_t *available;  // flags, index, then the ring: requests offered to the device
    volatile uint16_t *used;       // flags, index, then pairs of 32-bit words: requests it has finished
    uint16_t seen;                 // how far along the used ring has been read
    // The device is told physical addresses, so what it reads and writes
    // sits in memory whose physical address is known: a page for the
    // header and result, and a run of pages for the data.
    struct request_header *header;
    uint8_t *result, *transfer;
    uint64_t header_phys, transfer_phys;
    bool can_flush;
    char name[16];
};

static bool request(struct disk *d, uint32_t type, uint64_t sector, uint32_t count, bool device_writes) {
    d->header->type = type;
    d->header->reserved = 0;
    d->header->sector = sector;
    *d->result = 0xff;
    int last = count ? 2 : 1;
    d->descriptors[0] = (struct descriptor){d->header_phys, sizeof *d->header, DESC_NEXT, 1};
    if (count) d->descriptors[1] = (struct descriptor){d->transfer_phys, count * SECTOR_SIZE, (uint16_t)(DESC_NEXT | (device_writes ? DESC_DEVICE_WRITES : 0)), 2};
    d->descriptors[last] = (struct descriptor){d->header_phys + 2048, 1, DESC_DEVICE_WRITES, 0};

    d->available[2 + d->available[1] % d->queue_size] = 0;  // the chain starts at descriptor 0
    __asm__ volatile("mfence");
    d->available[1] = (uint16_t)(d->available[1] + 1);
    __asm__ volatile("mfence");
    outw(d->io + REG_QUEUE_NOTIFY, 0);

    for (uint64_t deadline = time_us() + 10000000; d->used[1] == d->seen;) {
        if (time_us() > deadline) {
            kprintf("%s: no answer from the disk\n", d->name);
            return false;
        }
        cpu_pause();
    }
    d->seen = d->used[1];
    return *d->result == 0;
}

static bool disk_read(blockdev_t *dev, uint64_t sector, uint32_t count, void *buf) {
    struct disk *d = dev->driver;
    if (sector + count > dev->sectors) return false;
    for (uint32_t done = 0; done < count;) {
        uint32_t n = count - done < MAX_SECTORS ? count - done : MAX_SECTORS;
        if (!request(d, REQUEST_READ, sector + done, n, true)) return false;
        memcpy((uint8_t *)buf + (uint64_t)done * SECTOR_SIZE, d->transfer, (uint64_t)n * SECTOR_SIZE);
        done += n;
    }
    return true;
}

static bool disk_write(blockdev_t *dev, uint64_t sector, uint32_t count, const void *buf) {
    struct disk *d = dev->driver;
    if (dev->read_only || sector + count > dev->sectors) return false;
    for (uint32_t done = 0; done < count;) {
        uint32_t n = count - done < MAX_SECTORS ? count - done : MAX_SECTORS;
        memcpy(d->transfer, (const uint8_t *)buf + (uint64_t)done * SECTOR_SIZE, (uint64_t)n * SECTOR_SIZE);
        if (!request(d, REQUEST_WRITE, sector + done, n, false)) return false;
        done += n;
    }
    return true;
}

static bool disk_flush(blockdev_t *dev) {
    struct disk *d = dev->driver;
    return !d->can_flush || request(d, REQUEST_FLUSH, 0, 0, false);
}

static uint64_t page_round(uint64_t bytes) {
    return (bytes + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
}

static bool start(const pci_dev_t *pci, int number) {
    uint32_t bar = pci_read32(pci, 0x10);
    if (!(bar & 1)) return false;  // not the I/O port kind: this driver cannot talk to it
    struct disk *d = kzalloc(sizeof *d);
    d->io = (uint16_t)(bar & ~3u);
    ksnprintf(d->name, sizeof d->name, "vd%c", 'a' + number);
    pci_write16(pci, 0x04, pci_read16(pci, 0x04) | 0x0005 | 0x0400);  // I/O ports, DMA, no legacy interrupt

    outb(d->io + REG_STATUS, 0);  // reset
    outb(d->io + REG_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER);
    uint32_t offered = inl(d->io + REG_DEVICE_FEATURES);
    d->can_flush = offered & FEATURE_FLUSH;
    outl(d->io + REG_DRIVER_FEATURES, offered & FEATURE_FLUSH);

    // The one queue. Its size is the device's to choose, and its three
    // parts go at fixed places in one run of pages.
    outw(d->io + REG_QUEUE_SELECT, 0);
    d->queue_size = inw(d->io + REG_QUEUE_SIZE);
    if (!d->queue_size) {
        kfree(d);
        return false;
    }
    uint64_t first = page_round(16ULL * d->queue_size + 6 + 2ULL * d->queue_size), second = page_round(6 + 8ULL * d->queue_size);
    uint64_t queue = pmm_alloc_contiguous((first + second) / PAGE_SIZE);
    d->descriptors = phys_to_virt(queue);
    d->available = (volatile uint16_t *)((uint8_t *)phys_to_virt(queue) + 16ULL * d->queue_size);
    d->used = (volatile uint16_t *)((uint8_t *)phys_to_virt(queue) + first);
    d->available[0] = 1;  // no interrupts wanted
    outl(d->io + REG_QUEUE_ADDRESS, (uint32_t)(queue / PAGE_SIZE));

    d->header_phys = pmm_alloc();
    d->header = phys_to_virt(d->header_phys);
    d->result = (uint8_t *)d->header + 2048;
    d->transfer_phys = pmm_alloc_contiguous(MAX_SECTORS * SECTOR_SIZE / PAGE_SIZE);
    d->transfer = phys_to_virt(d->transfer_phys);
    outb(d->io + REG_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_DRIVER_OK);

    d->dev = (blockdev_t){
        .name = d->name, .sectors = inl(d->io + REG_CAPACITY) | (uint64_t)inl(d->io + REG_CAPACITY + 4) << 32,
        .read_only = offered & FEATURE_READ_ONLY, .read = disk_read, .write = disk_write, .flush = disk_flush, .driver = d,
    };
    block_register(&d->dev);
    kprintf("disk: %s, virtio at %02x:%02x.%x, %lu MiB%s\n", d->name, pci->bus, pci->dev, pci->fn, d->dev.sectors >> 11,
            d->dev.read_only ? ", read-only" : "");
    return true;
}

void virtio_blk_init(void) {
    int found = 0;
    for (int i = 0; i < pci_count(); i++) {
        const pci_dev_t *pci = pci_get(i);
        if (pci->vendor == 0x1af4 && pci->device == 0x1001 && start(pci, found)) found++;
    }
}
