#!/usr/bin/env python3
"""Builds a bootable disk image from a directory tree.

The image is an MBR-partitioned disk with one FAT32 EFI system partition
holding the tree. It boots in QEMU and can be written to a USB stick as is.

    mkimage.py <source directory> <output image> [size in MiB]

Without a size the image is made big enough for what goes in it.
"""
import math
import os
import struct
import sys
import time

SECTOR = 512
PART_START = 2048       # sectors; the usual 1 MiB alignment
RESERVED = 32           # sectors before the first FAT
NFATS = 2
END_OF_CHAIN = 0x0FFFFFFF


def fat_time(t):
    return (t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec // 2)


def fat_date(t):
    return ((t.tm_year - 1980) << 9) | (t.tm_mon << 5) | t.tm_mday


def short_name(name, taken):
    """An 8.3 alias for a long name, unique within its directory."""
    def clean(s):
        return "".join(c if c.isalnum() else "_" for c in s.upper())
    stem, _, ext = name.rpartition(".") if "." in name else (name, "", "")
    for n in range(1, 1000):
        tail = "~%d" % n
        alias = (clean(stem)[:8 - len(tail)] + tail).ljust(8) + clean(ext)[:3].ljust(3)
        if alias not in taken:
            taken.add(alias)
            return alias.encode("ascii")
    raise SystemExit("too many similar names in one directory: " + name)


def checksum(alias):
    total = 0
    for c in alias:
        total = (((total & 1) << 7) + (total >> 1) + c) & 0xFF
    return total


def dir_entries(name, alias, attr, cluster, size, stamp):
    """The long-name entries for a file followed by its 8.3 entry."""
    units = name.encode("utf-16-le")
    chars = [units[i:i + 2] for i in range(0, len(units), 2)]
    if len(chars) % 13:
        chars.append(b"\x00\x00")
    while len(chars) % 13:
        chars.append(b"\xff\xff")
    pieces = [chars[i:i + 13] for i in range(0, len(chars), 13)]
    out = b""
    for index in range(len(pieces), 0, -1):
        piece = pieces[index - 1]
        sequence = index | (0x40 if index == len(pieces) else 0)
        out += struct.pack("<B10sBBB12sH4s", sequence, b"".join(piece[0:5]), 0x0F, 0, checksum(alias),
                           b"".join(piece[5:11]), 0, b"".join(piece[11:13]))
    return out + short_entry(alias, attr, cluster, size, stamp)


def short_entry(alias, attr, cluster, size, stamp):
    return struct.pack("<11sBBBHHHHHHHI", alias, attr, 0, 0, fat_time(stamp), fat_date(stamp), fat_date(stamp),
                       cluster >> 16, fat_time(stamp), fat_date(stamp), cluster & 0xFFFF, size)


class Fat32:
    def __init__(self, sectors):
        self.sectors = sectors
        # The FAT must be big enough to describe every cluster that is left
        # once the FATs themselves are taken out.
        self.fat_sectors = math.ceil((sectors - RESERVED) * 4 / (SECTOR + 4 * NFATS))
        self.data_start = RESERVED + NFATS * self.fat_sectors
        self.clusters = sectors - self.data_start  # one sector per cluster
        if self.clusters < 65525:
            raise SystemExit("image too small to be FAT32")
        self.fat = [0x0FFFFFF8, END_OF_CHAIN]
        self.data = bytearray()
        self.stamp = time.gmtime()

    def store(self, payload):
        """Puts payload in a fresh run of clusters and returns the first one."""
        count = max(1, math.ceil(len(payload) / SECTOR))
        first = len(self.fat)
        if first + count - 2 > self.clusters:
            raise SystemExit("the files do not fit in the image; make it larger")
        self.fat += list(range(first + 1, first + count)) + [END_OF_CHAIN]
        self.data += payload.ljust(count * SECTOR, b"\x00")
        return first

    def add_directory(self, path, parent):
        """Writes a directory and everything below it; returns its first cluster."""
        names = sorted(os.listdir(path))
        is_root = parent is None
        slots = (0 if is_root else 2) + sum(1 + math.ceil((len(n) + 1) / 13) for n in names)
        cluster = self.store(b"\x00" * (slots * 32))  # reserve it first: the root must be cluster 2
        entries = b""
        if not is_root:
            entries += short_entry(b".          ", 0x10, cluster, 0, self.stamp)
            entries += short_entry(b"..         ", 0x10, parent or 0, 0, self.stamp)
        taken = set()
        for name in names:
            full = os.path.join(path, name)
            alias = short_name(name, taken)
            if os.path.isdir(full):
                child = self.add_directory(full, 0 if is_root else cluster)
                entries += dir_entries(name, alias, 0x10, child, 0, self.stamp)
            else:
                with open(full, "rb") as f:
                    content = f.read()
                first = self.store(content) if content else 0
                entries += dir_entries(name, alias, 0x20, first, len(content), self.stamp)
        offset = (cluster - 2) * SECTOR
        self.data[offset:offset + len(entries)] = entries
        return cluster

    def image(self):
        boot = bytearray(SECTOR)
        boot[0:3] = b"\xeb\x58\x90"
        boot[3:11] = b"CONJURE "
        struct.pack_into("<HBHBHHBHHHII", boot, 11, SECTOR, 1, RESERVED, NFATS, 0, 0, 0xF8, 0, 63, 255,
                         PART_START, self.sectors)
        struct.pack_into("<IHHIHH", boot, 36, self.fat_sectors, 0, 0, 2, 1, 6)  # root at cluster 2, FSInfo 1, backup 6
        struct.pack_into("<BBBI11s8s", boot, 64, 0x80, 0, 0x29, int(time.time()) & 0xFFFFFFFF, b"NO NAME    ", b"FAT32   ")
        boot[510:512] = b"\x55\xaa"

        info = bytearray(SECTOR)
        struct.pack_into("<I", info, 0, 0x41615252)
        struct.pack_into("<III", info, 484, 0x61417272, self.clusters - (len(self.fat) - 2), len(self.fat))
        info[510:512] = b"\x55\xaa"

        reserved = bytearray(RESERVED * SECTOR)
        for copy in (0, 6):  # the boot sector and FSInfo, and their backups
            reserved[copy * SECTOR:(copy + 1) * SECTOR] = boot
            reserved[(copy + 1) * SECTOR:(copy + 2) * SECTOR] = info
        table = struct.pack("<%dI" % len(self.fat), *self.fat).ljust(self.fat_sectors * SECTOR, b"\x00")
        body = bytes(reserved) + table * NFATS + bytes(self.data)
        return body.ljust(self.sectors * SECTOR, b"\x00")


def main():
    if len(sys.argv) not in (3, 4):
        raise SystemExit(__doc__)
    source, output = sys.argv[1], sys.argv[2]
    if len(sys.argv) == 4:
        megabytes = int(sys.argv[3])
    else:
        # Room for the files and the filesystem's own tables, with some to
        # spare, in steps of 32 MiB and never less than 64.
        content = sum(os.path.getsize(os.path.join(folder, name))
                      for folder, _, names in os.walk(source) for name in names)
        megabytes = max(64, -(-(content * 9 // 8 + (16 << 20)) // (32 << 20)) * 32)
    total = megabytes * 1024 * 1024 // SECTOR

    volume = Fat32(total - PART_START)
    volume.add_directory(source, None)

    mbr = bytearray(SECTOR)
    # One partition: EFI system partition (type 0xEF), addressed by LBA.
    struct.pack_into("<B3sB3sII", mbr, 446, 0x00, b"\xfe\xff\xff", 0xEF, b"\xfe\xff\xff", PART_START, total - PART_START)
    mbr[510:512] = b"\x55\xaa"

    with open(output, "wb") as f:
        f.write(mbr.ljust(PART_START * SECTOR, b"\x00"))
        f.write(volume.image())


if __name__ == "__main__":
    main()
