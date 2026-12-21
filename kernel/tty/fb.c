#include "tty/fb.h"

#include <errno.h>
#include <string.h>

#include "core/pmem.h"
#include "core/sched.h"
#include "core/uaccess.h"
#include "drivers/lcd.h"
#include "fs/dev.h"
#include "pimix/abi.h"
#include "tty/vt.h"

// The panel's own memory cannot be read back at any speed, so what programs write is kept
// here as well, for as long as any of them has the device open. Opening it takes the screen
// from the terminals, which get it back, redrawn, when the last program closes it.

#define ROW_BYTES (LCD_WIDTH * sizeof(uint16_t))
#define ALL_BYTES (ROW_BYTES * LCD_HEIGHT)

static uint16_t *kept;
static unsigned opens;
// taking the screen and giving it back both sleep, and a second program must not open or
// close the device in the middle of either
static struct mutex lock = MUTEX_INIT(lock);

static int fb_open(struct file *f)
{
    int err = 0;

    (void)f;
    mutex_lock(&lock);
    if (!opens) {
        kept = pmem_alloc(ALL_BYTES);
        if (!kept) {
            err = -ENOMEM;
        } else {
            memset(kept, 0, ALL_BYTES);
            err = vt_pictures(1);
            if (err) {
                pmem_free(kept);
                kept = NULL;
            }
        }
    }
    if (!err)
        opens++;
    mutex_unlock(&lock);
    return err;
}

static void fb_close(struct file *f)
{
    (void)f;
    mutex_lock(&lock);
    if (!--opens) {
        vt_pictures(0);
        pmem_free(kept);
        kept = NULL;
    }
    mutex_unlock(&lock);
}

static int fb_size(struct file *f, uint64_t *size)
{
    (void)f;
    *size = ALL_BYTES;
    return 0;
}

static long fb_read(struct file *f, void *buf, size_t n)
{
    if (f->offset >= ALL_BYTES)
        return 0;
    if (n > ALL_BYTES - f->offset)
        n = (size_t)(ALL_BYTES - f->offset);
    memcpy(buf, (const uint8_t *)kept + f->offset, n);
    f->offset += n;
    return (long)n;
}

static long fb_write(struct file *f, const void *buf, size_t n)
{
    if (f->offset >= ALL_BYTES)
        return n ? -ENOSPC : 0;
    if (n > ALL_BYTES - f->offset)
        n = (size_t)(ALL_BYTES - f->offset);
    if (!n)
        return 0;
    memcpy((uint8_t *)kept + f->offset, buf, n);

    // the rows that were touched are drawn whole, which also covers a pixel written a byte
    // at a time
    unsigned first = (unsigned)(f->offset / ROW_BYTES), last = (unsigned)((f->offset + n - 1) / ROW_BYTES);

    vt_draw_rows(first, last - first + 1, kept + first * LCD_WIDTH);
    f->offset += n;
    return (long)n;
}

static int fb_ioctl(struct file *f, unsigned long request, void *arg)
{
    struct pimix_fb_info *info = arg;

    (void)f;
    if (request != PIMIX_FBGETINFO)
        return -ENOTTY;
    if (!user_writable(arg, sizeof *info))
        return -EFAULT;
    info->width = LCD_WIDTH;
    info->height = LCD_HEIGHT;
    info->bits_per_pixel = 16;
    info->row_bytes = ROW_BYTES;
    return 0;
}

static const struct file_ops fb_ops = {
    .open = fb_open,
    .close = fb_close,
    .read = fb_read,
    .write = fb_write,
    .ioctl = fb_ioctl,
    .size = fb_size,
};

int fb_init(void)
{
    return dev_register("fb0", &fb_ops, 0660, NULL);
}
