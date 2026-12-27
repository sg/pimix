#include "fs/txn.h"

#include <errno.h>
#include <string.h>

#include "block/bcache.h"
#include "core/crc.h"
#include "core/kmem.h"
#include "core/ktime.h"
#include "core/pmem.h"
#include "fs/journal.h"
#include "fs/journal_disk.h"

// The journal is emptied all at once and not transaction by transaction: when all records are in
// their places, none of what it holds is needed. That is done as soon as a commit leaves less room
// than the largest transaction may take, and before that when a replay would become slow.

// pieces of the block cache that one file system holds, and that all hold, before a commit is due
#define HELD_MAX     48u
#define HELD_ALL_MAX 64u
#define FREED_MAX    128u
#define REVOKED_MAX  200u
// what is gathered to be written in one go
#define STAGE_SIZE   (64u * 1024)
#define REPLAY_MAX   (1024u * 1024)

struct run {
    uint32_t first;
    uint32_t count;
};

struct txn {
    struct txn_setup is;
    uint32_t generation;
    // the device's count of lost records when the journal was started
    uint32_t lost_before;
    uint8_t started, aborted, overrun;
    // the journal's blocks, the one to be written next, and how many before it hold something
    uint32_t first, end, head, used;
    // the number of the transaction that is running
    uint32_t sequence;
    uint32_t seed;
    uint32_t tag_size;
    // blocks one after the other on the device from stage_at, not yet written
    uint32_t stage_at, stage_count;
    uint32_t freed_runs, freed_count;
    struct run freed[FREED_MAX];
    uint32_t revoked_count;
    uint32_t revoked[REVOKED_MAX];
    // the start of the journal's first block, and a descriptor or revoke block being made
    uint8_t super[SUPER_SIZE];
    uint8_t *head_block;
    uint8_t *stage;
};

static int put_blocks(struct txn *t, uint32_t block, uint32_t count, const void *from)
{
    uint32_t per = t->is.block_size / SECTOR_SIZE;

    return blockdev_write(t->is.dev, block * per, count * per, from);
}

static int super_put(struct txn *t)
{
    uint32_t block;
    int err = t->is.place(t->is.fs, 0, &block);

    if (t->is.checksums) {
        put32(t->super + SUPER_CHECKSUM, 0);
        put32(t->super + SUPER_CHECKSUM, crc32c(~0u, t->super, SUPER_SIZE));
    }
    return err ? err : blockdev_write(t->is.dev, block * (t->is.block_size / SECTOR_SIZE), SUPER_SIZE / SECTOR_SIZE, t->super);
}

// For journal_check(), which reads one block and writes nothing.
static int read_log(void *arg, uint32_t n, void *to)
{
    struct txn *t = arg;
    uint32_t block, per = t->is.block_size / SECTOR_SIZE;
    int err = t->is.place(t->is.fs, n, &block);

    return err ? err : blockdev_read(t->is.dev, block * per, per, to);
}

int txn_new(const struct txn_setup *setup, struct txn **out)
{
    struct txn *t = pmem_alloc(sizeof *t + setup->block_size + STAGE_SIZE);
    struct journal_io io = { .fs = t, .block_size = setup->block_size, .read_log = read_log, .alloc = kmalloc, .release = kfree };
    uint32_t incompat;
    int err;

    if (!t)
        return -ENOMEM;
    memset(t, 0, sizeof *t);
    t->is = *setup;
    t->head_block = (uint8_t *)(t + 1);
    t->stage = t->head_block + setup->block_size;
    err = journal_check(&io, setup->blocks);
    if (!err)
        err = read_log(t, 0, t->head_block);
    if (err) {
        pmem_free(t);
        return err;
    }
    memcpy(t->super, t->head_block, SUPER_SIZE);
    t->first = get32(t->super + SUPER_FIRST);
    t->end = get32(t->super + SUPER_MAXLEN);
    // the first kind of journal has no room to say that blocks are revoked; the size is the least
    // that Linux takes, and has room for the largest transaction
    if (get32(t->super + 4) != SUPER_V2 || t->end - t->first < 1023) {
        pmem_free(t);
        return -ENOTSUP;
    }
    incompat = LOG_INCOMPAT_REVOKE | (setup->bits64 ? LOG_INCOMPAT_64BIT : 0) | (setup->checksums ? LOG_INCOMPAT_CSUM_V3 : 0);
    put32(t->super + SUPER_INCOMPAT, incompat);
    t->super[SUPER_CSUM_TYPE] = setup->checksums ? CSUM_CRC32C : 0;
    if (!setup->checksums)
        put32(t->super + SUPER_CHECKSUM, 0);
    t->tag_size = setup->checksums ? 16 : setup->bits64 ? 12 : 8;
    t->seed = crc32c(~0u, t->super + SUPER_UUID, 16);
    // one is left out, as the last transaction may have been cut off with this number
    t->sequence = get32(t->super + SUPER_SEQUENCE) + 1;
    *out = t;
    return 0;
}

