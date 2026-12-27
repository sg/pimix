#include "block/block.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>

#include "block/bcache.h"
#include "core/kmem.h"
#include "core/kprintf.h"
#include "core/uaccess.h"
#include "fs/dev.h"
#include "fs/vfs.h"

#define MBR_ENTRIES   446u
#define MBR_SIGNATURE 510u

// What a file open on a device remembers of it.
struct opened {
    struct blockdev *dev;
    uint32_t generation;
};

static const struct file_ops block_ops;

int blockdev_read(struct blockdev *dev, uint32_t sector, uint32_t count, void *buf)
{
    if (sector >= dev->sectors || count > dev->sectors - sector)
        return dev->sectors ? -EINVAL : -ENXIO;
    while (dev->whole) {
        sector += dev->start;
        dev = dev->whole;
    }
    return dev->ops->read(dev, sector, count, buf);
}

int blockdev_write(struct blockdev *dev, uint32_t sector, uint32_t count, const void *buf)
{
    if (sector >= dev->sectors || count > dev->sectors - sector)
        return dev->sectors ? -EINVAL : -ENXIO;
    if (dev->readonly)
        return -EROFS;
    while (dev->whole) {
        sector += dev->start;
        dev = dev->whole;
    }
    return dev->ops->write(dev, sector, count, buf);
}

int blockdev_write_parts(struct blockdev *dev, uint32_t sector, const struct block_part *parts, unsigned n)
{
    uint32_t count = 0;
    int err = 0;

    for (unsigned i = 0; i < n; i++)
        count += parts[i].count;
    if (sector >= dev->sectors || count > dev->sectors - sector)
        return dev->sectors ? -EINVAL : -ENXIO;
    if (dev->readonly)
        return -EROFS;
    while (dev->whole) {
        sector += dev->start;
        dev = dev->whole;
    }
    if (dev->ops->write_parts)
        return dev->ops->write_parts(dev, sector, parts, n);
    for (unsigned i = 0; !err && i < n; i++) {
        err = dev->ops->write(dev, sector, parts[i].count, parts[i].data);
        sector += parts[i].count;
    }
    return err;
}

static uint32_t le32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static const char *type_text(uint8_t type)
{
    switch (type) {
    case 0x01: case 0x04: case 0x06: case 0x0e: return "FAT";
    case 0x0b: case 0x0c: return "FAT32";
    case 0x07: return "exFAT or NTFS";
    case 0x82: return "Linux swap";
    case 0x83: return "Linux";
    default: return NULL;
    }
}

// Fills in the partitions from the table in the device's first sector. Only the four entries
// of that table are understood: not the further ones of an extended partition, and not GPT.
static void read_partitions(struct blockdev *dev)
{
    uint8_t *sector;

    if (!dev->parts)
        return;
    for (unsigned i = 0; i < BLOCK_PARTS_MAX; i++) {
        dev->parts[i].start = dev->parts[i].sectors = 0;
        dev->parts[i].type = 0;
        dev->parts[i].generation = dev->generation;
        dev->parts[i].readonly = dev->readonly;
    }
    if (!dev->sectors)
        return;
    sector = kmalloc(SECTOR_SIZE);
    if (!sector)
        return;
    if (blockdev_read(dev, 0, 1, sector) == 0 && sector[MBR_SIGNATURE] == 0x55 && sector[MBR_SIGNATURE + 1] == 0xaa) {
        for (unsigned i = 0; i < BLOCK_PARTS_MAX; i++) {
            const uint8_t *e = sector + MBR_ENTRIES + 16 * i;
            uint32_t start = le32(e + 8), count = le32(e + 12);
            const char *text = type_text(e[4]);

            // a FAT volume with no partition table has text here, which gives entries that
            // lie outside the device
            if (!e[4] || !count || (e[0] & 0x7f) || start >= dev->sectors || count > dev->sectors - start)
                continue;
            dev->parts[i].start = start;
            dev->parts[i].sectors = count;
            dev->parts[i].type = e[4];
            if (text)
                kprintf("%s: %u MB, %s\n", dev->parts[i].name, (unsigned)(count / 2048), text);
            else
                kprintf("%s: %u MB, type %02x\n", dev->parts[i].name, (unsigned)(count / 2048), e[4]);
        }
    }
    kfree(sector);
}

static int any_mounted(const struct blockdev *dev)
{
    if (dev->mounted)
        return 1;
    for (unsigned i = 0; dev->parts && i < BLOCK_PARTS_MAX; i++) {
        if (dev->parts[i].mounted)
            return 1;
    }
    return 0;
}

void blockdev_changed(struct blockdev *dev, uint32_t sectors)
{
    unsigned lost = bcache_drop(dev);

    if (lost)
        kprintf_alert("%s: removed with %u sectors not yet written, which are lost\n", dev->name, lost);
    dev->sectors = sectors;
    dev->generation++;
    read_partitions(dev);
}

int blockdev_rescan(struct blockdev *dev)
{
    int err;

    if (!dev->parts)
        return -EINVAL;
    if (any_mounted(dev))
        return -EBUSY;
    err = bcache_sync(dev);
    bcache_drop(dev);
    // files open on the partitions as they were must not go on to write where those were
    dev->generation++;
    read_partitions(dev);
    return err;
}

