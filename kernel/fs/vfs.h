#ifndef PIMIX_FS_VFS_H
#define PIMIX_FS_VFS_H

#include <stddef.h>
#include <stdint.h>

#include "core/list.h"
#include "pimix/abi.h"

// The layer between the file system calls and the file systems: names are resolved here, and
// every open file, directory, device and pipe is a struct file.
//
// Kernel code runs without being preempted by other tasks, so none of this takes locks; an
// operation that sleeps (a read from an empty pipe) must not rely on anything staying the
// same across the sleep except what it holds a reference to.

#define FD_MAX            32
#define VFS_SYMLINK_DEPTH 8

struct vnode;
struct file;
struct mount;
struct blockdev;

// What a file system implements for its files and directories; a member it leaves NULL makes
// the operation fail with a fitting error.
struct vnode_ops {
    // Directories. Names are single components and never "." or "..", except for lookup,
    // which must answer both.
    int (*lookup)(struct vnode *dir, const char *name, struct vnode **out);
    int (*create)(struct vnode *dir, const char *name, uint32_t mode, uint32_t rdev, struct vnode **out);
    int (*mkdir)(struct vnode *dir, const char *name, uint32_t mode);
    int (*unlink)(struct vnode *dir, const char *name);
    int (*rmdir)(struct vnode *dir, const char *name);
    int (*rename)(struct vnode *from, const char *old, struct vnode *to, const char *new);
    int (*link)(struct vnode *dir, const char *name, struct vnode *target);
    int (*symlink)(struct vnode *dir, const char *name, const char *target);
    // Fills one entry and moves *pos past it; returns 1, or 0 at the end of the directory.
    int (*readdir)(struct vnode *dir, uint64_t *pos, struct pimix_dirent *out, char *name);

    // Files and symbolic links.
    long (*read)(struct vnode *v, void *buf, size_t n, uint64_t offset);
    long (*write)(struct vnode *v, const void *buf, size_t n, uint64_t offset);
    int (*truncate)(struct vnode *v, uint64_t size);
    long (*readlink)(struct vnode *v, char *buf, size_t n);
    // The file's bytes if they lie in one piece in memory that will never move or change,
    // which lets a program run from where it is stored.
    const void *(*map)(struct vnode *v, size_t *size);

    // Called after the mode, owner or times in the vnode have been changed, for a file system
    // that keeps them somewhere else as well.
    int (*attr_changed)(struct vnode *v);
    // Called when the last reference goes.
    void (*release)(struct vnode *v);
};

struct vnode {
    const struct vnode_ops *ops;
    struct mount *mount;
    // the file system mounted on this directory, if there is one
    struct mount *covered_by;
    uint32_t refs;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t nlink;
    uint32_t ino;
    uint32_t rdev;
    uint64_t size;
    int64_t atime;
    int64_t mtime;
    int64_t ctime;
};

// What a file system does for the whole of itself. Any of these may be left NULL.
struct mount_ops {
    // Puts everything the file system holds in memory of its own into the block cache, which
    // the caller then has written to the device.
    int (*sync)(struct mount *m);
    // Called every few seconds, just before the block cache writes what it holds.
    void (*tick)(struct mount *m);
    // Called when nothing of the file system is in use but its root, and that only by the
    // mount: does what sync does and then frees everything, the mount included.
    void (*unmount)(struct mount *m);
    int (*statfs)(struct mount *m, struct pimix_statfs *st);
    // Called before the file system changes between one that can be written and one that
    // cannot, with the flags it is to have.
    int (*remount)(struct mount *m, uint32_t flags);
};

struct mount {
    struct list link;
    struct vnode *root;
    // the directory this file system hides, NULL for the root file system
    struct vnode *covers;
    // the mount through which that directory was reached
    struct mount *parent;
    const struct mount_ops *ops;
    // NULL for a file system that is not on a device
    struct blockdev *bdev;
    // the device's count of lost writes that have been reported by sync or umount
    uint32_t lost_told;
    // for a directory mounted a second time somewhere else (PIMIX_MS_BIND), the file system
    // the directory belongs to; root is then that directory, and ops is NULL
    struct mount *bound;
    // PIMIX_MS_RDONLY and the like
    uint32_t flags;
    uint32_t dev;
    // how many of the file system's vnodes are referred to by anything
    uint32_t active;
    // how many current directories, open directories and mounts were reached through this
    // mount, and calls that are at work on the whole of it
    uint32_t users;
    // what mount lists: where the file system is from, its kind, and where it is mounted
    const char *type;
    char source[PIMIX_NAME_MAX + 6];
    char *target;
};

// A kind of file system that can be mounted by name.
struct fs_type {
    const char *name;
    // Whether dev must be given: a file system kept in memory takes none.
    int needs_device;
    // Makes a mount, with its root, from what is on a device. -EINVAL says that what is on the
    // device is not a file system of this kind. flags has PIMIX_MS_RDONLY if nothing may be
    // written, and options is the text given with mount's -o that the file layer did not
    // itself understand, or NULL.
    int (*mount)(struct blockdev *dev, uint32_t flags, const char *options, struct mount **out);
};

