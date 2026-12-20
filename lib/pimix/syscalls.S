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
    syscall waitpid, SYS_waitpid
    syscall getpid, SYS_getpid
    syscall getppid, SYS_getppid
    syscall brk, SYS_brk
    syscall sched_yield, SYS_sched_yield
    syscall nanosleep, SYS_nanosleep
    syscall write, SYS_write
    syscall selftest, SYS_selftest
