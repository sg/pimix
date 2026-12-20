#include <pimix/syscall.h>

    .syntax unified
    .cpu cortex-m33
    .fpu fpv5-sp-d16
    .thumb
    .altmacro

    // sN = seed + 100 + N, by way of r2
    .macro fp_load n
    add     r2, r0, #(100 + \n)
    vmov    s\n, r2
    .endm

    // adds 1 to r1 if sN no longer holds seed + 100 + N
    .macro fp_check n
    vmov    r2, s\n
    subs    r2, r2, r0
    cmp     r2, #(100 + \n)
    it      ne
    addne   r1, r1, #1
    .endm

    .macro fp_all op
    .set i, 0
    .rept 32
    \op %i
    .set i, i + 1
    .endr
    .endm

    // adds 1 to r1 if the register no longer holds seed + n
    .macro int_check reg, n
    subs    \reg, \reg, r0
    cmp     \reg, #\n
    it      ne
    addne   r1, r1, #1
    .endm

// unsigned regs_spin(unsigned seed, unsigned loops)
//
// Loads every register a program may use except r9, which holds the address of its data and
// is checked against a copy, counts loops down, and returns how many registers changed.
    .section .text.regs_spin, "ax", %progbits
    .global regs_spin
    .type regs_spin, %function
    .thumb_func
regs_spin:
    push    {r4-r8, r10, r11, lr}
    vpush   {s16-s31}
    fp_all  fp_load
    add     r2, r0, #2
    add     r3, r0, #3
    add     r4, r0, #4
    add     r5, r0, #5
    add     r6, r0, #6
    add     r7, r0, #7
    add     r8, r0, #8
    add     r10, r0, #10
    add     r11, r0, #11
    add     r12, r0, #12
    mov     lr, r9
1:  subs    r1, r1, #1
    bne     1b
    // r1 is zero here and becomes the count of registers that changed
    int_check r2, 2
    int_check r3, 3
    int_check r4, 4
    int_check r5, 5
    int_check r6, 6
    int_check r7, 7
    int_check r8, 8
    int_check r10, 10
    int_check r11, 11
    int_check r12, 12
    cmp     lr, r9
    it      ne
    addne   r1, r1, #1
    fp_all  fp_check
    mov     r0, r1
    vpop    {s16-s31}
    pop     {r4-r8, r10, r11, pc}
    .size regs_spin, . - regs_spin

// unsigned regs_syscall(unsigned seed)
//
// The same around a system call, which gives the processor to another process: everything
// but r0, which carries the result, must come back as it was.
    .section .text.regs_syscall, "ax", %progbits
    .global regs_syscall
    .type regs_syscall, %function
    .thumb_func
regs_syscall:
    push    {r4-r8, r10, r11, lr}
    vpush   {s16-s31}
    fp_all  fp_load
    add     r1, r0, #1
    add     r2, r0, #2
    add     r3, r0, #3
    add     r4, r0, #4
    add     r5, r0, #5
    add     r6, r0, #6
    add     r7, r0, #7
    add     r8, r0, #8
    add     r10, r0, #10
    mov     r11, r0
    mov     lr, r9
    mov     r12, #SYS_sched_yield
    svc     0
    // the seed was kept in r11, and r0 now counts the registers that changed
    mov     r0, r11
    subs    r1, r1, r0
    cmp     r1, #1
    ite     ne
    movne   r1, #1
    moveq   r1, #0
    int_check r2, 2
    int_check r3, 3
    int_check r4, 4
    int_check r5, 5
    int_check r6, 6
    int_check r7, 7
    int_check r8, 8
    int_check r10, 10
    cmp     r12, #SYS_sched_yield
    it      ne
    addne   r1, r1, #1
    cmp     lr, r9
    it      ne
    addne   r1, r1, #1
    fp_all  fp_check
    mov     r0, r1
    vpop    {s16-s31}
    pop     {r4-r8, r10, r11, pc}
    .size regs_syscall, . - regs_syscall