struct file_ops {
    // Called for a device when it is opened, after the file has been pointed at it.
    int (*open)(struct file *f);
    long (*read)(struct file *f, void *buf, size_t n);
    long (*write)(struct file *f, const void *buf, size_t n);
    int (*ioctl)(struct file *f, unsigned long request, void *arg);
    // Called when the last descriptor for the file is closed.
    void (*close)(struct file *f);
    // For a device that has a size, which lets its files be read and written at any place in
    // it: read and write then start at file->offset and move it on.
    int (*size)(struct file *f, uint64_t *size);
    // What poll() is to say of the file now, as PIMIX_POLLIN and the rest; called with
    // interrupts off. Whatever changes the answer calls poll_notify(). A file without this
    // never makes its reader or writer wait.
    unsigned (*poll)(struct file *f);
    // For a file that has no place in a directory: what kind fstat() says it is, a pipe if
    // this is 0.
    uint32_t kind;
};

struct file {
    const struct file_ops *ops;
    // NULL for a pipe
    struct vnode *vnode;
    // for a directory, the mount it was reached through
    struct mount *mount;
    void *data;
    uint64_t offset;
    uint32_t flags;
    uint32_t refs;
    // the device's count of lost writes when the file was opened, or last reported one
    uint32_t lost_told;
};

// What a process carries of the file system.
struct fs_context {
    struct vnode *cwd;
    // the mount the current directory was reached through
    struct mount *cwd_mount;
    struct file *fd[FD_MAX];
    uint32_t cloexec;
    uint32_t umask;
};

// The calling process's.
struct fs_context *fs_context(void);

void vfs_init(void);
// Mounts a file system on the directory at path; the first one mounted, on "/", becomes the
// root of the whole tree.
int vfs_mount(struct mount *m, const char *path);
int vfs_register_fs(const struct fs_type *type);
// The mount() and umount() calls. source is a block device's path, or for PIMIX_MS_BIND a
// directory's; a type of NULL tries each kind that needs a device in turn.
int vfs_mount_at(const char *source, const char *target, const char *type, uint32_t flags, const char *options);
int vfs_umount(const char *target);
int vfs_statfs(const char *path, struct pimix_statfs *st);
// Has every file system put what it holds into the block cache, and the cache written.
// -EIO also for what could not be written since the last call, by whichever task it was tried.
int vfs_sync(void);
void vfs_tick(void);
int vfs_fsync(int fd);
// For when the machine is about to stop: every file system is made one that cannot be
// written, which leaves each on its device as unmounting it would, whatever still uses it.
int vfs_shutdown(void);
// Calls fn for each mount, from the root onwards.
void vfs_each_mount(void (*fn)(const struct mount *m, void *arg), void *arg);

struct vnode *vnode_ref(struct vnode *v);
void vnode_put(struct vnode *v);
// For a file system to set up a vnode it has just made.
void vnode_init(struct vnode *v, const struct vnode_ops *ops, struct mount *m, uint32_t mode);

// Path resolution. Each gives a reference that the caller must put. A path that does not
// begin with a slash is looked up from the directory open as dirfd, or from the current
// directory if that is PIMIX_AT_FDCWD.
int vfs_lookup_at(int dirfd, const char *path, int follow, struct vnode **out);
// Stops at the directory that holds, or would hold, the last component, which goes to name
// (PIMIX_NAME_MAX + 1 bytes).
int vfs_lookup_parent(const char *path, struct vnode **dir, char *name);

// The system calls, taking and returning what they do, with kernel addresses.
int vfs_openat(int dirfd, const char *path, uint32_t flags, uint32_t mode);
int vfs_close(int fd);
long vfs_read(int fd, void *buf, size_t n);
long vfs_write(int fd, const void *buf, size_t n);
long vfs_pread(int fd, void *buf, size_t n, uint64_t offset);
long vfs_pwrite(int fd, const void *buf, size_t n, uint64_t offset);
int vfs_lseek(int fd, int64_t *offset, int whence);
int vfs_fstat(int fd, struct pimix_stat *st);
int vfs_statat(int dirfd, const char *path, uint32_t at_flags, struct pimix_stat *st);
int vfs_dup(int fd, int least, int cloexec);
int vfs_dup2(int from, int to);
int vfs_pipe(int fds[2]);
long vfs_fcntl(int fd, int cmd, unsigned long arg);
int vfs_ioctl(int fd, unsigned long request, void *arg);
long vfs_getdents(int fd, void *buf, size_t n);
int vfs_chdir(const char *path);
int vfs_fchdir(int fd);
long vfs_getcwd(char *buf, size_t n);
int vfs_mkdirat(int dirfd, const char *path, uint32_t mode);
int vfs_mknodat(int dirfd, const char *path, uint32_t mode, uint32_t rdev);
int vfs_unlinkat(int dirfd, const char *path, uint32_t at_flags);
int vfs_renameat(int from_fd, const char *from, int to_fd, const char *to);
int vfs_linkat(int target_fd, const char *target, int dirfd, const char *path, uint32_t at_flags);
int vfs_symlinkat(const char *target, int dirfd, const char *path);
long vfs_readlinkat(int dirfd, const char *path, char *buf, size_t n);
int vfs_chmodat(int dirfd, const char *path, uint32_t mode, uint32_t at_flags);
int vfs_chownat(int dirfd, const char *path, uint32_t uid, uint32_t gid, uint32_t at_flags);

