#include "tty/fb.h"

#include <errno.h>
#include <string.h>

#include "board.h"
#include "core/kmem.h"
#include "core/pmem.h"
#include "core/sched.h"
#include "core/uaccess.h"
#include "drivers/lcd.h"
#include "drivers/ram0.h"
#include "fs/dev.h"
#include "pimix/abi.h"
#include "tty/vt.h"

// The panel's own memory cannot be read back at any speed, so what programs write is kept
// here as well, for as long as any of them has the device open: in the pool on a board where that
// is large, and otherwise in the mainboard's PSRAM. Opening it takes the screen
// from the terminals, which get it back, redrawn, when the last program closes it.

#define ROW_BYTES (LCD_WIDTH * sizeof(uint16_t))
#define ALL_BYTES (ROW_BYTES * LCD_HEIGHT)

static unsigned opens;
// taking the screen and giving it back both sleep, and a second program must not open or
// close the device in the middle of either
static struct mutex lock = MUTEX_INIT(lock);

#if BOARD_PSRAM

static uint16_t *kept;

static int picture_start(void)
{
    kept = pmem_alloc(ALL_BYTES);
    if (!kept)
        return -ENOMEM;
    memset(kept, 0, ALL_BYTES);
    return 0;
}

static void picture_stop(void)
{
    pmem_free(kept);
    kept = NULL;
}

static int picture_read(size_t at, void *buf, size_t n)
{
    memcpy(buf, (const uint8_t *)kept + at, n);
    return 0;
}

static int picture_write(size_t at, const void *buf, size_t n)
{
    memcpy((uint8_t *)kept + at, buf, n);

    // the rows that were touched are drawn whole, which also covers a pixel written a byte
    // at a time
    unsigned first = (unsigned)(at / ROW_BYTES), last = (unsigned)((at + n - 1) / ROW_BYTES);

    vt_draw_rows(first, last - first + 1, kept + first * LCD_WIDTH);
    return 0;
}

#else

// Rows pass through memory this many at a time: more would take the kernel's heap, and fewer
// would wake the task that draws more often.
#define PASS       4u
#define PASS_BYTES (PASS * ROW_BYTES)

_Static_assert(RAM0_PICTURE + ALL_BYTES <= BOARD_RAM0_SYSTEM, "there is no room for the picture");

static uint16_t *pass;
// the pass is one for all, and drawing it sleeps
static struct mutex passing = MUTEX_INIT(passing);

static void picture_stop(void)
{
    ram0_release();
    kfree(pass);
    pass = NULL;
}

static int picture_start(void)
{
    int err;

    pass = kzalloc(PASS_BYTES);
    if (!pass)
        return -ENOMEM;
    err = ram0_hold();
    if (err) {
        kfree(pass);
        pass = NULL;
        return err;
    }
    for (size_t at = 0; !err && at < ALL_BYTES; at += PASS_BYTES) {
        err = ram0_store(RAM0_PICTURE + at, pass, PASS_BYTES);
        sched_yield();
    }
    if (err)
        picture_stop();
    return err;
}

static int picture_move(size_t at, uint8_t *to, const uint8_t *from, size_t n)
{
    int err = 0;

    mutex_lock(&passing);
    while (n && !err) {
        size_t row = at / ROW_BYTES, within = at % ROW_BYTES;
        size_t part = PASS_BYTES - within < n ? PASS_BYTES - within : n;
        size_t bytes = (within + part + ROW_BYTES - 1) / ROW_BYTES * ROW_BYTES;

        // rows that are written whole need not be read first
        if (to || within || part != bytes)
            err = ram0_load(RAM0_PICTURE + row * ROW_BYTES, pass, bytes);
        if (!err && to) {
            memcpy(to, (const uint8_t *)pass + within, part);
            to += part;
            sched_yield();
        } else if (!err) {
            memcpy((uint8_t *)pass + within, from, part);
            from += part;
            err = ram0_store(RAM0_PICTURE + row * ROW_BYTES, pass, bytes);
            vt_draw_rows((unsigned)row, (unsigned)(bytes / ROW_BYTES), pass);
        }
        at += part;
        n -= part;
    }
    mutex_unlock(&passing);
    return err;
}

static int picture_read(size_t at, void *buf, size_t n)
{
    return picture_move(at, buf, NULL, n);
}

static int picture_write(size_t at, const void *buf, size_t n)
{
    return picture_move(at, NULL, buf, n);
}

#endif

static int fb_open(struct file *f)
{
    int err = 0;

    (void)f;
    mutex_lock(&lock);
    if (!opens) {
        err = picture_start();
        if (!err) {
            err = vt_pictures(1);
            if (err)
                picture_stop();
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
        picture_stop();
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

    int err = picture_read((size_t)f->offset, buf, n);

    if (err)
        return err;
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

    int err = picture_write((size_t)f->offset, buf, n);

    if (err)
        return err;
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
