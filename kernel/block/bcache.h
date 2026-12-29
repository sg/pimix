#ifndef PIMIX_BLOCK_BCACHE_H
#define PIMIX_BLOCK_BCACHE_H

#include <stdint.h>

#include "block/block.h"
#include "board.h"

// What has been read from block devices and what is waiting to be written to them, kept in
// the pool in pieces of 4 KB (eight sectors), each of which knows which of its sectors it holds
// and which have changed. A file system's blocks of 1, 2 or 4 KB and a raw device's single
// sectors are all parts of such a piece.

#define BCACHE_PIECE_SECTORS 8u
#define BCACHE_PIECES        BOARD_CACHE_PIECES

// Asks for the device's own contents to be read; without it the caller must fill every byte.
#define BUF_READ 1
// For buf_dirty: the sectors hold a file system's own records and not a file's contents.
#define BUF_META 1
// With BUF_META: they are not to be written to the device, nor given up, until bcache_release(), since
// a journal must have them first. Whoever holds sectors sees to it that most pieces hold none.
#define BUF_HELD 2
// With BUF_META: sectors that are waiting to be written as contents go on being that. A new part of a
// directory is made as contents, so that it is on the device before the records that lead to it.
#define BUF_KEEP 4

struct bpiece;

// One use of some sectors in the cache, which stay in memory at data until buf_put().
struct buf {
    struct bpiece *piece;
    uint8_t *data;
    uint8_t mask;
};

int bcache_init(void);
// count sectors from sector, which must not reach across a multiple of eight. May sleep.
int buf_get(struct blockdev *dev, uint32_t sector, unsigned count, int flags, struct buf *b);
// To be called after changing the data, which is written to the device some seconds later.
void buf_dirty(struct buf *b, int flags);
void buf_put(struct buf *b);
// Whether buf_set_checked() has been called for these sectors since they were read, so that a
// checksum need not be worked out at every use.
int buf_checked(const struct buf *b);
void buf_set_checked(struct buf *b);
// Writes what is waiting for one device, or for all of them if dev is NULL: first files'
// contents and then file systems' records, each from the lowest sector upwards. Returns the
// first error.
int bcache_sync(struct blockdev *dev);
// The first half of that alone: files' contents.
int bcache_sync_contents(struct blockdev *dev);
// The number of pieces with sectors marked BUF_HELD, for one device or for all of them if dev is NULL.
unsigned bcache_held(const struct blockdev *dev);
// Finds the first `count` sectors marked BUF_HELD that begin at a multiple of count and not before
// *sector, which is set to where they are; 0 if there are none.
int bcache_next_held(struct blockdev *dev, uint32_t *sector, unsigned count, struct buf *b);
// Lets the sectors marked BUF_HELD be written from now on.
void bcache_release(struct blockdev *dev);
// Forgets them instead, so that what was last written is read again.
void bcache_discard_held(struct blockdev *dev);
// Forgets everything held for a device, written or not, and returns the number of sectors
// that were still to be written.
unsigned bcache_drop(struct blockdev *dev);
// Forgets what has been read from a device and not changed, so that it is read again: a
// device and its partitions are held as separate things, and each new use of one must see
// what an earlier use of another wrote.
void bcache_forget(struct blockdev *dev);
// Starts the task that every few seconds calls `first` and then writes what is waiting.
void bcache_start(void (*first)(void));

// Copies through the cache at any byte offset, for raw access to a device.
long bcache_read(struct blockdev *dev, uint64_t offset, void *buf, size_t n);
long bcache_write(struct blockdev *dev, uint64_t offset, const void *buf, size_t n);

#endif
