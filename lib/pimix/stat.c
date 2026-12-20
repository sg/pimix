#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#include "sys.h"

static void convert(const struct pimix_stat *in, struct stat *out)
{
    out->st_dev = in->dev;
    out->st_ino = in->ino;
    out->st_mode = in->mode;
    out->st_nlink = in->nlink;
    out->st_uid = in->uid;
    out->st_gid = in->gid;
    out->st_rdev = in->rdev;
    out->st_size = (off_t)in->size;
    out->st_blksize = (blksize_t)in->blksize;
    out->st_blocks = (blkcnt_t)in->blocks;
    out->st_atim.tv_sec = in->atime.sec;
    out->st_atim.tv_nsec = in->atime.nsec;
    out->st_mtim.tv_sec = in->mtime.sec;
    out->st_mtim.tv_nsec = in->mtime.nsec;
    out->st_ctim.tv_sec = in->ctime.sec;
    out->st_ctim.tv_nsec = in->ctime.nsec;
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags)
{
    struct pimix_stat raw;

    if (__result(__sys_fstatat(dirfd, path, &raw, flags)) < 0)
        return -1;
    convert(&raw, st);
    return 0;
}

int stat(const char *path, struct stat *st)
{
    return fstatat(AT_FDCWD, path, st, 0);
}

int lstat(const char *path, struct stat *st)
{
    return fstatat(AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
}

int fstat(int fd, struct stat *st)
{
    struct pimix_stat raw;

    if (__result(__sys_fstat(fd, &raw)) < 0)
        return -1;
    convert(&raw, st);
    return 0;
}

int faccessat(int dirfd, const char *path, int mode, int flags)
{
    return (int)__result(__sys_faccessat(dirfd, path, mode, flags));
}

int access(const char *path, int mode)
{
    return faccessat(AT_FDCWD, path, mode, 0);
}

int fchmodat(int dirfd, const char *path, mode_t mode, int flags)
{
    return (int)__result(__sys_fchmodat(dirfd, path, mode, flags));
}

int chmod(const char *path, mode_t mode)
{
    return fchmodat(AT_FDCWD, path, mode, 0);
}

int fchmod(int fd, mode_t mode)
{
    return fchmodat(fd, "", mode, PIMIX_AT_EMPTY_PATH);
}

int fchownat(int dirfd, const char *path, uid_t uid, gid_t gid, int flags)
{
    return (int)__result(__sys_fchownat(dirfd, path, uid, gid, flags));
}

int chown(const char *path, uid_t uid, gid_t gid)
{
    return fchownat(AT_FDCWD, path, uid, gid, 0);
}

int lchown(const char *path, uid_t uid, gid_t gid)
{
    return fchownat(AT_FDCWD, path, uid, gid, AT_SYMLINK_NOFOLLOW);
}

int fchown(int fd, uid_t uid, gid_t gid)
{
    return fchownat(fd, "", uid, gid, PIMIX_AT_EMPTY_PATH);
}

mode_t umask(mode_t mask)
{
    return (mode_t)__sys_umask(mask);
}

int mknodat(int dirfd, const char *path, mode_t mode, dev_t dev)
{
    return (int)__result(__sys_mknodat(dirfd, path, mode, (unsigned)dev));
}

int mknod(const char *path, mode_t mode, dev_t dev)
{
    return mknodat(AT_FDCWD, path, mode, dev);
}

int mkfifoat(int dirfd, const char *path, mode_t mode)
{
    return mknodat(dirfd, path, S_IFIFO | (mode & 07777), 0);
}

int mkfifo(const char *path, mode_t mode)
{
    return mkfifoat(AT_FDCWD, path, mode);
}

int truncate(const char *path, off_t length)
{
    return (int)__result(__sys_truncate(path, (uint32_t)length, (uint32_t)((uint64_t)length >> 32)));
}

// The kernel takes a time to be left alone, or set to now, as it is given here.
int utimensat(int dirfd, const char *path, const struct timespec times[2], int flags)
{
    struct pimix_timespec raw[2];

    for (int i = 0; times && i < 2; i++) {
        raw[i].sec = times[i].tv_sec;
        raw[i].nsec = (int32_t)times[i].tv_nsec;
        raw[i].unused = 0;
    }
    return (int)__result(__sys_utimensat(dirfd, path, times ? raw : NULL, flags));
}

int futimens(int fd, const struct timespec times[2])
{
    return utimensat(fd, "", times, PIMIX_AT_EMPTY_PATH);
}

int utimes(const char *path, const struct timeval times[2])
{
    struct timespec ts[2];

    for (int i = 0; times && i < 2; i++) {
        ts[i].tv_sec = times[i].tv_sec;
        ts[i].tv_nsec = (long)times[i].tv_usec * 1000;
    }
    return utimensat(AT_FDCWD, path, times ? ts : NULL, 0);
}

int utime(const char *path, const struct utimbuf *times)
{
    struct timespec ts[2] = { 0 };

    if (times) {
        ts[0].tv_sec = times->actime;
        ts[1].tv_sec = times->modtime;
    }
    return utimensat(AT_FDCWD, path, times ? ts : NULL, 0);
}
