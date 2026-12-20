#ifndef PIMIX_CORE_UACCESS_H
#define PIMIX_CORE_UACCESS_H

#include <stddef.h>

// Checks made on every address a program hands to the kernel, which would otherwise read or
// write on the program's behalf where the program itself may not.

// Whether programs may read, or read and write, all n bytes at p.
int user_readable(const void *p, size_t n);
int user_writable(const void *p, size_t n);
// The length of the string at s, -EFAULT if it runs out of memory programs may read, or
// -ENAMETOOLONG if it is longer than max.
long user_strnlen(const char *s, size_t max);

#endif
