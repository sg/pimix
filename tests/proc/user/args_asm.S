#include <pimix/syscall.h>

    .syntax unified
    .thumb

// long selftest_odd_stack(long a, long b, long c, long d, long e, long f)
//
// Makes the system call with the stack pointer not a multiple of 8, which makes the processor
// add a word of padding above the registers it saves.
    .section .text.selftest_odd_stack, "ax", %progbits
    .global selftest_odd_stack
    .type selftest_odd_stack, %function
    .thumb_func
selftest_odd_stack:
    push    {r4, r5, r6}
    ldr     r4, [sp, #12]
    ldr     r5, [sp, #16]
    push    {r4, r5}
    mov     r12, #SYS_selftest
    svc     0
    add     sp, sp, #8
    pop     {r4, r5, r6}
    bx      lr
    .size selftest_odd_stack, . - selftest_odd_stack
