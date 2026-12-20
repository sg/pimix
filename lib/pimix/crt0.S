// Where every Pimix program starts. The kernel has put argc, argv and envp in r0-r2 and the
// address of the program's data in r9, where compiled code expects it.

    .syntax unified
    .thumb

    .section .text.start, "ax", %progbits
    .global _start
    .type _start, %function
    .thumb_func
_start:
    bl      __pimix_start
    // not reached
    udf     #0
    .size _start, . - _start
