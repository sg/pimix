#ifndef PIMIX_BLOCK_BLOCK_H
#define PIMIX_BLOCK_BLOCK_H

#include <stddef.h>
#include <stdint.h>

// Devices that hold numbered sectors of 512 bytes: the SD card, its partitions, and later the
// mainboard's PSRAM. Each is a file under /dev, and each can hold a file system.

#define SECTOR_SIZE     512u
#define BLOCK_PARTS_MAX 4u

struct blockdev;
struct vnode;

// Some sectors in memory, of which several in a row on a device need not be together there.
struct block_part {
    const uint8_t *data;
    uint32_t count;
};

struct blockdev_ops {
    // Both may sleep, take buf anywhere in memory, and return 0 or an error.
    int (*read)(struct blockdev *dev, uint32_t sector, uint32_t count, void *buf);
    int (*write)(struct blockdev *dev, uint32_t sector, uint32_t count, const void *buf);
    // NULL for a device that gains nothing from being given parts together, which gets them one by one
    int (*write_parts)(struct blockdev *dev, uint32_t sector, const struct block_part *parts, unsigned n);
    // For a device that is something only while it is in use: called when it is opened or
    // mounted and was neither, which an error refuses, and when it is no longer either. Both
    // may sleep, and both may be NULL.
    int (*start)(struct blockdev *dev);
    void (*stop)(struct blockdev *dev);
};

struct blockdev {
    const char *name;
    // NULL for a partition, which uses those of the device it is a part of
    const struct blockdev_ops *ops;
    void *data;
    struct blockdev *whole;
    // a device's partitions, BLOCK_PARTS_MAX of them, or NULL
    struct blockdev *parts;
    uint32_t start;
    // 0 while there is nothing there: no card, or no such partition
    uint32_t sectors;
    // counts the times the medium has changed, so that what was opened or mounted on one card
    // is not carried out on the next
    uint32_t generation;
    // counts the writes that failed after the programs that asked for them had been told that all
    // was well: whoever is to be told compares it with what it was
    uint32_t lost_writes;
    // the same for those of a file system's records alone
    uint32_t lost_records;
    uint8_t type;
    uint8_t readonly;
    uint8_t mounted;
    // how many open files and mounts a whole device has, its partitions' included
    uint16_t users;
};

// Makes /dev/NAME for the device and for each of its partitions.
int blockdev_register(struct blockdev *dev);
// For the driver to call when a medium has arrived, with its size, or has gone, with 0. The
// partition table is read again and nothing read from the old medium is kept.
void blockdev_changed(struct blockdev *dev, uint32_t sectors);
// Reads the partition table again, which fails with -EBUSY while a partition is mounted.
int blockdev_rescan(struct blockdev *dev);
// The device a file under /dev stands for, or NULL if it is not a block device.
struct blockdev *blockdev_of(struct vnode *v);

// Counts one more use of the device, starting it if it was not in use, and one fewer, which
// writes what the cache holds for it before it is stopped.
int blockdev_get(struct blockdev *dev);
void blockdev_put(struct blockdev *dev);

// Straight to the device, past the cache.
int blockdev_read(struct blockdev *dev, uint32_t sector, uint32_t count, void *buf);
int blockdev_write(struct blockdev *dev, uint32_t sector, uint32_t count, const void *buf);
// Writes n parts one after another from a sector on. After an error any of them may not have been written.
int blockdev_write_parts(struct blockdev *dev, uint32_t sector, const struct block_part *parts, unsigned n);

#endif