int blockdev_get(struct blockdev *dev)
{
    struct blockdev *whole = dev->whole ? dev->whole : dev;

    if (!whole->users && whole->ops->start) {
        int err = whole->ops->start(whole);

        if (err)
            return err;
    }
    whole->users++;
    return 0;
}

void blockdev_put(struct blockdev *dev)
{
    struct blockdev *whole = dev->whole ? dev->whole : dev;

    if (whole->users > 1 || !whole->ops->stop) {
        whole->users--;
        return;
    }
    // counted as in use until this is done, since writing sleeps and another may open it
    bcache_sync(whole);
    if (!--whole->users)
        whole->ops->stop(whole);
}

static int block_open(struct file *f)
{
    struct blockdev *dev = f->data;
    struct opened *o;
    int err;

    f->data = NULL;
    if (!dev->sectors)
        return -ENXIO;
    if ((f->flags & PIMIX_O_ACCMODE) != PIMIX_O_RDONLY) {
        if (dev->readonly)
            return -EROFS;
        // a file system that is mounted would not see what was written under it
        if (dev->mounted || (dev->whole && dev->whole->mounted) || (dev->parts && any_mounted(dev)))
            return -EBUSY;
    }
    err = blockdev_get(dev);
    if (err)
        return err;
    o = kmalloc(sizeof *o);
    if (!o) {
        blockdev_put(dev);
        return -ENOMEM;
    }
    // a mounted file system's view of its device is the one that counts, and is left alone
    if (!dev->mounted)
        bcache_forget(dev);
    o->dev = dev;
    o->generation = dev->generation;
    f->data = o;
    return 0;
}

static struct blockdev *current_device(struct file *f)
{
    struct opened *o = f->data;

    return o && o->generation == o->dev->generation ? o->dev : NULL;
}

static long block_read(struct file *f, void *buf, size_t n)
{
    struct blockdev *dev = current_device(f);
    long got = dev ? bcache_read(dev, f->offset, buf, n) : -EIO;

    if (got > 0)
        f->offset += (uint64_t)got;
    return got;
}

static long block_write(struct file *f, const void *buf, size_t n)
{
    struct blockdev *dev = current_device(f);
    long put = dev ? bcache_write(dev, f->offset, buf, n) : -EIO;

    if (put > 0)
        f->offset += (uint64_t)put;
    return put;
}

static int block_size(struct file *f, uint64_t *size)
{
    struct blockdev *dev = current_device(f);

    if (!dev)
        return -EIO;
    *size = (uint64_t)dev->sectors * SECTOR_SIZE;
    return 0;
}

static int block_ioctl(struct file *f, unsigned long request, void *arg)
{
    struct blockdev *dev = current_device(f);
    int err;

    if (!dev)
        return -EIO;
    switch (request) {
    case PIMIX_BLKGETSIZE64:
        if (!user_writable(arg, sizeof(uint64_t)))
            return -EFAULT;
        *(uint64_t *)arg = (uint64_t)dev->sectors * SECTOR_SIZE;
        return 0;
    case PIMIX_BLKSSZGET:
        if (!user_writable(arg, sizeof(int)))
            return -EFAULT;
        *(int *)arg = SECTOR_SIZE;
        return 0;
    case PIMIX_BLKGETSTART:
        if (!user_writable(arg, sizeof(uint32_t)))
            return -EFAULT;
        *(uint32_t *)arg = dev->start;
        return 0;
    case PIMIX_BLKRRPART:
        // the device must be found as it now is before the table is read from it
        err = bcache_sync(dev);
        if (!err)
            err = blockdev_rescan(dev);
        if (!err)
            ((struct opened *)f->data)->generation = dev->generation;
        return err;
    case PIMIX_BLKFLSBUF:
        err = bcache_sync(dev);
        if (!dev->mounted && !(dev->parts && any_mounted(dev)))
            bcache_drop(dev);
        return err;
    default:
        return -ENOTTY;
    }
}

static void block_close(struct file *f)
{
    struct blockdev *dev = current_device(f);

    // what a program such as mkfs wrote is on the device by the time it has ended
    if (dev && (f->flags & PIMIX_O_ACCMODE) != PIMIX_O_RDONLY)
        bcache_sync(dev);
    if (f->data) {
        blockdev_put(((struct opened *)f->data)->dev);
        kfree(f->data);
    }
}

static const struct file_ops block_ops = {
    .open = block_open,
    .read = block_read,
    .write = block_write,
    .ioctl = block_ioctl,
    .close = block_close,
    .size = block_size,
};

int blockdev_register(struct blockdev *dev)
{
    int err = dev_register_block(dev->name, &block_ops, 0660, dev);

    for (unsigned i = 0; !err && dev->parts && i < BLOCK_PARTS_MAX; i++) {
        dev->parts[i].whole = dev;
        err = dev_register_block(dev->parts[i].name, &block_ops, 0660, &dev->parts[i]);
    }
    return err;
}

struct blockdev *blockdev_of(struct vnode *v)
{
    return S_ISBLK(v->mode) ? dev_data(v, &block_ops) : NULL;
}
