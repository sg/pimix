#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "sys.h"

int mkdirat(int dirfd, const char *path, mode_t mode)
{
    return (int)__result(__sys_mkdirat(dirfd, path, mode));
}

int mkdir(const char *path, mode_t mode)
{
    return mkdirat(AT_FDCWD, path, mode);
}

int unlinkat(int dirfd, const char *path, int flags)
{
    return (int)__result(__sys_unlinkat(dirfd, path, flags));
}

int rmdir(const char *path)
{
    return unlinkat(AT_FDCWD, path, AT_REMOVEDIR);
}

int unlink(const char *path)
{
    return unlinkat(AT_FDCWD, path, 0);
}

int renameat(int from_fd, const char *from, int to_fd, const char *to)
{
    return (int)__result(__sys_renameat(from_fd, from, to_fd, to));
}

int rename(const char *from, const char *to)
{
    return renameat(AT_FDCWD, from, AT_FDCWD, to);
}

int linkat(int target_fd, const char *target, int dirfd, const char *path, int flags)
{
    return (int)__result(__sys_linkat(target_fd, target, dirfd, path, flags));
}

int link(const char *target, const char *path)
{
    return linkat(AT_FDCWD, target, AT_FDCWD, path, 0);
}

int symlinkat(const char *target, int dirfd, const char *path)
{
    return (int)__result(__sys_symlinkat(target, dirfd, path));
}

int symlink(const char *target, const char *path)
{
    return symlinkat(target, AT_FDCWD, path);
}

ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t n)
{
    return (ssize_t)__result(__sys_readlinkat(dirfd, path, buf, n));
}

ssize_t readlink(const char *path, char *buf, size_t n)
{
    return readlinkat(AT_FDCWD, path, buf, n);
}

int chdir(const char *path)
{
    return (int)__result(__sys_chdir(path));
}

int fchdir(int fd)
{
    return (int)__result(__sys_fchdir(fd));
}

// With no buffer given, one of the right size is allocated, as most C libraries do.
char *getcwd(char *buf, size_t size)
{
    char *mine = NULL;

    if (!buf) {
        size = PATH_MAX;
        buf = mine = malloc(size);
        if (!buf)
            return NULL;
    }
    if (__result(__sys_getcwd(buf, size)) < 0) {
        free(mine);
        return NULL;
    }
    if (mine) {
        char *fitted = realloc(mine, strlen(mine) + 1);

        return fitted ? fitted : mine;
    }
    return buf;
}

int remove(const char *path)
{
    long r = __sys_unlinkat(AT_FDCWD, path, 0);

    if (r == -EISDIR)
        r = __sys_unlinkat(AT_FDCWD, path, AT_REMOVEDIR);
    return (int)__result(r);
}

DIR *fdopendir(int fd)
{
    struct stat st;

    if (fstat(fd, &st) < 0)
        return NULL;
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return NULL;
    }

    DIR *dir = malloc(sizeof *dir);
    if (dir) {
        dir->fd = fd;
        dir->offset = dir->count = 0;
    }
    return dir;
}

DIR *opendir(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (fd < 0)
        return NULL;

    DIR *dir = fdopendir(fd);
    if (!dir)
        close(fd);
    return dir;
}

// The kernel reports the type of an entry as the type bits of its mode.
static unsigned char entry_type(unsigned type)
{
    switch (type) {
    case PIMIX_DT_FIFO: return DT_FIFO;
    case PIMIX_DT_CHR: return DT_CHR;
    case PIMIX_DT_DIR: return DT_DIR;
    case PIMIX_DT_BLK: return DT_BLK;
    case PIMIX_DT_REG: return DT_REG;
    case PIMIX_DT_LNK: return DT_LNK;
    default: return DT_UNKNOWN;
    }
}

struct dirent *readdir(DIR *dir)
{
    if (dir->offset >= dir->count) {
        long got = __result(__sys_getdents(dir->fd, dir->buf, sizeof dir->buf));

        if (got <= 0)
            return NULL;
        dir->offset = 0;
        dir->count = (size_t)got;
    }

    const struct pimix_dirent *raw = (const struct pimix_dirent *)(dir->buf + dir->offset);
    dir->offset += raw->reclen;
    dir->dirent.d_ino = raw->ino;
    dir->dirent.d_type = entry_type(raw->type);
    strcpy(dir->dirent.d_name, raw->name);
    return &dir->dirent;
}

void rewinddir(DIR *dir)
{
    lseek(dir->fd, 0, SEEK_SET);
    dir->offset = dir->count = 0;
}

int closedir(DIR *dir)
{
    int fd = dir->fd;

    free(dir);
    return close(fd);
}

int dirfd(DIR *dir)
{
    return dir->fd;
}

// Each component is looked at in turn, so that the result has no link, "." or ".." left in it.
char *realpath(const char *path, char *resolved)
{
    char *out = resolved ? resolved : malloc(PATH_MAX);
    char *work = malloc(2 * PATH_MAX), *target = work ? work + PATH_MAX : NULL;
    size_t len = 0;
    int links = 0, failed = 1;

    if (!out || !work)
        goto done;
    if (!path || !*path) {
        errno = path ? ENOENT : EINVAL;
        goto done;
    }
    if (strlen(path) >= PATH_MAX) {
        errno = ENAMETOOLONG;
        goto done;
    }
    strcpy(work, path);
    if (work[0] != '/') {
        if (!getcwd(out, PATH_MAX))
            goto done;
        len = strlen(out);
        if (len == 1)
            len = 0;
    }

    for (char *p = work; *p;) {
        while (*p == '/')
            p++;
        char *name = p;
        while (*p && *p != '/')
            p++;
        size_t n = (size_t)(p - name);

        if (n == 0 || (n == 1 && name[0] == '.'))
            continue;
        if (n == 2 && name[0] == '.' && name[1] == '.') {
            while (len > 0 && out[--len] != '/')
                ;
            continue;
        }
        if (len + 1 + n >= PATH_MAX) {
            errno = ENAMETOOLONG;
            goto done;
        }
        out[len] = '/';
        memcpy(out + len + 1, name, n);
        out[len + 1 + n] = 0;

        ssize_t got = readlink(out, target, PATH_MAX - 1);
        if (got < 0) {
            // not a link: it has to exist, and to be a directory if more of the path follows
            struct stat st;

            if (errno != EINVAL || stat(out, &st) < 0)
                goto done;
            if (*p && !S_ISDIR(st.st_mode)) {
                errno = ENOTDIR;
                goto done;
            }
            len += 1 + n;
            continue;
        }
        if (++links > 8) {
            errno = ELOOP;
            goto done;
        }
        // the rest of the path goes after the link's target, and the walk starts on that
        size_t rest = strlen(p);
        if ((size_t)got + rest >= PATH_MAX) {
            errno = ENAMETOOLONG;
            goto done;
        }
        memmove(work + got, p, rest + 1);
        memcpy(work, target, (size_t)got);
        p = work;
        if (target[0] == '/')
            len = 0;
    }
    if (len == 0)
        out[len++] = '/';
    out[len] = 0;
    failed = 0;

done:
    free(work);
    if (failed && !resolved)
        free(out);
    return failed ? NULL : out;
}
