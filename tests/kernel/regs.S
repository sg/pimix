// unsigned regs_hold(uint32_t seed, const volatile uint32_t *counter, uint32_t change)
//
// Loads r4-r11 and s0-s31 with values made from seed, waits until *counter has gone up by
// change while other tasks run, and returns how many of those registers the context switch
// failed to keep.

    .syntax unified
    .cpu cortex-m33
    .fpu fpv5-sp-d16
    .thumb
    .altmacro

    .macro fp_load n
    vmov    s\n, r3
    adds    r3, r3, #1
    .endm

    .macro fp_check n
    vmov    r3, s\n
    cmp     r3, r2
    it      ne
    addne   r12, r12, #1
    adds    r2, r2, #1
    .endm

    .macro core_check reg, offset
    add     r3, r0, #\offset
    cmp     \reg, r3
    it      ne
    addne   r12, r12, #1
    .endm

    .section .text.regs_hold, "ax", %progbits
    .global regs_hold
    .type regs_hold, %function
    .thumb_func
regs_hold:
    push    {r3-r11, lr}
    vpush   {s16-s31}

    add     r4, r0, #1
    add     r5, r0, #2
    add     r6, r0, #3
    add     r7, r0, #4
    add     r8, r0, #5
    add     r9, r0, #6
    add     r10, r0, #7
    add     r11, r0, #8
    add     r3, r0, #0x100
    .set    i, 0
    .rept   32
    fp_load %i
    .set    i, i + 1
    .endr

    ldr     r3, [r1]
    add     r2, r2, r3
1:  ldr     r3, [r1]
    subs    r3, r3, r2
    bmi     1b

    mov     r12, #0
    core_check r4, 1
    core_check r5, 2
    core_check r6, 3
    core_check r7, 4
    core_check r8, 5
    core_check r9, 6
    core_check r10, 7
    core_check r11, 8
    add     r2, r0, #0x100
    .set    i, 0
    .rept   32
    fp_check %i
    .set    i, i + 1
    .endr

    mov     r0, r12
    vpop    {s16-s31}
    pop     {r3-r11, pc}
    .size regs_hold, . - regs_hold
