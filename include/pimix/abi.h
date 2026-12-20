#ifndef PIMIX_ABI_H
#define PIMIX_ABI_H

#include <stdint.h>

// The structures that pass between programs and the kernel, laid out without reference to any
// C library's headers so that the kernel and the library can be built apart.

struct pimix_timespec {
    int64_t sec;
    int32_t nsec;
    int32_t unused;
};

struct pimix_stat {
    uint32_t dev;
    uint32_t ino;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
    uint32_t blksize;
    uint64_t size;
    uint64_t blocks;
    struct pimix_timespec atime;
    struct pimix_timespec mtime;
    struct pimix_timespec ctime;
};

// getdents() fills its buffer with these, each reclen bytes long and a multiple of 4.
struct pimix_dirent {
    uint32_t ino;
    uint16_t reclen;
    uint8_t type;
    char name[];
};

#define PIMIX_PATH_MAX   1024
#define PIMIX_NAME_MAX   255

// The values below are the ones picolibc's headers give the same names without the prefix,
// which the C library checks when it is built, so that it can pass them through unchanged.
#define PIMIX_O_ACCMODE   0x0003
#define PIMIX_O_RDONLY    0x0000
#define PIMIX_O_WRONLY    0x0001
#define PIMIX_O_RDWR      0x0002
#define PIMIX_O_APPEND    0x0400
#define PIMIX_O_CREAT     0x0040
#define PIMIX_O_TRUNC     0x0200
#define PIMIX_O_EXCL      0x0800
#define PIMIX_O_NONBLOCK  0x4000
#define PIMIX_O_NOCTTY    0x8000
#define PIMIX_O_CLOEXEC   0x40000
#define PIMIX_O_NOFOLLOW  0x100000
#define PIMIX_O_DIRECTORY 0x200000

#define PIMIX_F_DUPFD     0
#define PIMIX_F_GETFD     1
#define PIMIX_F_SETFD     2
#define PIMIX_F_GETFL     3
#define PIMIX_F_SETFL     4
#define PIMIX_F_DUPFD_CLOEXEC 14
#define PIMIX_FD_CLOEXEC  1

// The type of a directory entry, which is the type bits of its mode shifted right by 12.
#define PIMIX_DT_FIFO     1
#define PIMIX_DT_CHR      2
#define PIMIX_DT_DIR      4
#define PIMIX_DT_BLK      6
#define PIMIX_DT_REG      8
#define PIMIX_DT_LNK      10

#define PIMIX_CLOCK_REALTIME  1
#define PIMIX_CLOCK_MONOTONIC 4

// stat() with this flag describes a symbolic link itself and not the file it points to.
#define PIMIX_STAT_NOFOLLOW 1

// What spawn() does to the new process's open files before the program starts, in order.
#define PIMIX_SPAWN_CLOSE 1
#define PIMIX_SPAWN_DUP2  2
#define PIMIX_SPAWN_OPEN  3

struct pimix_spawn_action {
    uint32_t op;
    int32_t fd;
    // for DUP2: the descriptor to make a copy of fd at
    int32_t newfd;
    // for OPEN: the file to open as fd
    const char *path;
    uint32_t oflag;
    uint32_t mode;
};

#define PIMIX_SPAWN_ACTIONS_MAX 16

#endif
