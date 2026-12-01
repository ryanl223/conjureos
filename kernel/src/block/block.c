#include "block/block.h"

#define MAX_DISKS 8

static blockdev_t *disks[MAX_DISKS];
static int ndisks;

void block_register(blockdev_t *dev) {
    if (ndisks < MAX_DISKS) disks[ndisks++] = dev;
}

int block_count(void) {
    return ndisks;
}

blockdev_t *block_get(int index) {
    return index >= 0 && index < ndisks ? disks[index] : 0;
}
