// One whole block of ChaCha20. The compiler keeps moving the 16 words of the state between registers and
// memory, which takes longer than the work itself. Here only the third row's words take turns in r8 and r9.

    .syntax unified
    .thumb

// b and d are kept turned, to the left by RB and RD bits, as the processor can turn a word back at no
// cost while it uses it.
.macro quarter a, b, c, d
    .set    rb, RB
    .set    rd, RD
    half    \a, \b, \c, \d, 16, 12
    half    \a, \b, \c, \d, 8, 7
.endm

.macro half a, b, c, d, first, second
    turned  add, \a, \b, rb
    turned  eor, \d, \a, ((32 - rd) & 31)
    .set    rd, (rd - \first) & 31
    turned  add, \c, \d, rd
    turned  eor, \b, \c, ((32 - rb) & 31)
    .set    rb, (rb - \second) & 31
.endm

.macro turned op, to, from, bits
    .if     (\bits)
    \op     \to, \to, \from, ror #(\bits)
    .else
    \op     \to, \to, \from
    .endif
.endm

.macro double_round
    quarter r0, r4, r8, r10
    quarter r1, r5, r9, r11
    strd    r8, r9, [sp, #32]
    ldrd    r8, r9, [sp, #40]
    quarter r2, r6, r8, r12
    quarter r3, r7, r9, lr
    .set    RB, rb
    .set    RD, rd
    quarter r0, r5, r8, lr
    quarter r1, r6, r9, r10
    strd    r8, r9, [sp, #40]
    ldrd    r8, r9, [sp, #32]
    quarter r2, r7, r8, r11
    quarter r3, r4, r9, r12
    .set    RB, rb
    .set    RD, rd
.endm

// void chacha20_block(unsigned char *out, const unsigned char *in, const uint32_t state[16])
    .section .text.chacha20_block, "ax", %progbits
    .global chacha20_block
    .type chacha20_block, %function
    .thumb_func
chacha20_block:
    push    {r0-r2, r4-r11, lr}
    sub     sp, #72
    add     r12, r2, #32
    ldmia   r12, {r4-r11}
    add     r12, sp, #32
    stmia   r12, {r4-r7}
    mov     r12, r10
    mov     lr, r11
    mov     r10, r8
    mov     r11, r9
    movs    r3, #5
    str     r3, [sp, #64]
    ldmia   r2, {r0-r7}
    ldrd    r8, r9, [sp, #32]
    .set    RB, 0
    .set    RD, 0
.Lrounds:
    double_round
    double_round
    .if     RD
    .error  "the fourth row is not back in place"
    .endif
    ror     r4, r4, #RB
    ror     r5, r5, #RB
    ror     r6, r6, #RB
    ror     r7, r7, #RB
    str     r9, [sp, #36]
    ldr     r9, [sp, #64]
    subs    r9, #1
    str     r9, [sp, #64]
    ldr     r9, [sp, #36]
    bne     .Lrounds

    stmia   sp, {r0-r7}
    strd    r8, r9, [sp, #32]
    strd    r10, r11, [sp, #48]
    strd    r12, lr, [sp, #56]
    ldrd    r12, lr, [sp, #72]
    ldr     r11, [sp, #80]
    mov     r10, sp
    movs    r9, #4
.Lrow:
    ldmia   r10!, {r0-r3}
    ldmia   r11!, {r4-r7}
    add     r0, r4
    add     r1, r5
    add     r2, r6
    add     r3, r7
    // one at a time, as only these instructions may read and write words that are not aligned
    ldr     r4, [lr], #4
    ldr     r5, [lr], #4
    ldr     r6, [lr], #4
    ldr     r7, [lr], #4
    eor     r0, r4
    eor     r1, r5
    eor     r2, r6
    eor     r3, r7
    str     r0, [r12], #4
    str     r1, [r12], #4
    str     r2, [r12], #4
    str     r3, [r12], #4
    subs    r9, #1
    bne     .Lrow
    add     sp, #84
    pop     {r4-r11, pc}
    .size chacha20_block, . - chacha20_block
