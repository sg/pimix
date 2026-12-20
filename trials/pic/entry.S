    .syntax unified
    .cpu cortex-m33
    .thumb

    .section .text.isr_svcall, "ax", %progbits
    .global isr_svcall
    .thumb_func
isr_svcall:
    @ bit 2 of the exception return value says which stack holds the saved registers
    tst lr, #4
    ite eq
    mrseq r0, msp
    mrsne r0, psp
    b svc_dispatch

@ int call_user(uintptr_t entry, uintptr_t stack_top, uintptr_t data_base)
    .section .text.call_user, "ax", %progbits
    .global call_user
    .thumb_func
call_user:
    push {r4-r11, lr}
    msr psp, r1
    mov r9, r2
    @ The program runs on the process stack pointer. The main stack pointer cannot be moved
    @ into PSRAM because the SDK sets its limit register to the bottom of the SRAM stack.
    mrs r3, control
    orr r3, r3, #2
    msr control, r3
    isb
    blx r0
    mrs r3, control
    bic r3, r3, #2
    msr control, r3
    isb
    pop {r4-r11, pc}
