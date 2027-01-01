	.arch armv5te
	.syntax unified
	.arm
	.section .text.start,"ax",%progbits
	.global _start
_start:
	ldr	r0, [sp]		@ argc
	add	r1, sp, #4		@ argv
	add	r2, r1, r0, lsl #2
	add	r2, r2, #4		@ envp
	bic	sp, sp, #7		@ 8-byte stack alignment for EABI
	bl	cmain
	mov	r7, #1			@ __NR_exit
	svc	#0

	.global sys
sys:
	push	{r4-r7, lr}
	mov	r7, r0
	mov	r0, r1
	mov	r1, r2
	mov	r2, r3
	ldr	r3, [sp, #20]
	ldr	r4, [sp, #24]
	ldr	r5, [sp, #28]
	svc	#0
	pop	{r4-r7, pc}

	.global vfork
vfork:
	mov	r3, r7			@ child shares parent stack: no pushes!
	mov	r7, #190		@ __NR_vfork
	svc	#0
	mov	r7, r3
	bx	lr
