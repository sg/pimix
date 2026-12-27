#include "fs/journal.h"

#include <errno.h>
#include <string.h>

#include "core/crc.h"

// A journal is a file of blocks used in a circle. Its first block says where the oldest transaction
// begins and what its number is. A transaction is any number of descriptor blocks, each followed by
// the blocks it says the places of, and of revoke blocks, which list blocks that older transactions
// have and that must not be written; and then a commit block, without which none of it counts.
// Every number is big-endian.

#define MAGIC 0xc03b3998u

enum { DESCRIPTOR = 1, COMMIT, SUPER_V1, SUPER_V2, REVOKE };

#define INCOMPAT_REVOKE  0x01u
#define INCOMPAT_64BIT   0x02u
#define INCOMPAT_CSUM_V2 0x08u
#define INCOMPAT_CSUM_V3 0x10u
#define INCOMPAT_KNOWN   (INCOMPAT_REVOKE | INCOMPAT_64BIT | INCOMPAT_CSUM_V2 | INCOMPAT_CSUM_V3)

// where things are in the journal's first block
#define SUPER_SIZE        1024u
#define SUPER_BLOCK_SIZE  12
#define SUPER_MAXLEN      16
#define SUPER_FIRST       20
#define SUPER_SEQUENCE    24
#define SUPER_START       28
#define SUPER_ERRNO       32
#define SUPER_INCOMPAT    40
#define SUPER_RO_COMPAT   44
#define SUPER_UUID        48
#define SUPER_CSUM_TYPE   80
#define SUPER_CHECKSUM    252
#define CSUM_CRC32C       4

#define HEADER_SIZE 12u
#define COMMIT_SIZE 64u
#define COMMIT_CSUM 16u

// of a block that a descriptor lists: it began with MAGIC, which was put aside
#define TAG_ESCAPED   1u
#define TAG_SAME_UUID 2u
#define TAG_LAST      8u

// A block, and the last transaction that revoked it.
struct revoked {
    uint32_t block;
    uint32_t sequence;
};

struct journal {
    const struct journal_io *io;
    struct journal_result *result;
    // a descriptor or revoke block, and one of the blocks a descriptor lists
    uint8_t *head, *data;
    uint32_t incompat;
    uint32_t seed;
    uint32_t first, end, start;
    // the first transaction, and the one after the last that is whole
    uint32_t sequence, sequence_end;
    int csum;
    struct revoked *revoked;
    uint32_t revoked_count, revoked_room;
};

enum { SCAN, REVOKES, REPLAY };

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t n)
{
    p[0] = (uint8_t)(n >> 24);
    p[1] = (uint8_t)(n >> 16);
    p[2] = (uint8_t)(n >> 8);
    p[3] = (uint8_t)n;
}

// Transactions are numbered in a circle, too.
static int before(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) < 0;
}

static uint32_t next(const struct journal *j, uint32_t at)
{
    return at + 1 >= j->end ? j->first : at + 1;
}

// Whether a block agrees with the checksum in the four bytes at `at`, which count as zeros.
static int checks(uint32_t seed, const uint8_t *block, uint32_t size, uint32_t at)
{
    static const uint8_t zeros[4];
    uint32_t crc = crc32c(seed, block, at);

    crc = crc32c(crc, zeros, sizeof zeros);
    return crc32c(crc, block + at + 4, size - at - 4) == get32(block + at);
}

// The same for a commit block, which holds nothing after its first bytes: those of its sectors that
// were not written before the power went are taken for the zeros they were to be.
static int commit_checks(const struct journal *j, const uint8_t *block)
{
    static const uint8_t zeros[64];
    uint32_t crc = crc32c(j->seed, block, COMMIT_CSUM);

    crc = crc32c(crc, zeros, 4);
    crc = crc32c(crc, block + COMMIT_CSUM + 4, COMMIT_SIZE - COMMIT_CSUM - 4);
    for (uint32_t done = COMMIT_SIZE; done < j->io->block_size; done += sizeof zeros)
        crc = crc32c(crc, zeros, sizeof zeros);
    return crc == get32(block + COMMIT_CSUM);
}

// The place of a block among those revoked, or where it would go.
static uint32_t revoked_at(const struct journal *j, uint32_t block)
{
    uint32_t from = 0, to = j->revoked_count;

    while (from < to) {
        uint32_t middle = (from + to) / 2;

        if (j->revoked[middle].block < block)
            from = middle + 1;
        else
            to = middle;
    }
    return from;
}

