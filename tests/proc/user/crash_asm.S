#include <pimix/syscall.h>

    .syntax unified
    .thumb

// void bad_stack_call(void)
//
// Makes a system call with the stack pointer at an address where there is no memory, so the
// processor cannot save the registers.
    .section .text.bad_stack_call, "ax", %progbits
    .global bad_stack_call
    .type bad_stack_call, %function
    .thumb_func
bad_stack_call:
    mov     r3, sp
    mov     r2, #0x30000000
    mov     sp, r2
    mov     r12, #SYS_getpid
    svc     0
    mov     sp, r3
    bx      lr
    .size bad_stack_call, . - bad_stack_call