void txn_free(struct txn *t)
{
    pmem_free(t);
}

// Marks the journal as empty from where it is now on.
static int empty(struct txn *t, uint32_t start)
{
    put32(t->super + SUPER_SEQUENCE, t->sequence);
    put32(t->super + SUPER_START, start);
    put32(t->super + SUPER_ERRNO, 0);
    t->used = 0;
    return super_put(t);
}

int txn_start(struct txn *t)
{
    t->generation = t->is.dev->generation;
    t->lost_before = t->is.dev->lost_records;
    t->head = t->first;
    t->started = 1;
    return empty(t, t->head);
}

static int sound(const struct txn *t)
{
    // A card that was taken out may have been written elsewhere since. A record that did not get to its
    // place is still in the journal, but what the device gives for it now is old.
    return !t->aborted && !t->overrun && t->generation == t->is.dev->generation && t->lost_before == t->is.dev->lost_records;
}

static int checkpoint(struct txn *t, uint32_t start)
{
    // an error here may be of a file's contents, which the journal has nothing to do with
    bcache_sync(t->is.dev);
    if (!sound(t))
        return -EIO;
    return empty(t, start);
}

int txn_finish(struct txn *t)
{
    return sound(t) ? checkpoint(t, 0) : -EIO;
}

int txn_idle(struct txn *t)
{
    return !sound(t) ? -EIO : t->used ? checkpoint(t, t->head) : 0;
}

void txn_abort(struct txn *t)
{
    if (t->aborted)
        return;
    t->aborted = 1;
    // not to another card than the one the journal is on
    if (t->started && t->generation == t->is.dev->generation) {
        put32(t->super + SUPER_ERRNO, (uint32_t)-EIO);
        super_put(t);
    }
}

int txn_empty(const struct txn *t)
{
    return !t->revoked_count && !t->freed_runs && !bcache_held(t->is.dev);
}

int txn_full(const struct txn *t)
{
    unsigned held = bcache_held(t->is.dev);

    return held >= HELD_MAX || (held && bcache_held(NULL) >= HELD_ALL_MAX) || t->freed_runs + TXN_STEP > FREED_MAX ||
           t->revoked_count + TXN_STEP > REVOKED_MAX;
}

void txn_freed(struct txn *t, uint32_t first, uint32_t count)
{
    struct run *r = t->freed_runs ? &t->freed[t->freed_runs - 1] : NULL;

    t->freed_count += count;
    if (r && r->first + r->count == first) {
        r->count += count;
    } else if (r && first + count == r->first) {
        r->first = first;
        r->count += count;
    } else if (t->freed_runs < FREED_MAX) {
        t->freed[t->freed_runs++] = (struct run){ first, count };
    } else {
        // no more fit than txn_full() allows for; if they come, nothing at all is given out again
        t->freed[0] = (struct run){ 0, UINT32_MAX };
    }
}

uint32_t txn_freed_count(const struct txn *t)
{
    return t->freed_count;
}

uint32_t txn_freed_past(const struct txn *t, uint32_t block)
{
    for (uint32_t i = 0; i < t->freed_runs; i++) {
        if (block - t->freed[i].first < t->freed[i].count)
            return t->freed[i].first + t->freed[i].count;
    }
    return 0;
}

void txn_revoke(struct txn *t, uint32_t block)
{
    if (t->revoked_count < REVOKED_MAX)
        t->revoked[t->revoked_count++] = block;
    else
        t->overrun = 1;
}

// Writing a transaction.

static int stage_write(struct txn *t)
{
    int err = t->stage_count ? put_blocks(t, t->stage_at, t->stage_count, t->stage) : 0;

    t->stage_count = 0;
    return err;
}

// Gives the place in memory for the journal's next block.
static int next_block(struct txn *t, uint8_t **out)
{
    uint32_t block;
    int err = t->is.place(t->is.fs, t->head, &block);

    if (!err && t->stage_count && (block != t->stage_at + t->stage_count || (t->stage_count + 1) * t->is.block_size > STAGE_SIZE))
        err = stage_write(t);
    if (err)
        return err;
    if (!t->stage_count)
        t->stage_at = block;
    *out = t->stage + t->stage_count++ * t->is.block_size;
    t->head = t->head + 1 >= t->end ? t->first : t->head + 1;
    t->used++;
    return 0;
}

static void head_begin(struct txn *t, uint8_t *block, uint32_t kind)
{
    memset(block, 0, t->is.block_size);
    put32(block, JOURNAL_MAGIC);
    put32(block + 4, kind);
    put32(block + 8, t->sequence);
}

// Puts the block that was made in head_block into the journal.
static int head_put(struct txn *t)
{
    uint32_t end = t->is.block_size - 4;
    uint8_t *to;
    int err = next_block(t, &to);

    if (err)
        return err;
    if (t->is.checksums)
        put32(t->head_block + end, crc32c(t->seed, t->head_block, t->is.block_size));
    memcpy(to, t->head_block, t->is.block_size);
    return 0;
}

