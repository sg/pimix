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
// how many pieces are written together at most, which a card does far sooner than one after another
#define RUN_MAX       (BCACHE_PIECES >= 64 ? 16u : 4u)
// how many of the pieces used longest ago are kept free of files' contents that are still to be written
#define AHEAD         (BCACHE_PIECES / 4)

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
    // the value of `changes` when the piece came to have something to write
    uint32_t since;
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
// counts the times a piece came to have something to write
static uint32_t changes;
// how many tasks are going through the pieces to write them, and whether one is to begin
static unsigned writers;
static uint8_t room_wanted;
static struct waitq flush_wait = WAITQ_INIT(flush_wait);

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

enum what { CONTENTS, RECORDS, ANYTHING };

// Those of a piece's changed sectors that are of the kind asked for and may be written.
static uint8_t writable(const struct bpiece *p, enum what what)
{
    uint8_t mask = p->dirty & (uint8_t)~p->held;

    return what == CONTENTS ? mask & (uint8_t)~p->meta : what == RECORDS ? mask & p->meta : mask;
}

static int write_parts(struct blockdev *dev, const struct bpiece *first, uint32_t sector,
                       const struct block_part *parts, unsigned n)
{
    // the medium may have gone since the write before this, and another may be there by now
    return first->dev == dev ? blockdev_write_parts(dev, sector, parts, n) : -ENXIO;
}

// Writes the sectors in the masks of n pieces that lie one after another on a device.
static int write_masks(struct blockdev *dev, struct bpiece *const *run, const uint8_t *masks, unsigned n)
{
    struct block_part parts[RUN_MAX];
    uint32_t sector = 0, next = 0;
    unsigned count = 0;
    int err = 0;

    for (unsigned i = 0; !err && i < n; i++) {
        uint8_t mask = masks[i];
        unsigned from, to;

        while (!err && next_run(mask, &from, &to)) {
            uint32_t at = run[i]->index * BCACHE_PIECE_SECTORS + from;

            mask &= (uint8_t)~run_mask(from, to);
            if (count && at != next) {
                err = write_parts(dev, run[0], sector, parts, count);
                count = 0;
            }
            if (!count)
                sector = at;
            parts[count++] = (struct block_part){ run[i]->data + from * SECTOR_SIZE, to - from };
            next = at + to - from;
        }
    }
    return err || !count ? err : write_parts(dev, run[0], sector, parts, count);
}

// What could not be written is given up, and not tried again every few seconds for ever.
static void write_failed(struct blockdev *dev, const struct bpiece *p, uint8_t mask, int records, int err)
{
    static uint32_t shown;
    unsigned from, to;

    dev->lost_writes++;
    if (records)
        dev->lost_records++;
    if (dev->sectors && next_run(mask, &from, &to))
        kprintf_failure(&shown, "%s: sectors from %u could not be written (error %d) and are lost\n", dev->name,
                        (unsigned)(p->index * BCACHE_PIECE_SECTORS + from), -err);
}

// Writes a pinned piece's changed sectors of a kind, and with them the files' contents, or the records if
// those are asked for, that follow them on the device without a gap.
static int write_run(struct bpiece *p, enum what what)
{
    struct blockdev *dev = p->dev;
    struct bpiece *run[RUN_MAX];
    uint8_t masks[RUN_MAX], records[RUN_MAX];
    enum what more = what == RECORDS ? RECORDS : CONTENTS;
    unsigned n = 0;
    int err;

    while (p->busy)
        wait();
    if (!dev || p->dev != dev || !writable(p, what))
        return 0;
    do {
        run[n] = p;
        masks[n] = writable(p, n ? more : what);
        records[n] = p->meta & masks[n];
        p->busy = 1;
        // cleared before the write, so that a change made while the device is busy with this one
        // is written again
        p->dirty &= (uint8_t)~masks[n];
        p->meta &= (uint8_t)~masks[n];
        if (!(masks[n++] & (1u << (BCACHE_PIECE_SECTORS - 1))))
            break;
        p = find(dev, p->index + 1);
    } while (n < RUN_MAX && p && !p->busy && (writable(p, more) & 1));

    err = write_masks(dev, run, masks, n);
    if (err && n == 1) {
        write_failed(dev, run[0], masks[0], records[0], err);
    } else if (err) {
        // one at a time, only those that really cannot be written are lost
        err = 0;
        for (unsigned i = 0; i < n; i++) {
            int alone = write_masks(dev, &run[i], &masks[i], 1);

            if (alone) {
                write_failed(dev, run[i], masks[i], records[i], alone);
                err = alone;
            }
        }
    }
    for (unsigned i = 0; i < n; i++)
        run[i]->busy = 0;
    waitq_wake_all(&changed);
    return err;
}

// The piece used longest ago, among the first AHEAD of them, that has files' contents to write.
static struct bpiece *oldest_contents(void)
{
    struct list *at = lru.next;

