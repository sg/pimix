// The kernel's numbers for these are passed straight through by the library, which is only
// right for as long as picolibc's headers give the same ones.

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>

#include <pimix/abi.h>

#define SAME(name) _Static_assert(name == PIMIX_##name, #name " differs between picolibc and the kernel")

SAME(O_ACCMODE);
SAME(O_RDONLY);
SAME(O_WRONLY);
SAME(O_RDWR);
SAME(O_APPEND);
SAME(O_CREAT);
SAME(O_TRUNC);
SAME(O_EXCL);
SAME(O_NONBLOCK);
SAME(O_NOCTTY);
SAME(O_CLOEXEC);
SAME(O_NOFOLLOW);
SAME(O_DIRECTORY);
SAME(F_DUPFD);
SAME(F_GETFD);
SAME(F_SETFD);
SAME(F_GETFL);
SAME(F_SETFL);
SAME(F_DUPFD_CLOEXEC);
SAME(FD_CLOEXEC);
SAME(CLOCK_REALTIME);
SAME(CLOCK_MONOTONIC);
SAME(PATH_MAX);
SAME(NAME_MAX);

_Static_assert(SEEK_SET == 0 && SEEK_CUR == 1 && SEEK_END == 2, "lseek() is passed these as they are");
_Static_assert(F_OK == 0 && X_OK == 1 && W_OK == 2 && R_OK == 4, "access() is passed these as they are");
_Static_assert(sizeof(((DIR *)0)->buf) >= sizeof(struct pimix_dirent) + NAME_MAX + 1 + 3,
               "a directory entry with the longest name must fit the buffer readdir() reads into");
