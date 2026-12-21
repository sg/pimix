#ifndef PIMIX_CORE_PROGRAM_H
#define PIMIX_CORE_PROGRAM_H

#include <stddef.h>
#include <stdint.h>

#include "fs/vfs.h"

// Program files that had to be read into memory to be run, which is every one that is not in
// flash. One copy serves every process that runs the program, and is kept for a while after
// the last has ended so that the next run need not read the file again.

struct program {
    uint8_t *bytes;
    size_t size;
    // which file it is, and what the file said of itself when it was read
    uint32_t dev, ino;
    int64_t mtime, ctime;
    // processes running in it
    unsigned users;
    // counts up with each run, for choosing which of those not in use to give up
    uint32_t last;
    // can still be found for a new run: the file has not changed since
    uint8_t listed;
};

void program_init(void);
// Gives the file's bytes in memory, to be put when no longer run from. May sleep.
int program_get(struct vnode *v, struct program **out);
void program_put(struct program *p);
// The same for a file that turned out not to be worth keeping.
void program_discard(struct program *p);
// How much is held of programs that no process is running, all of it given up when memory
// runs short.
size_t program_idle_bytes(void);

#endif
