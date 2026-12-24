// One small function for each system call: the number goes in r12, which like r0-r3 the
// processor saves when it takes the svc, so the arguments stay where the caller put them.

#include <pimix/syscall.h>

    .syntax unified
    .thumb

    // the number is given beside the name because the preprocessor, which knows the numbers,
    // has finished before the assembler puts a macro's arguments together
    .macro syscall name, number
    .section .text.__sys_\name, "ax", %progbits
    .global __sys_\name
    .type __sys_\name, %function
    .thumb_func
__sys_\name:
    mov     r12, #\number
    svc     0
    bx      lr
    .size __sys_\name, . - __sys_\name
    .endm

    syscall exit, SYS_exit
    syscall spawn, SYS_spawn
    syscall execve, SYS_execve
    syscall waitpid, SYS_waitpid
    syscall getpid, SYS_getpid
    syscall getppid, SYS_getppid
    syscall brk, SYS_brk
    syscall sched_yield, SYS_sched_yield
    syscall nanosleep, SYS_nanosleep
    syscall clock_gettime, SYS_clock_gettime
    syscall clock_settime, SYS_clock_settime
    syscall times, SYS_times
    syscall openat, SYS_openat
    syscall close, SYS_close
    syscall read, SYS_read
    syscall write, SYS_write
    syscall lseek, SYS_lseek
    syscall fstat, SYS_fstat
    syscall fstatat, SYS_fstatat
    syscall dup, SYS_dup
    syscall dup2, SYS_dup2
    syscall pipe, SYS_pipe
    syscall fcntl, SYS_fcntl
    syscall ioctl, SYS_ioctl
    syscall getdents, SYS_getdents
    syscall chdir, SYS_chdir
    syscall fchdir, SYS_fchdir
    syscall getcwd, SYS_getcwd
    syscall mkdirat, SYS_mkdirat
    syscall unlinkat, SYS_unlinkat
    syscall renameat, SYS_renameat
    syscall linkat, SYS_linkat
    syscall symlinkat, SYS_symlinkat
    syscall readlinkat, SYS_readlinkat
    syscall fchmodat, SYS_fchmodat
    syscall fchownat, SYS_fchownat
    syscall utimensat, SYS_utimensat
    syscall truncate, SYS_truncate
    syscall ftruncate, SYS_ftruncate
    syscall faccessat, SYS_faccessat
    syscall umask, SYS_umask
    syscall mknodat, SYS_mknodat
    syscall sync, SYS_sync
    syscall fsync, SYS_fsync
    syscall mount, SYS_mount
    syscall umount, SYS_umount
    syscall statfs, SYS_statfs
    syscall pread, SYS_pread
    syscall pwrite, SYS_pwrite
    syscall getuid, SYS_getuid
    syscall geteuid, SYS_geteuid
    syscall getgid, SYS_getgid
    syscall getegid, SYS_getegid
    syscall setuid, SYS_setuid
    syscall setgid, SYS_setgid
    syscall uname, SYS_uname
    syscall sethostname, SYS_sethostname
    syscall reboot, SYS_reboot
    syscall sigaction, SYS_sigaction
    syscall kill, SYS_kill
    syscall sigprocmask, SYS_sigprocmask
    syscall sigpending, SYS_sigpending
    syscall sigsuspend, SYS_sigsuspend
    syscall alarm, SYS_alarm
    syscall setpgid, SYS_setpgid
    syscall getpgid, SYS_getpgid
    syscall setsid, SYS_setsid
    syscall getsid, SYS_getsid
    syscall selftest, SYS_selftest

// void __sigreturn(void)
//
// A signal handler returns here, with the stack as the kernel left it for the handler.
    .section .text.__sigreturn, "ax", %progbits
    .global __sigreturn
    .type __sigreturn, %function
    .thumb_func
__sigreturn:
    mov     r12, #SYS_sigreturn
    svc     0
    b       .
    .size __sigreturn, . - __sigreturn

// pid_t vfork(void)
//
// Not a C function, because parent and child both return from it on the same stack, and
// whatever the first to run left there the second would find changed.
    .section .text.vfork, "ax", %progbits
    .global vfork
    .type vfork, %function
    .thumb_func
vfork:
    mov     r12, #SYS_vfork
    svc     0
    cmn     r0, #4096
    bhi     __vfork_failed
    bx      lr
    .size vfork, . - vfork
    syscall poll, SYS_poll
    syscall socket, SYS_socket
    syscall bind, SYS_bind
    syscall connect, SYS_connect
    syscall listen, SYS_listen
    syscall accept, SYS_accept
    syscall sendto, SYS_sendto
    syscall recvfrom, SYS_recvfrom
    syscall shutdown, SYS_shutdown
    syscall getsockname, SYS_getsockname
    syscall getpeername, SYS_getpeername
    syscall setsockopt, SYS_setsockopt
    syscall getsockopt, SYS_getsockopt
    syscall resolve, SYS_resolve
    syscall setgroups, SYS_setgroups
    syscall getgroups, SYS_getgroups
    syscall setresuid, SYS_setresuid
    syscall setresgid, SYS_setresgid
