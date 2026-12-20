// The ways between a program and the kernel: system calls, and what both they and faults use
// to move a task from the program's stack to its kernel stack and back.

#include "core/task_offsets.h"

    .syntax unified
    .cpu cortex-m33
    .fpu fpv5-sp-d16
    .thumb

#define FPCCR 0xe000ef34

    .section .text.isr_svcall, "ax", %progbits
    .global isr_svcall
    .type isr_svcall, %function
    .thumb_func
isr_svcall:
    // the privilege bit of CONTROL tells a program's system call from the kernel's own svc,
    // which is how a task goes back to its program
    mrs     r0, control
    tst     r0, #1
    beq     leave_kernel
    ldr     r12, =syscall_entry
    b       user_enter_kernel
    .size isr_svcall, . - isr_svcall
    .ltorg

// Reached in handler mode by a branch, with lr and r4-r11 as the exception found them and r12
// the kernel function to run. The function gets the address of the program's exception frame,
// runs in thread mode on the task's kernel stack, where it can sleep, and ends by calling
// user_return().
    .section .text.user_enter_kernel, "ax", %progbits
    .global user_enter_kernel
    .type user_enter_kernel, %function
    .thumb_func
user_enter_kernel:
    ldr     r1, =current_task
    ldr     r1, [r1]
    add     r2, r1, #TASK_UREGS
    stmia   r2!, {r4-r11}
    mrs     r3, psp
    str     r3, [r2], #4
    str     lr, [r2], #4
    // bit 4 of EXC_RETURN is clear if the program has used the FPU; storing s16-s31 also makes
    // the processor store s0-s15 in the program's exception frame, so that kernel code and
    // other tasks are free to use the FPU
    tst     lr, #0x10
    it      eq
    vstmiaeq r2, {s16-s31}

    // an exception frame at the top of the kernel stack that "returns" to the function
    ldr     r2, [r1, #TASK_KSTACK_TOP]
    sub     r2, r2, #32
    str     r3, [r2, #0]
    bic     r12, r12, #1
    str     r12, [r2, #24]
    mov     r0, #0x01000000
    str     r0, [r2, #28]

    // the processor refuses a stack pointer below the limit in force, so the limit is taken
    // away while the two change
    movs    r0, #0
    msr     psplim, r0
    msr     psp, r2
    ldr     r0, [r1, #TASK_KSTACK_LIMIT]
    msr     psplim, r0
    mrs     r0, control
    bic     r0, r0, #1
    msr     control, r0
    // thread mode, process stack, no floating-point state
    mvn     lr, #2
    bx      lr
    .size user_enter_kernel, . - user_enter_kernel
    .ltorg

    .section .text.leave_kernel, "ax", %progbits
    .type leave_kernel, %function
    .thumb_func
leave_kernel:
    // The exception frame this svc left on the kernel stack is abandoned. If the kernel code
    // had used the FPU, the processor still means to store s0-s15 in that frame later, and
    // must be told not to.
    tst     lr, #0x10
    bne     1f
    ldr     r0, =FPCCR
    ldr     r1, [r0]
    bic     r1, r1, #1
    str     r1, [r0]
1:
    ldr     r1, =current_task
    ldr     r1, [r1]
    add     r2, r1, #TASK_UREGS
    ldmia   r2!, {r4-r11}
    ldr     r3, [r2], #4
    ldr     lr, [r2], #4
    tst     lr, #0x10
    it      eq
    vldmiaeq r2, {s16-s31}
    movs    r0, #0
    msr     psplim, r0
    msr     psp, r3
    ldr     r0, [r1, #TASK_USTACK_LIMIT]
    msr     psplim, r0
    mrs     r0, control
    orr     r0, r0, #1
    msr     control, r0
    bx      lr
    .size leave_kernel, . - leave_kernel
    .ltorg

// void user_return(void)
//
// Ends the kernel's work for a program and resumes the program from the registers in the
// task's uregs and the exception frame they point to.
    .section .text.user_return, "ax", %progbits
    .global user_return
    .type user_return, %function
    .thumb_func
user_return:
    svc     0
    b       .
    .size user_return, . - user_return
