#ifndef PIMIX_FS_PIPE_H
#define PIMIX_FS_PIPE_H

#include "fs/vfs.h"

// What write() promises to deliver in one piece, not mixed with what other writers send.
#define PIPE_ATOMIC 512

// Makes a pipe: ends[0] is the file to read from, ends[1] the file to write to.
int pipe_create(struct file *ends[2]);

#endif
