#ifndef PIMIX_CORE_SYSCALL_H
#define PIMIX_CORE_SYSCALL_H

#include <stdint.h>

// Where a system call starts in the kernel: in thread mode on the task's kernel stack, with
// the exception frame the svc left on the program's stack.
void syscall_entry(uint32_t *frame);

#endif
