#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include "sys.h"

int uname(struct utsname *name)
{
    return (int)__result(__sys_uname((struct pimix_utsname *)name));
}

int gethostname(char *name, size_t len)
{
    struct utsname u;

    if (uname(&u) < 0)
        return -1;
    if (strlen(u.nodename) >= len) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(name, u.nodename);
    return 0;
}

int sethostname(const char *name, size_t len)
{
    return (int)__result(__sys_sethostname(name, len));
}

int reboot(int how)
{
    return (int)__result(__sys_reboot(how));
}

int mount(const char *source, const char *target, const char *type, unsigned long flags, const void *data)
{
    return (int)__result(__sys_mount(source, target, type, flags, data));
}

int umount(const char *target)
{
    return (int)__result(__sys_umount(target));
}

int statfs(const char *path, struct statfs *st)
{
    struct pimix_statfs s;

    if (__result(__sys_statfs(path, &s)) < 0)
        return -1;
    memset(st, 0, sizeof *st);
    st->f_bsize = s.bsize;
    st->f_flags = s.flags;
    st->f_blocks = s.blocks;
    st->f_bfree = s.bfree;
    st->f_bavail = s.bavail;
    st->f_files = s.files;
    st->f_ffree = s.ffree;
    st->f_namelen = s.namemax;
    memcpy(st->f_fstypename, s.type, sizeof s.type);
    return 0;
}

// Tries names until one is free; the kernel's refusal to make a directory that exists is what
// keeps two callers from getting the same one.
char *mkdtemp(char *template)
{
    static const char letters[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    size_t len = strlen(template);
    struct timespec now;

    if (len < 6 || strcmp(template + len - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return NULL;
    }
    clock_gettime(CLOCK_MONOTONIC, &now);
    unsigned seed = (unsigned)now.tv_nsec ^ (unsigned)now.tv_sec ^ ((unsigned)getpid() << 16);

    for (int tries = 0; tries < 100; tries++) {
        for (int i = 0; i < 6; i++) {
            seed = seed * 1103515245 + 12345;
            template[len - 6 + i] = letters[(seed >> 16) % (sizeof letters - 1)];
        }
        if (mkdir(template, 0700) == 0)
            return template;
        if (errno != EEXIST)
            return NULL;
    }
    return NULL;
}

// A terminal's name is that of the entry in /dev for the same device.
int ttyname_r(int fd, char *name, size_t size)
{
    struct stat want, st;
    struct dirent *entry;
    int found = ENOENT;

    if (!isatty(fd))
        return errno;
    if (fstat(fd, &want) < 0)
        return errno;

    DIR *dir = opendir("/dev");
    if (!dir)
        return errno;
    while (found == ENOENT && (entry = readdir(dir)) != NULL) {
        char path[5 + sizeof entry->d_name];

        snprintf(path, sizeof path, "/dev/%s", entry->d_name);
        if (stat(path, &st) < 0 || !S_ISCHR(st.st_mode) || st.st_rdev != want.st_rdev)
            continue;
        if (strlen(path) >= size) {
            found = ERANGE;
        } else {
            strcpy(name, path);
            found = 0;
        }
    }
    closedir(dir);
    return found;
}

char *ttyname(int fd)
{
    static char name[32];
    int err = ttyname_r(fd, name, sizeof name);

    if (err) {
        errno = err;
        return NULL;
    }
    return name;
}
