#ifndef PIMIX_FS_JOURNAL_H
#define PIMIX_FS_JOURNAL_H

#include <stddef.h>
#include <stdint.h>

// The journal of ext3 and ext4: writing back what it holds after a loss of power. The kernel does
// this when it mounts a file system and fsck.ext2 before it checks one, so nothing here depends on
// either.

// What is asked of the caller. Those that return an int give 0 or an error as a negative number.
struct journal_io {
    void *fs;
    uint32_t block_size;
    uint32_t blocks_count;
    // block n of the journal itself, counted from its start
    int (*read_log)(void *fs, uint32_t n, void *buf);
    int (*write_log)(void *fs, uint32_t n, const void *buf);
    int (*write)(void *fs, uint32_t block, const void *buf);
    // returns once all that was written is on the device, and an error if any of it is not
    int (*flush)(void *fs);
    void *(*alloc)(size_t n);
    void (*release)(void *p);
};

struct journal_result {
    uint32_t transactions;
    uint32_t blocks;
    // part of the journal could not be believed, so the file system needs a check
    int damaged;
};

// Writes back every whole transaction and then marks the journal as empty. Returns -EINVAL if
// this is not a journal, and -ENOTSUP if it is of a kind that is not known; nothing has been
// written then.
int journal_replay(const struct journal_io *io, struct journal_result *result);

// Returns 0 if a file of this many blocks is a journal, and otherwise an error as above. It writes
// nothing.
int journal_check(const struct journal_io *io, uint32_t blocks);

#endif
