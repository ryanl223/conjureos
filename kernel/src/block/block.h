#pragma once
#include <stdbool.h>
#include <stdint.h>

// Disks, as arrays of 512-byte sectors. Drivers register what they find;
// whatever stores data on them asks here.

#define SECTOR_SIZE 512

typedef struct blockdev {
    const char *name;
    uint64_t sectors;
    bool read_only;
    // Whole sectors, any count. False if the device reports an error.
    bool (*read)(struct blockdev *dev, uint64_t sector, uint32_t count, void *buf);
    bool (*write)(struct blockdev *dev, uint64_t sector, uint32_t count, const void *buf);
    bool (*flush)(struct blockdev *dev);  // have the device commit what it was given; may be NULL
    void *driver;
} blockdev_t;

void block_register(blockdev_t *dev);
int block_count(void);
blockdev_t *block_get(int index);

// Finds and registers the virtio disks (what QEMU provides).
void virtio_blk_init(void);
