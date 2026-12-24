#ifndef PIMIX_LIB_SYS_H
#define PIMIX_LIB_SYS_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <pimix/abi.h>

// The system calls as the kernel gives them: the result is a negative errno value on failure.
// A 64-bit offset or length is passed as two words, low then high. A path that does not begin
// with a slash is looked up from the directory open as dirfd, or with PIMIX_AT_FDCWD from
// the current directory.
void __sys_exit(int code) __attribute__((noreturn));
long __sys_spawn(const char *path, char *const argv[], char *const envp[], const struct pimix_spawn_action *actions,
                 unsigned count, const struct pimix_spawn_attr *attr);
long __sys_execve(const char *path, char *const argv[], char *const envp[]);
long __sys_waitpid(int pid, int *status, int options);
long __sys_getpid(void);
long __sys_getppid(void);
long __sys_brk(uintptr_t addr);
long __sys_sched_yield(void);
long __sys_nanosleep(const struct pimix_timespec *req, struct pimix_timespec *rem);
long __sys_clock_gettime(int clock, struct pimix_timespec *ts);
long __sys_clock_settime(int clock, const struct pimix_timespec *ts);
long __sys_times(struct pimix_tms *tms);
long __sys_openat(int dirfd, const char *path, int flags, unsigned mode);
long __sys_close(int fd);
long __sys_read(int fd, void *buf, size_t n);
long __sys_write(int fd, const void *buf, size_t n);
long __sys_lseek(int fd, int64_t *offset, int whence);
long __sys_fstat(int fd, struct pimix_stat *st);
long __sys_fstatat(int dirfd, const char *path, struct pimix_stat *st, int flags);
long __sys_dup(int fd);
long __sys_dup2(int from, int to);
long __sys_pipe(int fds[2]);
long __sys_fcntl(int fd, int cmd, unsigned long arg);
long __sys_ioctl(int fd, unsigned long request, void *arg);
long __sys_getdents(int fd, void *buf, size_t n);
long __sys_chdir(const char *path);
long __sys_fchdir(int fd);
long __sys_getcwd(char *buf, size_t n);
long __sys_mkdirat(int dirfd, const char *path, unsigned mode);
long __sys_unlinkat(int dirfd, const char *path, int flags);
long __sys_renameat(int from_fd, const char *from, int to_fd, const char *to);
long __sys_linkat(int target_fd, const char *target, int dirfd, const char *path, int flags);
long __sys_symlinkat(const char *target, int dirfd, const char *path);
long __sys_readlinkat(int dirfd, const char *path, char *buf, size_t n);
long __sys_fchmodat(int dirfd, const char *path, unsigned mode, int flags);
long __sys_fchownat(int dirfd, const char *path, unsigned uid, unsigned gid, int flags);
long __sys_utimensat(int dirfd, const char *path, const struct pimix_timespec times[2], int flags);
long __sys_truncate(const char *path, uint32_t low, uint32_t high);
long __sys_ftruncate(int fd, uint32_t low, uint32_t high);
long __sys_faccessat(int dirfd, const char *path, int mode, int flags);
long __sys_umask(unsigned mask);
long __sys_mknodat(int dirfd, const char *path, unsigned mode, unsigned rdev);
long __sys_sync(void);
long __sys_fsync(int fd);
long __sys_mount(const char *source, const char *target, const char *type, unsigned long flags, const char *options);
long __sys_umount(const char *target);
long __sys_statfs(const char *path, struct pimix_statfs *st);
long __sys_pread(int fd, void *buf, size_t n, uint32_t low, uint32_t high);
long __sys_pwrite(int fd, const void *buf, size_t n, uint32_t low, uint32_t high);
long __sys_getuid(void);
long __sys_geteuid(void);
long __sys_getgid(void);
long __sys_getegid(void);
long __sys_setuid(unsigned uid);
long __sys_setgid(unsigned gid);
long __sys_uname(struct pimix_utsname *name);
long __sys_sethostname(const char *name, size_t len);
long __sys_reboot(int how);
long __sys_sigaction(int sig, const struct pimix_sigaction *act, struct pimix_sigaction *old);
long __sys_kill(int pid, int sig);
long __sys_sigprocmask(int how, const void *set, void *old);
long __sys_sigpending(void *set);
long __sys_sigsuspend(const void *mask);
long __sys_alarm(unsigned seconds);
long __sys_setpgid(int pid, int pgid);
long __sys_getpgid(int pid);
long __sys_setsid(void);
long __sys_getsid(int pid);
long __sys_selftest(long a, long b, long c, long d, long e, long f);

// Turns a system call's result into what C callers expect: -1 with errno set on failure.
long __sys_poll(struct pimix_pollfd *fds, unsigned count, int timeout_ms);
long __sys_socket(int domain, int type, int protocol);
long __sys_bind(int fd, const void *address, unsigned size);
long __sys_connect(int fd, const void *address, unsigned size);
long __sys_listen(int fd, int backlog);
long __sys_accept(int fd, void *address, uint32_t *size, int flags);
long __sys_sendto(int fd, const void *buf, size_t n, int flags, const void *address, unsigned size);
long __sys_recvfrom(int fd, void *buf, size_t n, int flags, void *address, uint32_t *size);
long __sys_shutdown(int fd, int how);
long __sys_getsockname(int fd, void *address, uint32_t *size);
long __sys_getpeername(int fd, void *address, uint32_t *size);
long __sys_setsockopt(int fd, int level, int option, const void *value, unsigned size);
long __sys_getsockopt(int fd, int level, int option, void *value, uint32_t *size);
long __sys_resolve(const char *name, uint32_t *address);
long __sys_setgroups(unsigned count, const uint32_t *groups);
long __sys_getgroups(unsigned room, uint32_t *groups);
long __sys_setresuid(unsigned real, unsigned effective, unsigned saved);
long __sys_setresgid(unsigned real, unsigned effective, unsigned saved);

static inline long __result(long r)
{
    if (r < 0 && r >= -4095) {
        errno = (int)-r;
        return -1;
    }
    return r;
}

#endif
