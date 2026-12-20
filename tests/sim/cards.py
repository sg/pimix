"""Makes the SD card images that picocalc-sim is given for a test."""

import struct

SECTOR = 512
# where partitioning tools put the first partition: 1 MB in
FIRST = 2048


def partitioned(path, megabytes=64, first_megabytes=40):
    """An image with a partition table and nothing else: a FAT32 partition and then a Linux
    one that takes the rest. Returns the two as (first sector, sectors)."""
    sectors = megabytes * 2048
    first = (FIRST, first_megabytes * 2048)
    second = (first[0] + first[1], sectors - first[0] - first[1])
    table = bytearray(SECTOR)
    for i, (kind, (start, count)) in enumerate(((0x0c, first), (0x83, second))):
        # the addresses in cylinders, heads and sectors are left as "too large to say"
        table[446 + 16 * i:462 + 16 * i] = struct.pack("<B3sB3sII", 0, b"\xfe\xff\xff", kind, b"\xfe\xff\xff",
                                                        start, count)
    table[510:512] = b"\x55\xaa"
    with open(path, "wb") as image:
        image.write(table)
        image.truncate(sectors * SECTOR)
    return first, second
