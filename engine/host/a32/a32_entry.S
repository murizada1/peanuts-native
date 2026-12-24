// Entering and leaving translated a32 code (AArch64, ELF). The register map is packer/a32/regmap.py: guest r0-r14 in
// w0-w14, guest NZCV in NZCV, x28 = the a32_ctx. Translated code clobbers x0-x17 and x22-x24 and holds x26-x28, all
// of which the C caller of a32_enter may keep things in (x19-x28 are callee-saved), so a32_enter saves x19-x30, d8-d15
// and FPCR, and the exit stub restores them from the frame whose address it finds in the ctx.
#include "a32_ctx.h"

    .text
    .p2align 2
    .global a32_enter
    .type a32_enter, %function
a32_enter:                          // x0 = a32_ctx *, x1 = host address of the translation to run
    sub     sp, sp, #176
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    stp     d8, d9, [sp, #96]
    stp     d10, d11, [sp, #112]
    stp     d12, d13, [sp, #128]
    stp     d14, d15, [sp, #144]
    mrs     x9, fpcr
    str     x9, [sp, #160]
    mov     x9, sp
    str     x9, [x0, #A32_CTX_HOST_SP]
    mov     x28, x0
    mov     x16, x1
    ldr     w9, [x28, #A32_CTX_FPSCR]
    and     w9, w9, #0x07C00000     // FPSCR's mode bits (AHP, DN, FZ, RMode) sit where FPCR has them
    msr     fpcr, x9
    ldr     w9, [x28, #A32_CTX_NZCV]
    msr     nzcv, x9
    ldp     w0, w1, [x28, #0]
    ldp     w2, w3, [x28, #8]
    ldp     w4, w5, [x28, #16]
    ldp     w6, w7, [x28, #24]
    ldp     w8, w9, [x28, #32]
    ldp     w10, w11, [x28, #40]
    ldp     w12, w13, [x28, #48]
    ldr     w14, [x28, #56]
    adrp    x26, a32_index
    add     x26, x26, :lo12:a32_index
    br      x16
    .size a32_enter, . - a32_enter

    .global a32_jump_stub
    .type a32_jump_stub, %function
a32_jump_stub:                      // from a translation's second veneer: goes on at guest address w15. Guest registers and NZCV are live; w16, w17 and w22 are scratch
    lsr     w16, w15, #16
    add     x16, x26, x16, lsl #4   // a32_page
    ldp     x16, x17, [x16]
    tbnz    w15, #0, 2f
    cbz     x16, 1f
    ubfx    w22, w15, #2, #14
    ldr     w22, [x16, x22, lsl #2]
    cbz     w22, 1f
    add     x17, x17, x22
    br      x17
1:  mov     w16, #A32_EXIT_LOOKUP
    b       3f
2:  cbz     x16, 4f                 // a Thumb address: its word's entry when that is a Thumb one (bit 31)
    ubfx    w22, w15, #2, #14
    ldr     w22, [x16, x22, lsl #2]
    tbz     w22, #31, 4f
    and     w22, w22, #0x7fffffff
    add     x17, x17, x22
    br      x17
4:  mov     w16, #A32_EXIT_THUMB
3:  str     w15, [x28, #A32_CTX_NEXT_PC]
    str     w16, [x28, #A32_CTX_EXIT_REASON]
    str     wzr, [x28, #A32_CTX_EXIT_ARG]
    clrex                           // as T.exit (packer/a32/translate.py)
    b       a32_exit_stub
    .size a32_jump_stub, . - a32_jump_stub

    .global a32_exit_stub
    .type a32_exit_stub, %function
a32_exit_stub:                      // from a translation's veneer; next_pc, exit_reason and exit_arg are already in the ctx
    stp     w0, w1, [x28, #0]
    stp     w2, w3, [x28, #8]
    stp     w4, w5, [x28, #16]
    stp     w6, w7, [x28, #24]
    stp     w8, w9, [x28, #32]
    stp     w10, w11, [x28, #40]
    stp     w12, w13, [x28, #48]
    str     w14, [x28, #56]
    mrs     x9, nzcv
    str     w9, [x28, #A32_CTX_NZCV]
    ldr     x9, [x28, #A32_CTX_HOST_SP]
    mov     sp, x9
    ldr     x9, [sp, #160]
    msr     fpcr, x9
    ldp     x19, x20, [sp, #0]
    ldp     x21, x22, [sp, #16]
    ldp     x23, x24, [sp, #32]
    ldp     x25, x26, [sp, #48]
    ldp     x27, x28, [sp, #64]
    ldp     x29, x30, [sp, #80]
    ldp     d8, d9, [sp, #96]
    ldp     d10, d11, [sp, #112]
    ldp     d12, d13, [sp, #128]
    ldp     d14, d15, [sp, #144]
    add     sp, sp, #176
    ret
    .size a32_exit_stub, . - a32_exit_stub
