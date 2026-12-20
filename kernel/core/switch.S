// The context switch, which runs as PendSV at the lowest priority of any exception so that it
// only ever returns to a task.

#include "core/task_offsets.h"

    .syntax unified
    .cpu cortex-m33
    .fpu fpv5-sp-d16
    .thumb

    .section .text.isr_pendsv, "ax", %progbits
    .global isr_pendsv
    .type isr_pendsv, %function
    .thumb_func
isr_pendsv:
    // bit 3 of EXC_RETURN is clear if this exception interrupted another handler, which must
    // never happen: switching now would abandon that handler half way through
    tst     lr, #8
    beq     sched_switch_in_handler
    cpsid   i
    ldr     r0, =current_task
    ldr     r0, [r0]
    mrs     r1, psp
    mrs     r2, psplim
    mrs     r3, control
    // only the privilege bit of CONTROL belongs to the task
    and     r3, r3, #1
    stmia   r0!, {r4-r11}
    stmia   r0!, {r1-r3}
    str     lr, [r0], #4
    // bit 4 of EXC_RETURN is clear if the task has used the FPU, in which case the processor
    // stores s0-s15 in the room it left on the task's stack when this handler first touches the
    // FPU, which is here
    tst     lr, #0x10
    it      eq
    vstmiaeq r0, {s16-s31}

    bl      sched_pick

    ldmia   r0!, {r4-r11}
    ldmia   r0!, {r1-r3}
    ldr     lr, [r0], #4
    tst     lr, #0x10
    it      eq
    vldmiaeq r0, {s16-s31}
    msr     psplim, r2
    msr     psp, r1
    mrs     r2, control
    bic     r2, r2, #1
    orr     r2, r2, r3
    msr     control, r2
    // A task about to go on with its program goes into the kernel instead if a signal is
    // waiting for its process, as it would for a system call.
    cbz     r3, 1f
    ldr     r0, =current_task
    ldr     r0, [r0]
    ldr     r1, [r0, #TASK_SIGNAL_DUE]
    cbz     r1, 1f
    ldr     r12, =user_signal_entry
    cpsie   i
    b       user_enter_kernel
1:
    cpsie   i
    bx      lr
    .size isr_pendsv, . - isr_pendsv
    .ltorg

    // firmware built without the process layer never has a program to signal
    .weak user_signal_entry
    .weak user_enter_kernel

// void sched_enter_idle(void *stack_top, void *stack_limit, void (*loop)(void))
//
// Moves the caller from the boot stack to a stack of its own, selected by PSP as every
// task's is, and gives the whole of the boot stack to interrupt handlers.
    .section .text.sched_enter_idle, "ax", %progbits
    .global sched_enter_idle
    .type sched_enter_idle, %function
    .thumb_func
sched_enter_idle:
    cpsid   i
    msr     psplim, r1
    msr     psp, r0
    movs    r3, #2
    msr     control, r3
    isb
    ldr     r3, =__StackTop
    msr     msp, r3
    cpsie   i
    blx     r2
    b       .
    .size sched_enter_idle, . - sched_enter_idle
    .ltorg
