// memcpy, memmove and memset a word at a time or more, in place of the C library's small ones, which go
// byte by byte: what a server receives is copied several times on its way to a file.

    .syntax unified
    .thumb

    .section .text.memcpy, "ax", %progbits
    .global memcpy
    .type memcpy, %function
    .thumb_func
memcpy:
.Lmemcpy:
    mov     ip, r0
    cmp     r2, #16
    blo     .Lbytes
    // the processor stores a word at any address, but takes longer where it is not aligned
.Lalign:
    tst     ip, #3
    beq     .Laligned
    ldrb    r3, [r1], #1
    strb    r3, [ip], #1
    subs    r2, #1
    b       .Lalign
.Laligned:
    subs    r2, #32
    blo     .Lwords
    // only the instructions that load one word may read from an address that is not aligned
    tst     r1, #3
    bne     .Lunaligned
    push    {r4-r10, lr}
.Lblock:
    ldmia   r1!, {r3-r10}
    stmia   ip!, {r3-r10}
    subs    r2, #32
    bhs     .Lblock
    pop     {r4-r10, lr}
    b       .Lwords
.Lunaligned:
    .rept 8
    ldr     r3, [r1], #4
    str     r3, [ip], #4
    .endr
    subs    r2, #32
    bhs     .Lunaligned
.Lwords:
    adds    r2, #32
.Lword:
    subs    r2, #4
    blo     .Lrest
    ldr     r3, [r1], #4
    str     r3, [ip], #4
    b       .Lword
.Lrest:
    adds    r2, #4
.Lbytes:
    cbz     r2, .Ldone
.Lbyte:
    ldrb    r3, [r1], #1
    strb    r3, [ip], #1
    subs    r2, #1
    bne     .Lbyte
.Ldone:
    bx      lr
    .size memcpy, . - memcpy

    // in the same section, so that the branch to it needs no linker
    .global memmove
    .type memmove, %function
    .thumb_func
memmove:
    // memcpy goes upwards and loads before it stores, so it only harms what lies ahead of it
    subs    r3, r0, r1
    cmp     r3, r2
    bhs     .Lmemcpy
    adds    r1, r2
    add     ip, r0, r2
.Ldown:
    subs    r2, #4
    blo     .Ldown_rest
    ldr     r3, [r1, #-4]!
    str     r3, [ip, #-4]!
    b       .Ldown
.Ldown_rest:
    adds    r2, #4
    beq     .Ldown_done
.Ldown_byte:
    ldrb    r3, [r1, #-1]!
    strb    r3, [ip, #-1]!
    subs    r2, #1
    bne     .Ldown_byte
.Ldown_done:
    bx      lr
    .size memmove, . - memmove

    .section .text.memset, "ax", %progbits
    .global memset
    .type memset, %function
    .thumb_func
memset:
    mov     ip, r0
    uxtb    r1, r1
    cmp     r2, #16
    blo     .Lset_bytes
.Lset_align:
    tst     ip, #3
    beq     .Lset_aligned
    strb    r1, [ip], #1
    subs    r2, #1
    b       .Lset_align
.Lset_aligned:
    orr     r1, r1, r1, lsl #8
    orr     r1, r1, r1, lsl #16
    push    {r4, r5}
    mov     r3, r1
    mov     r4, r1
    mov     r5, r1
    subs    r2, #16
    blo     .Lset_rest
.Lset_block:
    stmia   ip!, {r1, r3-r5}
    subs    r2, #16
    bhs     .Lset_block
.Lset_rest:
    pop     {r4, r5}
    adds    r2, #16
.Lset_bytes:
    cbz     r2, .Lset_done
.Lset_byte:
    strb    r1, [ip], #1
    subs    r2, #1
    bne     .Lset_byte
.Lset_done:
    bx      lr
    .size memset, . - memset