static int put_revoked(struct txn *t)
{
    uint32_t size = t->is.bits64 ? 8 : 4, room = t->is.block_size - (t->is.checksums ? 4 : 0);

    for (uint32_t done = 0; done < t->revoked_count;) {
        uint32_t at = HEADER_SIZE + 4;
        int err;

        head_begin(t, t->head_block, REVOKE);
        for (; done < t->revoked_count && at + size <= room; at += size)
            put32(t->head_block + at + size - 4, t->revoked[done++]);
        put32(t->head_block + HEADER_SIZE, at);
        err = head_put(t);
        if (err)
            return err;
    }
    return 0;
}

static uint32_t block_sum(const struct txn *t, const uint8_t *data, int escaped)
{
    static const uint8_t zeros[4];
    uint8_t number[4];
    uint32_t crc;

    put32(number, t->sequence);
    crc = crc32c(t->seed, number, sizeof number);
    crc = crc32c(crc, escaped ? zeros : data, 4);
    return crc32c(crc, data + 4, t->is.block_size - 4);
}

// Puts a descriptor and the blocks it lists into the journal, from the first held at or after
// *sector on; *sector is moved past them, and *more says whether there were any.
static int put_held(struct txn *t, uint32_t *sector, int *more)
{
    uint32_t per = t->is.block_size / SECTOR_SIZE, room = t->is.block_size - (t->is.checksums ? 4 : 0);
    uint32_t at = HEADER_SIZE, from = *sector, count = 0;
    uint8_t *tag = NULL, *to;
    struct buf b;
    int err;

    head_begin(t, t->head_block, DESCRIPTOR);
    // the first has the journal's identifier after it
    while (at + t->tag_size + (count ? 0 : 16) <= room && bcache_next_held(t->is.dev, sector, per, &b)) {
        int escaped = get32(b.data) == JOURNAL_MAGIC;
        uint32_t flags = (escaped ? TAG_ESCAPED : 0) | (count ? TAG_SAME_UUID : 0);

        tag = t->head_block + at;
        put32(tag, *sector / per);
        // the flags are 16 bits before the end of these four bytes in one form, and all four in the other
        put32(tag + 4, flags);
        if (t->is.checksums)
            put32(tag + 12, block_sum(t, b.data, escaped));
        buf_put(&b);
        at += t->tag_size;
        if (!count++) {
            memcpy(t->head_block + at, t->super + SUPER_UUID, 16);
            at += 16;
        }
        *sector += per;
    }
    *more = count != 0;
    if (!count)
        return 0;
    put32(tag + 4, get32(tag + 4) | TAG_LAST);
    err = head_put(t);
    for (; !err && count; count--, from += per) {
        if (!bcache_next_held(t->is.dev, &from, per, &b))
            return -EIO;
        err = next_block(t, &to);
        if (!err) {
            memcpy(to, b.data, t->is.block_size);
            if (get32(to) == JOURNAL_MAGIC)
                put32(to, 0);
        }
        buf_put(&b);
    }
    return err;
}

// Writes the block that makes the transaction count. All that it says is in its first sector, which a
// card writes whole or not at all; the rest is on the device before, since Linux does not take a commit
// block of which a part is something else.
static int put_commit(struct txn *t)
{
    uint64_t now = (uint64_t)ktime_seconds();
    uint32_t block;
    uint8_t *to;
    int err = next_block(t, &to);

    if (err)
        return err;
    memset(to, 0, t->is.block_size);
    block = t->stage_at + t->stage_count - 1;
    err = stage_write(t);
    if (err)
        return err;
    head_begin(t, t->head_block, COMMIT);
    put32(t->head_block + COMMIT_TIME, (uint32_t)(now >> 32));
    put32(t->head_block + COMMIT_TIME + 4, (uint32_t)now);
    if (t->is.checksums)
        put32(t->head_block + COMMIT_CSUM, crc32c(t->seed, t->head_block, t->is.block_size));
    return blockdev_write(t->is.dev, block * (t->is.block_size / SECTOR_SIZE), 1, t->head_block);
}

int txn_commit(struct txn *t)
{
    uint32_t sector = 0, room = t->end - t->first;
    int err = 0, more = 1;

    if (!sound(t))
        return -EIO;
    // What could not be written of files' contents is lost, and has been counted as such: the
    // records are no more wrong for it.
    bcache_sync_contents(t->is.dev);
    if (!sound(t))
        return -EIO;
    err = put_revoked(t);
    while (!err && more)
        err = put_held(t, &sector, &more);
    if (!err)
        err = put_commit(t);
    if (err || !sound(t))
        return -EIO;
    t->sequence++;
    t->freed_runs = t->freed_count = t->revoked_count = 0;
    bcache_release(t->is.dev);

    // the largest transaction takes less than half of the smallest journal
    if (t->used > room / 2 || t->used * t->is.block_size > REPLAY_MAX)
        return checkpoint(t, t->head);
    return 0;
}
