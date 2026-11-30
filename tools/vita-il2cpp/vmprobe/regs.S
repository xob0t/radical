@ The VM thread probe's mutators (vmprobe.c): threads whose registers and stores the collector checks.
@ Every function keeps sp 8-byte aligned at its calls (AAPCS): 9 pushed core registers, 8 VFP registers and a
@ 12-byte frame make 112 bytes.
	.syntax unified
	.arch armv7-a
	.fpu neon
	.thumb

@ The known values: r<k> = 0xC0000000 | k << 8 | k, d<n> = (0xD2000000 | n << 8 | n) << 32 | (0xD1000000 | n << 8 | n).
	.macro seed_vfp
	.irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	ldr r0, =(0xD1000000 | (\n << 8) | \n)
	ldr r1, =(0xD2000000 | (\n << 8) | \n)
	vmov d\n, r0, r1
	.endr
	.endm

	.macro seed_core first
	.irp k, 0,1,2,3,4,5,6,7,8,9,10,11,12
	.if \k >= \first
	ldr r\k, =(0xC0000000 | (\k << 8) | \k)
	.endif
	.endr
	.endm

@ ---- int probe_allregs_spin(void) ----
@ Seeds r0-r12 and d0-d31, then spins on `ldr pc, [sp]`: the slot at sp holds probe_allregs_loop's address, so the loop
@ writes no register at all and any interruption finds every register at its known value. The slot's address goes to
@ probe_allregs_slot before the seeding; the collector ends the loop by storing probe_allregs_exit there.
	.global probe_allregs_spin
	.type probe_allregs_spin, %function
	.thumb_func
probe_allregs_spin:
	push {r4-r11, lr}
	vpush {d8-d15}
	sub sp, sp, #12
	ldr r0, =probe_allregs_loop
	str r0, [sp]
	ldr r1, =probe_allregs_slot
	mov r2, sp
	str r2, [r1]
	seed_vfp
	seed_core 0
	.global probe_allregs_loop
	.type probe_allregs_loop, %function
	.thumb_func
probe_allregs_loop:
	ldr pc, [sp]
	.global probe_allregs_exit
	.type probe_allregs_exit, %function
	.thumb_func
probe_allregs_exit:
	add sp, sp, #12
	vpop {d8-d15}
	movs r0, #0
	pop {r4-r11, pc}
	.size probe_allregs_spin, .-probe_allregs_spin
	.ltorg

@ ---- int probe_wait_allregs(SceUID sema) ----
@ Seeds d0-d31 and r3-r12 (r0-r2 carry the arguments), then sceKernelWaitSema(sema, 1, NULL).
	.global probe_wait_allregs
	.type probe_wait_allregs, %function
	.thumb_func
probe_wait_allregs:
	push {r4-r11, lr}
	vpush {d8-d15}
	sub sp, sp, #12
	str r0, [sp]
	seed_vfp
	seed_core 3
	ldr r0, [sp]
	movs r1, #1
	movs r2, #0
	bl sceKernelWaitSema
	add sp, sp, #12
	vpop {d8-d15}
	movs r0, #0
	pop {r4-r11, pc}
	.size probe_wait_allregs, .-probe_wait_allregs
	.ltorg

@ ---- void probe_vfp_scribble(void) ----
@ Fills d0-d31 with 0xEEEEEEEE words; d8-d15 are restored before it returns, the others stay scribbled. Run by a
@ higher-priority thread on the spinner's core, so the kernel has to switch VFP contexts under it.
	.global probe_vfp_scribble
	.type probe_vfp_scribble, %function
	.thumb_func
probe_vfp_scribble:
	vpush {d8-d15}
	ldr r0, =0xEEEEEEEE
	.irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	vmov d\n, r0, r0
	.endr
	vpop {d8-d15}
	bx lr
	.size probe_vfp_scribble, .-probe_vfp_scribble
	.ltorg

@ ---- int probe_order_loop(volatile unsigned *heap, unsigned *filler) ----
@ The ordering test's mutator. Each round, with no barrier anywhere: r7 = r4 + 1; eight stores to eight other cache
@ lines (filler), so the store buffer is busy; r7 to the stack slot at sp; r7 to *heap; r7 to r4. So whenever the
@ thread is stopped, memory holds at least r4, and the pc says exactly what it must hold (vmprobe.c, order_expect).
@ The slot's address goes to probe_order_slot and probe_order_ready is set before the loop; it returns once
@ probe_order_stop is nonzero.
	.global probe_order_loop
	.type probe_order_loop, %function
	.thumb_func
probe_order_loop:
	push {r4-r11, lr}
	vpush {d8-d15}
	sub sp, sp, #12
	mov r5, r0
	mov r8, r1
	movs r4, #0
	movs r7, #0
	str r4, [sp]
	str r4, [r5]
	ldr r1, =probe_order_slot
	mov r2, sp
	str r2, [r1]
	ldr r1, =probe_order_ready
	movs r2, #1
	str r2, [r1]
	ldr r6, =probe_order_stop
1:	ldr r0, [r6]
	cbnz r0, 2f
	adds r7, r4, #1
	str r7, [r8, #0]
	str r7, [r8, #32]
	str r7, [r8, #64]
	str r7, [r8, #96]
	str r7, [r8, #128]
	str r7, [r8, #160]
	str r7, [r8, #192]
	str r7, [r8, #224]
	.global probe_order_at_stack
probe_order_at_stack:
	str r7, [sp]
	.global probe_order_at_heap
probe_order_at_heap:
	str r7, [r5]
	.global probe_order_at_reg
probe_order_at_reg:
	mov r4, r7
	.global probe_order_at_branch
probe_order_at_branch:
	b 1b
2:	add sp, sp, #12
	vpop {d8-d15}
	movs r0, #0
	pop {r4-r11, pc}
	.global probe_order_end
probe_order_end:
	.size probe_order_loop, .-probe_order_loop
	.ltorg
