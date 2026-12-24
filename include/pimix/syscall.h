#ifndef PIMIX_SYSCALL_H
#define PIMIX_SYSCALL_H

// System call numbers, shared by the kernel and the C library. A program puts the number in
// r12 and executes svc; the first four arguments are in r0-r3 and any more are on its stack,
// which is where a C caller has already put them. The result comes back in r0, a negative
// errno value on failure.
//
// A call that takes a path takes a directory descriptor before it, from which a path that
// does not begin with a slash is looked up; PIMIX_AT_FDCWD there is the current directory.
#define SYS_exit          1
#define SYS_spawn         2
#define SYS_vfork         3
#define SYS_execve        4
#define SYS_waitpid       5
#define SYS_getpid        6
#define SYS_getppid       7
#define SYS_brk           8
#define SYS_sched_yield   9
#define SYS_nanosleep     10
#define SYS_clock_gettime 11
#define SYS_clock_settime 12
#define SYS_times         13

#define SYS_openat        20
#define SYS_close         21
#define SYS_read          22
#define SYS_write         23
#define SYS_lseek         24
#define SYS_fstat         25
#define SYS_fstatat       26
#define SYS_dup           27
#define SYS_dup2          28
#define SYS_pipe          29
#define SYS_fcntl         30
#define SYS_ioctl         31
#define SYS_getdents      32
#define SYS_chdir         33
#define SYS_fchdir        34
#define SYS_getcwd        35
#define SYS_mkdirat       36
#define SYS_unlinkat      38
#define SYS_renameat      39
#define SYS_linkat        40
#define SYS_symlinkat     41
#define SYS_readlinkat    42
#define SYS_fchmodat      43
#define SYS_fchownat      44
#define SYS_utimensat     45
#define SYS_truncate      46
#define SYS_ftruncate     47
#define SYS_faccessat     48
#define SYS_umask         49
#define SYS_mknodat       50
#define SYS_sync          51
#define SYS_pread         52
#define SYS_pwrite        53

#define SYS_sigaction     60
#define SYS_sigreturn     61
#define SYS_kill          62
#define SYS_sigprocmask   63
#define SYS_sigpending    64
#define SYS_sigsuspend    65
#define SYS_alarm         66
#define SYS_setpgid       67
#define SYS_getpgid       68
#define SYS_setsid        69

#define SYS_getuid        70
#define SYS_geteuid       71
#define SYS_getgid        72
#define SYS_getegid       73
#define SYS_setuid        74
#define SYS_setgid        75

#define SYS_uname         80
#define SYS_reboot        81
#define SYS_sethostname   82
#define SYS_getsid        83
#define SYS_mount         84
#define SYS_umount        85
#define SYS_statfs        86
#define SYS_fsync         87
#define SYS_poll          88
#define SYS_socket        89
#define SYS_bind          90
#define SYS_connect       91
#define SYS_listen        92
#define SYS_accept        93
#define SYS_sendto        94
#define SYS_recvfrom      95
#define SYS_shutdown      96
#define SYS_getsockname   97
#define SYS_getpeername   98
#define SYS_setsockopt    100
#define SYS_getsockopt    101
#define SYS_resolve       102

// Returns a sum of its six arguments that shows each arrived in its place. Only kernels built
// for testing have it.
#define SYS_selftest      99

#define SYS_setgroups     103
#define SYS_getgroups     104
#define SYS_setresuid     105
#define SYS_setresgid     106

#define SYS_COUNT         107

#endif
