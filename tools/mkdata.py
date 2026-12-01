#!/usr/bin/env python3
"""Makes an empty ConjureOS data disk.

    mkdata.py OUT [size in MiB, default 8192]

ConjureOS keeps /root and /home on a disk like this one, so that files
there survive a power-off. The file is sparse: it takes up only as much
room as has been written to it.

The disk starts with one sector saying what it is: "CONJDATA", then four
32-bit little-endian numbers: the format version (1), which half of the
disk holds the log (0), the log's generation (1), and a CRC-32 of the 20
bytes before it. The rest, in two halves, is for the log of changes; see
kernel/src/linux/store.c.
"""
import struct, sys, zlib


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    megabytes = int(sys.argv[2]) if len(sys.argv) == 3 else 8192
    head = b"CONJDATA" + struct.pack("<III", 1, 0, 1)
    with open(sys.argv[1], "wb") as f:
        f.write(head + struct.pack("<I", zlib.crc32(head)))
        f.truncate(megabytes * 1024 * 1024)
    print("mkdata: %s: an empty data disk of %d MiB" % (sys.argv[1], megabytes))


if __name__ == "__main__":
    main()