static int revoke(struct journal *j, uint32_t block, uint32_t sequence)
{
    uint32_t at = revoked_at(j, block);

    // transactions are gone through in order, so this one is the last so far
    if (at < j->revoked_count && j->revoked[at].block == block) {
        j->revoked[at].sequence = sequence;
        return 0;
    }
    if (j->revoked_count == j->revoked_room) {
        uint32_t room = j->revoked_room ? j->revoked_room * 2 : 64;
        struct revoked *more = j->io->alloc(room * sizeof *more);

        if (!more)
            return -ENOMEM;
        if (j->revoked_count)
            memcpy(more, j->revoked, j->revoked_count * sizeof *more);
        if (j->revoked)
            j->io->release(j->revoked);
        j->revoked = more;
        j->revoked_room = room;
    }
    memmove(&j->revoked[at + 1], &j->revoked[at], (j->revoked_count - at) * sizeof *j->revoked);
    j->revoked[at] = (struct revoked){ block, sequence };
    j->revoked_count++;
    return 0;
}

static int revoke_block(struct journal *j, uint32_t sequence)
{
    uint32_t used = get32(j->head + HEADER_SIZE), size = (j->incompat & INCOMPAT_64BIT) ? 8 : 4;
    uint32_t room = j->io->block_size - (j->csum ? 4 : 0);

    if (used > room) {
        j->result->damaged = 1;
        used = room;
    }
    for (uint32_t at = HEADER_SIZE + 4; at + size <= used; at += size) {
        // a block with more than 32 bits is none of this file system's
        int err = size == 8 && get32(j->head + at) ? 0 : revoke(j, get32(j->head + at + size - 4), sequence);

        if (err)
            return err;
    }
    return 0;
}

// Goes through the blocks that the descriptor in j->head lists, which begin after *at, and writes
// them to their places if asked to. *at is left at the last of them.
static int descriptor(struct journal *j, uint32_t sequence, uint32_t *at, uint32_t *steps, int write)
{
    uint32_t room = j->io->block_size - (j->csum ? 4 : 0), size, flags, offset = HEADER_SIZE;

    if (j->incompat & INCOMPAT_CSUM_V3)
        size = 16;
    else
        size = 8 + ((j->incompat & INCOMPAT_CSUM_V2) ? 2 : 0) + ((j->incompat & INCOMPAT_64BIT) ? 4 : 0);
    do {
        const uint8_t *tag = j->head + offset;
        uint32_t block, high = 0, sum, revoked;
        uint8_t number[4];
        int err;

        if (offset + size > room)
            break;
        block = get32(tag);
        if (j->incompat & INCOMPAT_CSUM_V3) {
            flags = get32(tag + 4);
            high = get32(tag + 8);
        } else {
            flags = tag[6] << 8 | tag[7];
            if (j->incompat & INCOMPAT_64BIT)
                high = get32(tag + 8);
        }
        offset += size + ((flags & TAG_SAME_UUID) ? 0 : 16);
        *at = next(j, *at);
        ++*steps;
        if (!write)
            continue;

        revoked = revoked_at(j, block);
        if (revoked < j->revoked_count && j->revoked[revoked].block == block &&
            !before(j->revoked[revoked].sequence, sequence))
            continue;
        // block 0 is a place only where the superblock is inside it
        if (high || block >= j->io->blocks_count || (!block && j->io->block_size == SUPER_SIZE)) {
            j->result->damaged = 1;
            continue;
        }
        err = j->io->read_log(j->io->fs, *at, j->data);
        if (err)
            return err;
        if (j->csum) {
            put32(number, sequence);
            sum = crc32c(crc32c(j->seed, number, sizeof number), j->data, j->io->block_size);
            if ((j->incompat & INCOMPAT_CSUM_V3) ? sum != get32(tag + 12)
                                                 : (sum & 0xffff) != (uint32_t)(tag[4] << 8 | tag[5])) {
                j->result->damaged = 1;
                continue;
            }
        }
        if (flags & TAG_ESCAPED)
            put32(j->data, MAGIC);
        err = j->io->write(j->io->fs, block, j->data);
        if (err)
            return err;
        j->result->blocks++;
    } while (!(flags & TAG_LAST));
    return 0;
}

// Goes through the journal from its start: first to find where it ends, then for what it revokes,
// and then to write back the rest.
static int pass(struct journal *j, int what)
{
    uint32_t at = j->start, sequence = j->sequence, steps = 0;

    while (what == SCAN || sequence != j->sequence_end) {
        uint32_t kind;
        int err = j->io->read_log(j->io->fs, at, j->head), sound = 1;

        if (err)
            return err;
        // whatever else is here is left from the last time round
        if (get32(j->head) != MAGIC || get32(j->head + 8) != sequence)
            break;
        kind = get32(j->head + 4);
        if (j->csum && kind == COMMIT)
            sound = commit_checks(j, j->head);
        else if (j->csum && (kind == DESCRIPTOR || kind == REVOKE))
            sound = checks(j->seed, j->head, j->io->block_size, j->io->block_size - 4);
        if (!sound) {
            // This is most often the last transaction, cut off, but it may be damage in the middle.
            j->result->damaged = 1;
            break;
        }
        if (kind == DESCRIPTOR)
            err = descriptor(j, sequence, &at, &steps, what == REPLAY);
        else if (kind == REVOKE)
            err = what == REVOKES ? revoke_block(j, sequence) : 0;
        else if (kind == COMMIT)
            sequence++;
        else
            break;
        if (err)
            return err;
        at = next(j, at);
        // a journal that has no end has gone round
        if (++steps > j->end - j->first)
            break;
    }
    if (what == SCAN) {
        j->sequence_end = sequence;
        j->result->transactions = sequence - j->sequence;
    }
    return 0;
}

