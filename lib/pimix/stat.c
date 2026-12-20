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

static int stat_path(const char *path, struct stat *st, int flags)
{
    struct pimix_stat raw;

    if (__result(__sys_stat(path, &raw, flags)) < 0)
        return -1;
    convert(&raw, st);
    return 0;
}

int stat(const char *path, struct stat *st)
{
    return stat_path(path, st, 0);
}

int lstat(const char *path, struct stat *st)
{
    return stat_path(path, st, PIMIX_STAT_NOFOLLOW);
}

int fstat(int fd, struct stat *st)
{
    struct pimix_stat raw;

    if (__result(__sys_fstat(fd, &raw)) < 0)
        return -1;
    convert(&raw, st);
    return 0;
}

int access(const char *path, int mode)
{
    return (int)__result(__sys_access(path, mode));
}

int chmod(const char *path, mode_t mode)
{
    return (int)__result(__sys_chmod(path, mode));
}

int chown(const char *path, uid_t uid, gid_t gid)
{
    return (int)__result(__sys_chown(path, uid, gid));
}

mode_t umask(mode_t mask)
{
    return (mode_t)__sys_umask(mask);
}

int mknod(const char *path, mode_t mode, dev_t dev)
{
    return (int)__result(__sys_mknod(path, mode, (unsigned)dev));
}

int mkfifo(const char *path, mode_t mode)
{
    return mknod(path, S_IFIFO | (mode & 07777), 0);
}

int truncate(const char *path, off_t length)
{
    return (int)__result(__sys_truncate(path, (uint32_t)length, (uint32_t)((uint64_t)length >> 32)));
}

// The kernel sets both times of a file at once, so a time to be left alone is first read.
static int set_times(const char *path, const struct timespec times[2])
{
    struct pimix_timespec raw[2];
    struct stat now;

    if (!times)
        return (int)__result(__sys_utimens(path, NULL));
    if ((times[0].tv_nsec == UTIME_OMIT || times[1].tv_nsec == UTIME_OMIT) && stat(path, &now) < 0)
        return -1;
    for (int i = 0; i < 2; i++) {
        struct timespec t = times[i];

        if (t.tv_nsec == UTIME_OMIT)
            t = i ? now.st_mtim : now.st_atim;
        else if (t.tv_nsec == UTIME_NOW)
            clock_gettime(CLOCK_REALTIME, &t);
        raw[i].sec = t.tv_sec;
        raw[i].nsec = (int32_t)t.tv_nsec;
        raw[i].unused = 0;
    }
    return (int)__result(__sys_utimens(path, raw));
}

// Only paths that need no directory descriptor are supported, which is how these are nearly
// always called.
int utimensat(int dirfd, const char *path, const struct timespec times[2], int flags)
{
    if ((dirfd != AT_FDCWD && path[0] != '/') || flags) {
        errno = ENOSYS;
        return -1;
    }
    return set_times(path, times);
}

int utimes(const char *path, const struct timeval times[2])
{
    struct timespec ts[2];

    if (!times)
        return set_times(path, NULL);
    for (int i = 0; i < 2; i++) {
        ts[i].tv_sec = times[i].tv_sec;
        ts[i].tv_nsec = (long)times[i].tv_usec * 1000;
    }
    return set_times(path, ts);
}

int utime(const char *path, const struct utimbuf *times)
{
    struct timespec ts[2] = { 0 };

    if (!times)
        return set_times(path, NULL);
    ts[0].tv_sec = times->actime;
    ts[1].tv_sec = times->modtime;
    return set_times(path, ts);
}
