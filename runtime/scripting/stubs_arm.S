@ Icall thunks for 32-bit ARM (AAPCS with VFP arguments: the PS Vita). See stubs_arm.cpp.
@
@ Each thunk is two ARM instructions, 8 bytes, in a fixed table: thunk i is
@
@     movw r12, #i
@     b    <common entry>
@
@ r12 (ip) is the intra-procedure scratch register, free at a call. The thunk touches nothing else, so the common
@ entry sees the caller's arguments, stack and return address (lr) as they were.
@
@ radical_arm_stub_entry calls radical_arm_stub_called(index, r0, lr), which counts and logs the call and, for an
@ icall that returns a struct through memory, zeroes the buffer r0 points at and returns r0. The entry then returns
@ that in r0 with r1 and d0-d3 zeroed, so integer, 64-bit, float and homogeneous float aggregate (s0-s3, d0-d3)
@ returns all read zero.
@
@ radical_arm_counting_entry saves the argument registers (r0-r3 and d0-d7), calls
@ radical_arm_icall_entered(index, lr, save area), which counts the call and returns the implementation, restores
@ the registers and tail-jumps to it. The implementation then sees the original arguments and returns to the caller
@ itself, so no thunk frame is on the stack while it runs.
@
@ Both entries carry ARM EHABI unwind directives, so libgcc's unwinder (stack traces, C++ exceptions) can walk
@ through them while they are in their calls.

    .syntax unified
    .arm
    .text

    .p2align 2
    .globl radical_arm_stub_entry
    .type radical_arm_stub_entry, %function
radical_arm_stub_entry:
    .fnstart
    push {r4, lr}
    .save {r4, lr}
    mov r2, lr
    mov r1, r0
    mov r0, r12
    bl radical_arm_stub_called
    mov r1, #0
    mov r2, #0
    vmov d0, r2, r2
    vmov d1, r2, r2
    vmov d2, r2, r2
    vmov d3, r2, r2
    pop {r4, pc}
    .fnend
    .size radical_arm_stub_entry, . - radical_arm_stub_entry

    .p2align 2
    .globl radical_arm_counting_entry
    .type radical_arm_counting_entry, %function
radical_arm_counting_entry:
    .fnstart
    @ Six words (8-byte aligned with the 64 bytes of d0-d7: the stack stays 8-aligned for the call).
    push {r0, r1, r2, r3, r4, lr}
    .save {r0, r1, r2, r3, r4, lr}
    vpush {d0-d7}
    .vsave {d0-d7}
    mov r0, r12
    mov r1, lr
    mov r2, sp
    bl radical_arm_icall_entered
    mov r12, r0
    vpop {d0-d7}
    pop {r0, r1, r2, r3, r4, lr}
    bx r12
    .fnend
    .size radical_arm_counting_entry, . - radical_arm_counting_entry

@ RADICAL_ARM_THUNKS thunks of each kind (stubs_arm.cpp checks the count against this).
    .set RADICAL_ARM_THUNKS, 16384

    .p2align 3
    .globl radical_arm_stub_thunks
    .type radical_arm_stub_thunks, %function
radical_arm_stub_thunks:
    .set thunk_index, 0
    .rept RADICAL_ARM_THUNKS
    movw r12, #thunk_index
    b radical_arm_stub_entry
    .set thunk_index, thunk_index + 1
    .endr
    .size radical_arm_stub_thunks, . - radical_arm_stub_thunks

    .p2align 3
    .globl radical_arm_counting_thunks
    .type radical_arm_counting_thunks, %function
radical_arm_counting_thunks:
    .set thunk_index, 0
    .rept RADICAL_ARM_THUNKS
    movw r12, #thunk_index
    b radical_arm_counting_entry
    .set thunk_index, thunk_index + 1
    .endr
    .size radical_arm_counting_thunks, . - radical_arm_counting_thunks

    .section .note.GNU-stack,"",%progbits
