// Every fault and the NMI come here, and fault_report() reads the exception number to tell them
// apart.

    .syntax unified
    .cpu cortex-m33
    .thumb

    .section .text.fault_entry, "ax", %progbits
    .global fault_entry
    .type fault_entry, %function
    .thumb_func
fault_entry:
    cpsid   i
    mrs     r0, msp
    mrs     r1, psp
    mov     r2, lr
    push    {r4-r11}
    mov     r3, sp
    push    {r2, r3}
    bl      fault_report
    // fault_report() comes back only when a program faulted: the task goes on in the kernel,
    // with the program's registers kept as a system call keeps them
    pop     {r2, r3}
    mov     lr, r2
    pop     {r4-r11}
    ldr     r12, =user_fault_entry
    cpsie   i
    b       user_enter_kernel
    .size fault_entry, . - fault_entry
    .ltorg

    // firmware built without the process layer never has a program to fault
    .weak user_fault_entry
    .weak user_enter_kernel

    .global isr_nmi, isr_hardfault, isr_memmanage, isr_busfault, isr_usagefault, isr_securefault
    .thumb_set isr_nmi, fault_entry
    .thumb_set isr_hardfault, fault_entry
    .thumb_set isr_memmanage, fault_entry
    .thumb_set isr_busfault, fault_entry
    .thumb_set isr_usagefault, fault_entry
    .thumb_set isr_securefault, fault_entry
