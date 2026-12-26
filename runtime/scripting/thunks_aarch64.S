// AAPCS64. Each 8-byte entry carries its icall number in the scratch register x16.
.text
.p2align 4
.macro table name, handler
.global \name
.type \name, %function
\name:
    .cfi_startproc
.set idx, 0
.rept 16384
    mov x16, #idx
    b \handler
.set idx, idx+1
.endr
.endm

table radical_a64_stubs, .Lstub
.Lstub:
    stp x29, x30, [sp, #-16]!
    .cfi_def_cfa_offset 16
    .cfi_offset x29, -16
    .cfi_offset x30, -8
    mov x29, sp
    mov x3, x8
    mov x2, x30
    mov x1, x0
    mov x0, x16
    bl radical_a64_stub
    mov x1, xzr
    movi v0.16b, #0
    movi v1.16b, #0
    movi v2.16b, #0
    movi v3.16b, #0
    ldp x29, x30, [sp], #16
    .cfi_restore x29
    .cfi_restore x30
    .cfi_def_cfa_offset 0
    ret
    .cfi_endproc
.size radical_a64_stubs, .-radical_a64_stubs

table radical_a64_counters, .Lcount
.Lcount:
    // Preserve all argument registers, the indirect result address and the original stack arguments.
    stp x29, x30, [sp, #-224]!
    .cfi_def_cfa_offset 224
    .cfi_offset x29, -224
    .cfi_offset x30, -216
    mov x29, sp
    stp x0, x1, [sp, #16]
    stp x2, x3, [sp, #32]
    stp x4, x5, [sp, #48]
    stp x6, x7, [sp, #64]
    str x8, [sp, #80]
    stp q0, q1, [sp, #96]
    stp q2, q3, [sp, #128]
    stp q4, q5, [sp, #160]
    stp q6, q7, [sp, #192]
    mov x0, x16
    mov x1, x30
    bl radical_a64_count
    mov x16, x0
    ldp q6, q7, [sp, #192]
    ldp q4, q5, [sp, #160]
    ldp q2, q3, [sp, #128]
    ldp q0, q1, [sp, #96]
    ldr x8, [sp, #80]
    ldp x6, x7, [sp, #64]
    ldp x4, x5, [sp, #48]
    ldp x2, x3, [sp, #32]
    ldp x0, x1, [sp, #16]
    ldp x29, x30, [sp], #224
    .cfi_restore x29
    .cfi_restore x30
    .cfi_def_cfa_offset 0
    br x16
    .cfi_endproc
.size radical_a64_counters, .-radical_a64_counters
