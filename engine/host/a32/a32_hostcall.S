// a32_hostcall(fn, x, v, stack, n, out) (a32_bridge.h): an AAPCS64 call of fn with x0..x7 = x[0..7], d0..d7 = v[0..7] and n 8-byte stack
// arguments from stack[], x8 = x[8] (where a struct over 16 bytes is returned); out[0] = x0, out[1] = d0, out[2] = x1 after it. ELF assembly (the Android host's), as a32_entry.S.
    .text
    .p2align 2
    .globl a32_hostcall
    .type a32_hostcall, %function
a32_hostcall:
    stp x29, x30, [sp, #-48]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    str x21, [sp, #32]
    mov x19, x0                 // fn
    mov x20, x5                 // out
    lsl x21, x4, #3             // the stack arguments' bytes, rounded up to 16
    add x21, x21, #15
    and x21, x21, #0xFFFFFFFFFFFFFFF0
    sub sp, sp, x21
    mov x10, #0
1:  cmp x10, x4
    b.ge 2f
    ldr x11, [x3, x10, lsl #3]
    str x11, [sp, x10, lsl #3]
    add x10, x10, #1
    b 1b
2:  ldp d0, d1, [x2]
    ldp d2, d3, [x2, #16]
    ldp d4, d5, [x2, #32]
    ldp d6, d7, [x2, #48]
    mov x9, x1
    ldr x8, [x9, #64]
    ldp x0, x1, [x9]
    ldp x2, x3, [x9, #16]
    ldp x4, x5, [x9, #32]
    ldp x6, x7, [x9, #48]
    blr x19
    add sp, sp, x21
    str x0, [x20]
    str d0, [x20, #8]
    str x1, [x20, #16]
    ldr x21, [sp, #32]
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #48
    ret
    .size a32_hostcall, . - a32_hostcall

// A32_THUNKS thunks (a32_bridge.h), 8 bytes each: thunk i is mov x9, #i; b a32_thunk_entry, which calls a32_thunk_call(i, {x0..x7}) and returns
// its x0. A function pointer the host calls with up to 8 integer arguments
    .p2align 3
    .globl a32_thunks
    .type a32_thunks, %function
a32_thunks:
    .set i, 0
    .rept 256
    mov x9, #i
    b a32_thunk_entry
    .set i, i + 1
    .endr
    .size a32_thunks, . - a32_thunks
    .p2align 2
    .type a32_thunk_entry, %function
a32_thunk_entry:
    stp x29, x30, [sp, #-80]!
    mov x29, sp
    stp x0, x1, [sp, #16]
    stp x2, x3, [sp, #32]
    stp x4, x5, [sp, #48]
    stp x6, x7, [sp, #64]
    mov x0, x9
    add x1, sp, #16
    bl a32_thunk_call
    ldp x29, x30, [sp], #80
    ret
    .size a32_thunk_entry, . - a32_thunk_entry
    .section .note.GNU-stack, "", %progbits
