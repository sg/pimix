#include "block/bcache.h"

#include <errno.h>
#include <string.h>

#include "core/arch.h"
#include "core/kprintf.h"
#include "core/list.h"
#include "core/lock.h"
#include "core/pmem.h"
#include "core/sched.h"

#define PIECE_SIZE    (BCACHE_PIECE_SECTORS * SECTOR_SIZE)
#define HASH_SIZE     64u
#define FLUSH_SECONDS 5u

// Code here runs with preemption disabled, as all of the kernel does for a system call, so a
// piece changes under a task only while that task sleeps: in the device's read and write, and
// in wait(). Everything is looked at again after either.
struct bpiece {
    // every piece, the one used longest ago first
    struct list lru;
    struct bpiece *hash_next;
    // NULL for a piece that holds nothing
    struct blockdev *dev;
    // the piece's first sector divided by BCACHE_PIECE_SECTORS
    uint32_t index;
    uint8_t *data;
    uint16_t pins;
    // a bit for each sector: holds what the device holds or newer, newer, and newer in a file
    // system's own records
    uint8_t valid;
    uint8_t dirty;
    uint8_t meta;
    // of the newer ones, those that may not be written yet
    uint8_t held;
    // found by a file system to agree with their checksum
    uint8_t checked;
    // being read or written, which only one task does to a piece at a time
    uint8_t busy;
};

static struct bpiece pieces[BCACHE_PIECES];
static struct list lru;
static struct bpiece *hash[HASH_SIZE];
static struct waitq changed = WAITQ_INIT(changed);
static uint8_t started;
static void (*before_flush)(void);

static unsigned hash_of(const struct blockdev *dev, uint32_t index)
{
    return (unsigned)(((uintptr_t)dev >> 4) * 31u + index) % HASH_SIZE;
}

static struct bpiece *find(const struct blockdev *dev, uint32_t index)
{
    struct bpiece *p = hash[hash_of(dev, index)];

    while (p && !(p->dev == dev && p->index == index))
        p = p->hash_next;
    return p;
}

static void unhash(struct bpiece *p)
{
    struct bpiece **at = &hash[hash_of(p->dev, p->index)];

    while (*at != p)
        at = &(*at)->hash_next;
    *at = p->hash_next;
    p->dev = NULL;
    p->valid = p->dirty = p->meta = p->held = p->checked = 0;
}

// Sleeps until some piece is no longer busy or pinned.
static void wait(void)
{
    uint32_t state = irq_save();

    waitq_sleep(&changed, 0);
    irq_restore(state);
}

static void unpin(struct bpiece *p)
{
    if (--p->pins == 0)
        waitq_wake_all(&changed);
}

// The lowest and one past the highest sector of the first run of set bits in mask.
static int next_run(uint8_t mask, unsigned *from, unsigned *to)
{
    unsigned a = 0, b;

    if (!mask)
        return 0;
    while (!(mask & (1u << a)))
        a++;
    for (b = a; b < BCACHE_PIECE_SECTORS && (mask & (1u << b)); b++)
        ;
    *from = a;
    *to = b;
    return 1;
}

static uint8_t run_mask(unsigned from, unsigned to)
{
    return (uint8_t)(((1u << to) - 1) & ~((1u << from) - 1));
}

// Writes those of a pinned piece's changed sectors that are in mask.
static int write_piece(struct bpiece *p, uint8_t mask)
{
    struct blockdev *dev = p->dev;
    int err = 0;
    unsigned from = 0, to = 0;
    uint8_t records;

    while (p->busy)
        wait();
    if (p->dev != dev)
        return 0;
    mask &= p->dirty & (uint8_t)~p->held;
    p->busy = 1;
    // cleared before the write, so that a change made while the device is busy with this one
    // is written again
    p->dirty &= (uint8_t)~mask;
    records = p->meta & mask;
    p->meta &= (uint8_t)~mask;
    while (!err && next_run(mask, &from, &to)) {
        err = blockdev_write(dev, p->index * BCACHE_PIECE_SECTORS + from, to - from, p->data + from * SECTOR_SIZE);
        mask &= (uint8_t)~run_mask(from, to);
    }
    if (err)
        dev->lost_writes++;
    if (err && records)
        dev->lost_records++;
    // What could not be written is given up, and not tried again every few seconds for ever.
    if (err && dev->sectors) {
        static uint32_t shown;

        kprintf_failure(&shown, "%s: sectors from %u could not be written (error %d) and are lost\n", dev->name,
                        (unsigned)(p->index * BCACHE_PIECE_SECTORS + from), -err);
    }
    p->busy = 0;
    waitq_wake_all(&changed);
    return err;
}

