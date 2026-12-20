#include <sys/types.h>
#include <unistd.h>

#include "sys.h"

uid_t getuid(void)
{
    return (uid_t)__sys_getuid();
}

uid_t geteuid(void)
{
    return (uid_t)__sys_geteuid();
}

gid_t getgid(void)
{
    return (gid_t)__sys_getgid();
}

gid_t getegid(void)
{
    return (gid_t)__sys_getegid();
}

int setuid(uid_t uid)
{
    return (int)__result(__sys_setuid(uid));
}

int setgid(gid_t gid)
{
    return (int)__result(__sys_setgid(gid));
}

// A terminal is the only kind of character device that programs ask this about before there
// is a terminal layer to ask.
int isatty(int fd)
{
    struct pimix_stat st;

    if (__result(__sys_fstat(fd, &st)) < 0)
        return 0;
    if ((st.mode & 0170000) != 0020000) {
        errno = ENOTTY;
        return 0;
    }
    return 1;
}
