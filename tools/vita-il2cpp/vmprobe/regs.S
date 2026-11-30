@ Threads that hold known values in r4-r11 and d8-d15 while they spin or wait, for the VM thread probe.
	.syntax unified
	.arch armv7-a
	.fpu neon
	.thumb

	.macro load_known
	ldr r4, =0x44444444
	ldr r5, =0x55555555
	ldr r6, =0x66666666
	ldr r7, =0x77777777
	ldr r8, =0x88888888
	ldr r9, =0x99999999
	ldr r10, =0xAAAAAAAA
	ldr r11, =0xBBBBBBBB
	vmov d8, r4, r5
	vmov d9, r5, r6
	vmov d10, r6, r7
	vmov d11, r7, r8
	vmov d12, r8, r9
	vmov d13, r9, r10
	vmov d14, r10, r11
	vmov d15, r11, r4
	.endm

@ int probe_spin_regs(SceSize, void *): sets probe_spin_ready, spins until probe_spin_stop.
	.global probe_spin_regs
	.type probe_spin_regs, %function
	.thumb_func
probe_spin_regs:
	push {r4-r11, lr}
	vpush {d8-d15}
	load_known
	ldr r1, =probe_spin_ready
	movs r0, #1
	str r0, [r1]
	ldr r1, =probe_spin_stop
	ldr r2, =probe_spin_count
1:	ldr r3, [r2]
	adds r3, r3, #1
	str r3, [r2]
	ldr r0, [r1]
	cmp r0, #0
	beq 1b
	vpop {d8-d15}
	movs r0, #0
	pop {r4-r11, pc}
	.size probe_spin_regs, .-probe_spin_regs

@ int probe_wait_regs(SceSize, void *): loads the known values, then waits on probe_sema (sceKernelWaitSema).
	.global probe_wait_regs
	.type probe_wait_regs, %function
	.thumb_func
probe_wait_regs:
	push {r4-r11, lr}
	vpush {d8-d15}
	load_known
	ldr r0, =probe_sema
	ldr r0, [r0]
	movs r1, #1
	movs r2, #0
	bl sceKernelWaitSema
	vpop {d8-d15}
	movs r0, #0
	pop {r4-r11, pc}
	.size probe_wait_regs, .-probe_wait_regs
	.ltorg