// Gives the pinned piece for a place on a device, making room for it if it is not there.
static int piece_for(struct blockdev *dev, uint32_t index, struct bpiece **out)
{
    for (;;) {
        struct bpiece *p = find(dev, index);
        struct list *at;

        if (!p) {
            for (at = lru.next; at != &lru; at = at->next) {
                p = list_entry(at, struct bpiece, lru);
                if (!p->pins && !p->busy && !p->held)
                    break;
            }
            if (at == &lru) {
                wait();
                continue;
            }
            if (p->dirty) {
                // the write sleeps, after which the search has to be made again
                p->pins++;
                write_piece(p, 0xff);
                unpin(p);
                continue;
            }
            if (p->dev)
                unhash(p);
            p->dev = dev;
            p->index = index;
            p->hash_next = hash[hash_of(dev, index)];
            hash[hash_of(dev, index)] = p;
        }
        p->pins++;
        list_del(&p->lru);
        list_add_tail(&lru, &p->lru);
        *out = p;
        return 0;
    }
}

int buf_get(struct blockdev *dev, uint32_t sector, unsigned count, int flags, struct buf *b)
{
    unsigned first = sector % BCACHE_PIECE_SECTORS, from, to;
    uint8_t mask = run_mask(first, first + count);
    struct bpiece *p;
    int err;

    if (!count || first + count > BCACHE_PIECE_SECTORS)
        return -EINVAL;
    if (sector >= dev->sectors || count > dev->sectors - sector)
        return dev->sectors ? -EINVAL : -ENXIO;
    err = piece_for(dev, sector / BCACHE_PIECE_SECTORS, &p);
    if (err)
        return err;

    for (;;) {
        if (p->dev != dev) {
            // the medium went while this task slept
            unpin(p);
            return -ENXIO;
        }
        if (!(mask & ~p->valid))
            break;
        // another task may be reading the very sectors wanted here
        if (p->busy) {
            wait();
            continue;
        }
        if (!(flags & BUF_READ)) {
            p->valid |= mask;
            break;
        }
        // With something to read anyway, read all of the piece that is not yet held: what is
        // asked for next is most often beside what was asked for last.
        uint32_t base = p->index * BCACHE_PIECE_SECTORS;
        unsigned end = dev->sectors - base < BCACHE_PIECE_SECTORS ? dev->sectors - base : BCACHE_PIECE_SECTORS;
        uint8_t want = (uint8_t)(run_mask(0, end) & ~p->valid);

        p->busy = 1;
        while (!err && next_run(want, &from, &to)) {
            err = blockdev_read(dev, base + from, to - from, p->data + from * SECTOR_SIZE);
            want &= (uint8_t)~run_mask(from, to);
            if (!err && p->dev == dev)
                p->valid |= run_mask(from, to);
        }
        p->busy = 0;
        waitq_wake_all(&changed);
        if (err) {
            unpin(p);
            return err;
        }
    }
    b->piece = p;
    b->data = p->data + first * SECTOR_SIZE;
    b->mask = mask;
    return 0;
}

void buf_dirty(struct buf *b, int flags)
{
    struct bpiece *p = b->piece;

    // nothing is kept for a medium that has gone
    if (!p->dev)
        return;
    p->dirty |= b->mask;
    if (flags & BUF_META) {
        p->meta |= b->mask;
        if (flags & BUF_HELD)
            p->held |= b->mask;
    } else {
        p->meta &= (uint8_t)~b->mask;
        p->checked &= (uint8_t)~b->mask;
    }
}