    for (unsigned i = 0; i < AHEAD && at != &lru; i++, at = at->next) {
        struct bpiece *p = list_entry(at, struct bpiece, lru);

        if (p->dev && !p->busy && writable(p, CONTENTS))
            return p;
    }
    return NULL;
}

// Has the flushing task write what will soon be in the way, so that whoever needs a piece seldom has to
// wait for the device.
static void want_room(void)
{
    if (started && !writers && !room_wanted && oldest_contents()) {
        room_wanted = 1;
        waitq_wake_all(&flush_wait);
    }
}

// Gives the pinned piece for a place on a device, making room for it if it is not there.
static int piece_for(struct blockdev *dev, uint32_t index, struct bpiece **out)
{
    for (;;) {
        struct bpiece *p = find(dev, index);
        struct list *at;

        if (!p) {
            want_room();
            for (at = lru.next; at != &lru; at = at->next) {
                p = list_entry(at, struct bpiece, lru);
                if (!p->pins && !p->busy && !p->held)
                    break;
            }
            // Two tasks that wrote the same file's contents at once would take turns at them, and a card is
            // slow at what is not in order.
            if (at == &lru || (p->dirty && writers)) {
                wait();
                continue;
            }
            if (p->dirty) {
                // the write sleeps, after which the search has to be made again
                p->pins++;
                write_run(p, ANYTHING);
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
    uint8_t before;

    // nothing is kept for a medium that has gone
    if (!p->dev)
        return;
    before = writable(p, CONTENTS);
    if (!p->dirty)
        p->since = ++changes;
    p->dirty |= b->mask;
    if (flags & BUF_META) {
        p->meta |= flags & BUF_KEEP ? b->mask & (uint8_t)~before : b->mask;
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

// One pass over the pieces from the lowest sector upwards, writing the changed sectors of a kind.
// Pieces that change after it has begun are left, as it might otherwise go on for as long as a file is
// being written.
static int sync_pass(struct blockdev *dev, enum what what)
{
    const struct blockdev *last_dev = NULL;
    uint32_t last_index = 0, begun = changes;
    int first_err = 0, any = 0;

    writers++;
    for (;;) {
        struct bpiece *next = NULL;

        for (unsigned i = 0; i < BCACHE_PIECES; i++) {
            struct bpiece *p = &pieces[i];

            if (!belongs(p, dev) || !writable(p, what) || (int32_t)(p->since - begun) > 0)
                continue;
            // in the order of the devices' addresses and then of the sectors, taking up
            // after the piece written last
            if (any && (p->dev < last_dev || (p->dev == last_dev && p->index <= last_index)))
                continue;
            if (!next || p->dev < next->dev || (p->dev == next->dev && p->index < next->index))
                next = p;
        }
        if (!next)
            break;
        last_dev = next->dev;
        last_index = next->index;
        any = 1;
        next->pins++;
        int err = write_run(next, what);
        unpin(next);
        if (err && !first_err)
            first_err = err;
    }
    writers--;
    waitq_wake_all(&changed);
    return first_err;
}

// A write that another task had begun counts as waiting until it is done.
static void wait_for_writes(const struct blockdev *dev)
{
    for (unsigned i = 0; i < BCACHE_PIECES; i++) {
        while (belongs(&pieces[i], dev) && pieces[i].busy)
            wait();
    }
}

int bcache_sync_contents(struct blockdev *dev)
{
    int err = sync_pass(dev, CONTENTS);

    wait_for_writes(dev);
    return err;
}

int bcache_sync(struct blockdev *dev)
{
    int err = bcache_sync_contents(dev);
    int err2 = sync_pass(dev, RECORDS);

    wait_for_writes(dev);
    return err ? err : err2;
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

// Goes on until the tick `end` at most, since a file may be written for as long as one likes.
static void make_room(uint32_t end)
{
    struct bpiece *p;

    writers++;
    while ((int32_t)(end - sched_ticks()) > 0 && (p = oldest_contents()) != NULL) {
        p->pins++;
        write_run(p, CONTENTS);
        unpin(p);
    }
    writers--;
    waitq_wake_all(&changed);
}

static void flusher(void *arg)
{
    uint32_t next = sched_ticks() + FLUSH_SECONDS * HZ;

    (void)arg;
    preempt_disable();
    for (;;) {
        uint32_t state = irq_save();
        int32_t left = (int32_t)(next - sched_ticks());

        if (!room_wanted && left > 0)
            waitq_sleep(&flush_wait, (uint32_t)left);
        irq_restore(state);
        if (room_wanted) {
            make_room(next);
            room_wanted = 0;
        }
        if ((int32_t)(next - sched_ticks()) > 0)
            continue;
        if (before_flush)
            before_flush();
        bcache_sync(NULL);
        next = sched_ticks() + FLUSH_SECONDS * HZ;
    }
}

void bcache_start(void (*first)(void))
{
    before_flush = first;
    // at the priority of programs, since it waits for a busy card by giving way only to its equals
    if (!started && kthread_create("bflush", flusher, NULL, PRIO_USER, KSTACK_SIZE))
        started = 1;
}
