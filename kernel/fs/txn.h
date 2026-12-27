#ifndef PIMIX_FS_TXN_H
#define PIMIX_FS_TXN_H

#include <stdint.h>

#include "block/block.h"

// The journal of an ext3 or ext4 file system that is being written. Every record that is changed is
// marked BUF_HELD in the block cache, which makes it part of the one transaction there is, and none
// of them reaches its place on the device before the whole transaction is in the journal. After a
// loss of power journal_replay() then finds either all of a transaction or none of it.
//
// Nothing here takes a lock: the file system calls it holding the one it has.

struct txn;

struct txn_setup {
    struct blockdev *dev;
    uint32_t block_size;
    // how many blocks the journal's file has, and where on the device block n of it is
    uint32_t blocks;
    int (*place)(void *fs, uint32_t n, uint32_t *block);
    void *fs;
    // whether the file system has checksums, and numbers of 64 bits
    int checksums;
    int bits64;
};

// Reads what the journal says of itself, writing nothing. Returns -ENOTSUP for one that has features
// not known here and -EINVAL for one that cannot be right.
int txn_new(const struct txn_setup *setup, struct txn **out);
void txn_free(struct txn *t);
// Marks the journal as in use.
int txn_start(struct txn *t);
// Has all records written to their places and marks the journal as empty. Nothing may be held.
int txn_finish(struct txn *t);

// Whether what is held should be committed before an operation begins, or goes on with its next step.
// What one step may add to a transaction that is not full is TXN_STEP blocks freed and revoked.
int txn_full(const struct txn *t);
#define TXN_STEP 16u
int txn_empty(const struct txn *t);
// Writes files' contents, then the records held to the journal, and lets those be written to their
// places. After an error the journal is not to be used any more.
int txn_commit(struct txn *t);
// For every few seconds while nothing changes: leaves the journal with nothing to write back.
int txn_idle(struct txn *t);
// Has the next mount know that something was wrong, and ends the writing.
void txn_abort(struct txn *t);

// Notes that blocks were freed. They must not be used for anything new until the transaction is
// committed, since without it they are still what they were.
void txn_freed(struct txn *t, uint32_t first, uint32_t count);
uint32_t txn_freed_count(const struct txn *t);
// The block after the run of such blocks that `block` is in, or 0 if it is in none.
uint32_t txn_freed_past(const struct txn *t, uint32_t block);
// Notes that a block that held records does so no more, so that a copy of it in the journal is not
// written over what the block is used for next.
void txn_revoke(struct txn *t, uint32_t block);

#endif