int buf_checked(const struct buf *b)
{
    return (b->piece->checked & b->mask) == b->mask;
}

void buf_set_checked(struct buf *b)
{
    // a piece whose medium went while the caller slept is empty, and may be given to another
    if (b->piece->dev)
        b->piece->checked |= b->mask;
}

void buf_put(struct buf *b)
{
    unpin(b->piece);
    b->piece = NULL;
}

static int belongs(const struct bpiece *p, const struct blockdev *dev)
{
    return p->dev && (!dev || p->dev == dev || p->dev->whole == dev);
}

// One pass over the pieces from the lowest sector upwards, writing those changed sectors that
// are, or are not, a file system's records.
static int sync_pass(struct blockdev *dev, int meta)
{
    const struct blockdev *last_dev = NULL;
    uint32_t last_index = 0;
    int first_err = 0, any = 0;

    for (;;) {
        struct bpiece *next = NULL;

        for (unsigned i = 0; i < BCACHE_PIECES; i++) {
            struct bpiece *p = &pieces[i];
            uint8_t mask = meta ? p->dirty & p->meta & (uint8_t)~p->held : p->dirty & (uint8_t)~p->meta;

            if (!belongs(p, dev) || !mask)
                continue;
            // in the order of the devices' addresses and then of the sectors, taking up
            // after the piece written last
            if (any && (p->dev < last_dev || (p->dev == last_dev && p->index <= last_index)))
                continue;
            if (!next || p->dev < next->dev || (p->dev == next->dev && p->index < next->index))
                next = p;
        }
        if (!next)
            return first_err;
        last_dev = next->dev;
        last_index = next->index;
        any = 1;
        next->pins++;
        int err = write_piece(next, meta ? next->meta : (uint8_t)~next->meta);
        unpin(next);
        if (err && !first_err)
            first_err = err;
    }
}

// A write that another task had begun counts as waiting until it is done.
static void wait_for_writes(const struct blockdev *dev)
{
    for (unsigned i = 0; i < BCACHE_PIECES; i++) {
        while (belongs(&pieces[i], dev) && pieces[i].busy)
            wait();
    }
}

int bcache_sync(struct blockdev *dev)
{
    int err = sync_pass(dev, 0);
    int err2 = sync_pass(dev, 1);

    wait_for_writes(dev);
    return err ? err : err2;
}

int bcache_sync_contents(struct blockdev *dev)
{
    int err = sync_pass(dev, 0);

    wait_for_writes(dev);
    return err;
}

unsigned bcache_held(const struct blockdev *dev)
{
    unsigned count = 0;

    for (unsigned i = 0; i < BCACHE_PIECES; i++)
        count += pieces[i].held && (!dev || pieces[i].dev == dev);
    return count;
}

int bcache_next_held(struct blockdev *dev, uint32_t *sector, unsigned count, struct buf *b)
{
    uint32_t best = UINT32_MAX;

    for (unsigned i = 0; i < BCACHE_PIECES; i++) {
        const struct bpiece *p = &pieces[i];

        if (!p->held || p->dev != dev)
            continue;
        for (unsigned at = 0; at < BCACHE_PIECE_SECTORS; at += count) {
            uint32_t place = p->index * BCACHE_PIECE_SECTORS + at;

            if ((p->held & run_mask(at, at + count)) && place >= *sector && place < best)
                best = place;
        }
    }
    if (best == UINT32_MAX)
        return 0;
    *sector = best;
    // it is in memory, so this neither sleeps nor fails
    return buf_get(dev, best, count, BUF_READ, b) == 0;
}

void bcache_release(struct blockdev *dev)
{
    for (unsigned i = 0; i < BCACHE_PIECES; i++) {
        if (pieces[i].dev == dev)
            pieces[i].held = 0;
    }
    waitq_wake_all(&changed);
}