// Reads the journal's first block and finds out from it how the journal is to be read.
static int begin(struct journal *j)
{
    const struct journal_io *io = j->io;
    uint32_t kind;
    int err = io->read_log(io->fs, 0, j->head);

    if (err)
        return err;
    kind = get32(j->head + 4);
    if (get32(j->head) != MAGIC || (kind != SUPER_V1 && kind != SUPER_V2) ||
        get32(j->head + SUPER_BLOCK_SIZE) != io->block_size)
        return -EINVAL;
    if (kind == SUPER_V2)
        j->incompat = get32(j->head + SUPER_INCOMPAT);
    j->csum = (j->incompat & (INCOMPAT_CSUM_V2 | INCOMPAT_CSUM_V3)) != 0;
    // a wrong checksum is damage, whatever features the block seems to have
    if (j->csum && j->head[SUPER_CSUM_TYPE] == CSUM_CRC32C && !checks(~0u, j->head, SUPER_SIZE, SUPER_CHECKSUM))
        return -EINVAL;
    if ((j->incompat & ~INCOMPAT_KNOWN) || (kind == SUPER_V2 && get32(j->head + SUPER_RO_COMPAT)) ||
        (j->csum && j->head[SUPER_CSUM_TYPE] != CSUM_CRC32C))
        return -ENOTSUP;
    // blocks have their checksums in one way or the other
    if ((j->incompat & INCOMPAT_CSUM_V2) && (j->incompat & INCOMPAT_CSUM_V3))
        return -EINVAL;
    j->seed = crc32c(~0u, j->head + SUPER_UUID, 16);
    j->first = get32(j->head + SUPER_FIRST);
    j->sequence = get32(j->head + SUPER_SEQUENCE);
    j->start = get32(j->head + SUPER_START);
    j->end = get32(j->head + SUPER_MAXLEN);
    if (!j->first || j->first >= j->end || (j->start && (j->start < j->first || j->start >= j->end)))
        return -EINVAL;
    return 0;
}

static int replay(struct journal *j)
{
    const struct journal_io *io = j->io;
    int err = begin(j);

    if (err)
        return err;
    if (get32(j->head + SUPER_ERRNO))
        j->result->damaged = 1;

    if (j->start) {
        for (int what = SCAN; what <= REPLAY; what++) {
            err = pass(j, what);
            if (err)
                return err;
        }
        // all in its place before the journal that has it is given up
        err = io->flush(io->fs);
        if (err)
            return err;
        err = io->read_log(io->fs, 0, j->head);
        if (err)
            return err;
        // a number is left out, so that nothing now in the journal can be taken for what comes next
        put32(j->head + SUPER_SEQUENCE, j->sequence_end + 1);
    }
    put32(j->head + SUPER_START, 0);
    put32(j->head + SUPER_ERRNO, 0);
    if (j->csum) {
        put32(j->head + SUPER_CHECKSUM, 0);
        put32(j->head + SUPER_CHECKSUM, crc32c(~0u, j->head, SUPER_SIZE));
    }
    err = io->write_log(io->fs, 0, j->head);
    return err ? err : io->flush(io->fs);
}

int journal_replay(const struct journal_io *io, struct journal_result *result)
{
    struct journal j = { .io = io, .result = result };
    int err = -ENOMEM;

    *result = (struct journal_result){ 0 };
    j.head = io->alloc(io->block_size);
    j.data = j.head ? io->alloc(io->block_size) : NULL;
    if (j.data)
        err = replay(&j);
    if (j.revoked)
        io->release(j.revoked);
    if (j.data)
        io->release(j.data);
    if (j.head)
        io->release(j.head);
    return err;
}

int journal_check(const struct journal_io *io, uint32_t blocks)
{
    struct journal j = { .io = io };
    int err;

    j.head = io->alloc(io->block_size);
    if (!j.head)
        return -ENOMEM;
    err = begin(&j);
    if (!err && j.end > blocks)
        err = -EINVAL;
    io->release(j.head);
    return err;
}
