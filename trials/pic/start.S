    .syntax unified
    .thumb

    .section .text.start, "ax", %progbits
    .global _start
    .thumb_func
_start:
    push {r4, lr}
    bl main
    pop {r4, pc}

@ The system call number goes in r12: the processor saves it with r0-r3 on exception entry,
@ and a stub that uses it needs no stack frame.
    .macro syscall name, number
    .section .text.\name, "ax", %progbits
    .global \name
    .thumb_func
\name:
    mov r12, #\number
    svc 0
    bx lr
    .endm

    syscall sys_write, 1
