#ifndef PIMIX_FS_JOURNAL_DISK_H
#define PIMIX_FS_JOURNAL_DISK_H

#include <stdint.h>

// A journal is a file of blocks used in a circle. Its first block says where the oldest transaction
// begins and what its number is. A transaction is any number of descriptor blocks, each followed by
// the blocks it says the places of, and of revoke blocks, which list blocks that older transactions
// have and that must not be written; and then a commit block, without which none of it counts.
// Every number is big-endian.

#define JOURNAL_MAGIC 0xc03b3998u

enum { DESCRIPTOR = 1, COMMIT, SUPER_V1, SUPER_V2, REVOKE };

#define LOG_INCOMPAT_REVOKE  0x01u
#define LOG_INCOMPAT_64BIT   0x02u
#define LOG_INCOMPAT_CSUM_V2 0x08u
#define LOG_INCOMPAT_CSUM_V3 0x10u
#define LOG_INCOMPAT_KNOWN   (LOG_INCOMPAT_REVOKE | LOG_INCOMPAT_64BIT | LOG_INCOMPAT_CSUM_V2 | LOG_INCOMPAT_CSUM_V3)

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
#define SUPER_USERS       64
#define SUPER_CSUM_TYPE   80
#define SUPER_CHECKSUM    252
#define CSUM_CRC32C       4

#define HEADER_SIZE 12u
#define COMMIT_SIZE 64u
#define COMMIT_CSUM 16u
#define COMMIT_TIME 48u

// of a block that a descriptor lists: it began with JOURNAL_MAGIC, which was put aside
#define TAG_ESCAPED   1u
#define TAG_SAME_UUID 2u
#define TAG_LAST      8u

static inline uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline void put32(uint8_t *p, uint32_t n)
{
    p[0] = (uint8_t)(n >> 24);
    p[1] = (uint8_t)(n >> 16);
    p[2] = (uint8_t)(n >> 8);
    p[3] = (uint8_t)n;
}

#endif