void bcache_discard_held(struct blockdev *dev)
{
    for (unsigned i = 0; i < BCACHE_PIECES; i++) {
        struct bpiece *p = &pieces[i];

        if (p->dev != dev)
            continue;
        p->valid &= (uint8_t)~p->held;
        p->dirty &= (uint8_t)~p->held;
        p->meta &= (uint8_t)~p->held;
        p->checked &= (uint8_t)~p->held;
        p->held = 0;
    }
    waitq_wake_all(&changed);
}

unsigned bcache_drop(struct blockdev *dev)
{
    unsigned lost = 0;

    for (unsigned i = 0; i < BCACHE_PIECES; i++) {
        struct bpiece *p = &pieces[i];

        if (!belongs(p, dev))
            continue;
        if (p->dirty)
            p->dev->lost_writes++;
        if (p->dirty & p->meta)
            p->dev->lost_records++;
        for (uint8_t d = p->dirty; d; d &= (uint8_t)(d - 1))
            lost++;
        unhash(p);
    }
    waitq_wake_all(&changed);
    return lost;
}

void bcache_forget(struct blockdev *dev)
{
    for (unsigned i = 0; i < BCACHE_PIECES; i++) {
        struct bpiece *p = &pieces[i];

        if (p->dev == dev && !p->pins && !p->busy && !p->dirty)
            unhash(p);
    }
}

long bcache_read(struct blockdev *dev, uint64_t offset, void *buf, size_t n)
{
    uint64_t size = (uint64_t)dev->sectors * SECTOR_SIZE;
    size_t done = 0;

    if (offset >= size)
        return 0;
    if (n > size - offset)
        n = (size_t)(size - offset);
    while (done < n) {
        unsigned within = (unsigned)(offset % SECTOR_SIZE);
        size_t part = SECTOR_SIZE - within < n - done ? SECTOR_SIZE - within : n - done;
        struct buf b;
        int err = buf_get(dev, (uint32_t)(offset / SECTOR_SIZE), 1, BUF_READ, &b);

        if (err)
            return done ? (long)done : err;
        memcpy((char *)buf + done, b.data + within, part);
        buf_put(&b);
        done += part;
        offset += part;
    }
    return (long)done;
}

long bcache_write(struct blockdev *dev, uint64_t offset, const void *buf, size_t n)
{
    uint64_t size = (uint64_t)dev->sectors * SECTOR_SIZE;
    size_t done = 0;

    if (dev->readonly)
        return -EROFS;
    if (offset >= size)
        return -ENOSPC;
    if (n > size - offset)
        n = (size_t)(size - offset);
    while (done < n) {
        unsigned within = (unsigned)(offset % SECTOR_SIZE);
        size_t part = SECTOR_SIZE - within < n - done ? SECTOR_SIZE - within : n - done;
        struct buf b;
        // a sector that is to be written whole need not be read first
        int err = buf_get(dev, (uint32_t)(offset / SECTOR_SIZE), 1, part == SECTOR_SIZE ? 0 : BUF_READ, &b);

        if (err)
            return done ? (long)done : err;
        memcpy(b.data + within, (const char *)buf + done, part);
        buf_dirty(&b, 0);
        buf_put(&b);
        done += part;
        offset += part;
    }
    return (long)done;
}

int bcache_init(void)
{
    uint8_t *memory = pmem_alloc(BCACHE_PIECES * PIECE_SIZE);

    if (!memory)
        return -ENOMEM;
    list_init(&lru);
    for (unsigned i = 0; i < BCACHE_PIECES; i++) {
        pieces[i].data = memory + i * PIECE_SIZE;
        list_add_tail(&lru, &pieces[i].lru);
    }
    return 0;
}

static void flusher(void *arg)
{
    (void)arg;
    preempt_disable();
    for (;;) {
        ksleep_ms(FLUSH_SECONDS * 1000);
        if (before_flush)
            before_flush();
        bcache_sync(NULL);
    }
}

void bcache_start(void (*first)(void))
{
    before_flush = first;
    if (!started && kthread_create("bflush", flusher, NULL, PRIO_KERNEL, KSTACK_SIZE))
        started = 1;
}
