#ifndef PIMIX_TESTS_HOST_FS_STUBS_H
#define PIMIX_TESTS_HOST_FS_STUBS_H

#include "fs/vfs.h"

// the one process there is, and the one whose files the calls under test act on
extern struct fs_context context;
extern struct fs_context *current_context;
// allocations from the kernel heap that have not been freed
extern long blocks_live;
// the allocation that fails, counted down from here; 0 for none
extern long fail_at;
// what the kernel has logged
extern char logged[1024];

#endif