// What a process may want of a file; of a directory, to run is to look names up in it.
#define VFS_MAY_RUN   1u
#define VFS_MAY_WRITE 2u
#define VFS_MAY_READ  4u

// 0 if the process now running may do all of `want` with the file, or -EACCES.
int vfs_may(const struct vnode *v, unsigned want);
int vfs_utimensat(int dirfd, const char *path, const struct pimix_timespec times[2], uint32_t at_flags);
int vfs_truncate(const char *path, uint64_t size);
int vfs_ftruncate(int fd, uint64_t size);
int vfs_accessat(int dirfd, const char *path, int mode, uint32_t at_flags);

// For the rest of the kernel.
struct file *file_alloc(const struct file_ops *ops, struct vnode *v, uint32_t flags);
struct file *file_ref(struct file *f);
void file_put(struct file *f);
// Puts f in the lowest free descriptor at or above least; returns it or -EMFILE.
int fd_install(struct file *f, int least, int cloexec);
struct file *fd_file(int fd);
// What a new process starts with: the same directory and the same open files.
void fs_context_copy(struct fs_context *to, const struct fs_context *from);
// Closes the files a program does not pass on to the one it becomes.
void fs_context_exec(struct fs_context *c);
void fs_context_release(struct fs_context *c);

// For what keeps copies of files' contents of its own.
struct vfs_watcher {
    // called just before the contents of a regular file change
    void (*changing)(struct vnode *v);
    // called when a file system has been unmounted, with the number its files had as st_dev
    void (*unmounted)(uint32_t dev);
};
void vfs_watch(const struct vfs_watcher *w);

// Fills a buffer of size bytes with the whole of a file, for the program loader.
long vfs_read_whole(struct vnode *v, void *buf, size_t size);

// The same calls for a path looked up from the current directory.
static inline int vfs_lookup(const char *path, int follow, struct vnode **out)
{
    return vfs_lookup_at(PIMIX_AT_FDCWD, path, follow, out);
}

static inline int vfs_open(const char *path, uint32_t flags, uint32_t mode)
{
    return vfs_openat(PIMIX_AT_FDCWD, path, flags, mode);
}

static inline int vfs_stat(const char *path, int follow, struct pimix_stat *st)
{
    return vfs_statat(PIMIX_AT_FDCWD, path, follow ? 0 : PIMIX_AT_SYMLINK_NOFOLLOW, st);
}

static inline int vfs_mkdir(const char *path, uint32_t mode)
{
    return vfs_mkdirat(PIMIX_AT_FDCWD, path, mode);
}

static inline int vfs_mknod(const char *path, uint32_t mode, uint32_t rdev)
{
    return vfs_mknodat(PIMIX_AT_FDCWD, path, mode, rdev);
}

static inline int vfs_rmdir(const char *path)
{
    return vfs_unlinkat(PIMIX_AT_FDCWD, path, PIMIX_AT_REMOVEDIR);
}

static inline int vfs_unlink(const char *path)
{
    return vfs_unlinkat(PIMIX_AT_FDCWD, path, 0);
}

static inline int vfs_rename(const char *from, const char *to)
{
    return vfs_renameat(PIMIX_AT_FDCWD, from, PIMIX_AT_FDCWD, to);
}

static inline int vfs_link(const char *target, const char *path)
{
    return vfs_linkat(PIMIX_AT_FDCWD, target, PIMIX_AT_FDCWD, path, 0);
}

static inline int vfs_symlink(const char *target, const char *path)
{
    return vfs_symlinkat(target, PIMIX_AT_FDCWD, path);
}

static inline long vfs_readlink(const char *path, char *buf, size_t n)
{
    return vfs_readlinkat(PIMIX_AT_FDCWD, path, buf, n);
}

static inline int vfs_chmod(const char *path, uint32_t mode)
{
    return vfs_chmodat(PIMIX_AT_FDCWD, path, mode, 0);
}

static inline int vfs_chown(const char *path, uint32_t uid, uint32_t gid)
{
    return vfs_chownat(PIMIX_AT_FDCWD, path, uid, gid, 0);
}

static inline int vfs_utimens(const char *path, const struct pimix_timespec times[2])
{
    return vfs_utimensat(PIMIX_AT_FDCWD, path, times, 0);
}

static inline int vfs_access(const char *path, int mode)
{
    return vfs_accessat(PIMIX_AT_FDCWD, path, mode, 0);
}

#endif
