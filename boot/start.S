	.arch armv5te
	.syntax unified
	.arm
	.section .text._start,"ax",%progbits
	.global _start
_start:
	@ Enter SVC mode with IRQ and FIQ disabled
	msr	cpsr_c, #0xd3

	@ Invalidate D-cache WITHOUT cleaning on entry: readbin already called
	@ clean_dcache() + invalidate_icache() before jumping to 0x04000000, so
	@ clean+invalidate here can only risk flushing stale lines over the Image.
	@ Clear M/A/C/I bits in CP15 c1 before invalidating caches & TLB.
	mrc	p15, 0, r0, c1, c0, #0
	bic	r0, r0, #0x0007			@ clear M (MMU), A (align fault), and C (D-cache)
	bic	r0, r0, #0x1000			@ clear I (I-cache)
	mcr	p15, 0, r0, c1, c0, #0
	mov	r0, #0
	mcr	p15, 0, r0, c7, c6, #0		@ invalidate entire D-cache
	mcr	p15, 0, r0, c7, c10, #4		@ drain write buffer
	mcr	p15, 0, r0, c7, c5, #0		@ invalidate I-cache
	mcr	p15, 0, r0, c8, c7, #0		@ invalidate unified TLB (Rd SBZ)

	@ Temporary stack in SC6531E internal SRAM (0x40008FF0)
	ldr	sp, =SRAM_STACK

	@ Zero .bss
	ldr	r0, =__bss_start
	ldr	r1, =__bss_end
	mov	r2, #0
2:	cmp	r0, r1
	strlo	r2, [r0], #4
	blo	2b

	@ Jump to C loader (returns Linux Image physical address in r0)
	bl	boot_main
	mov	r4, r0

	@ Full ARM926EJ-S handoff cleanup before jumping to Linux Image:
	@   - SVC mode, IRQ & FIQ disabled (0xd3)
	@   - D-cache cleaned & invalidated, write buffer drained
	@   - I-cache invalidated, MMU & caches disabled, TLB invalidated
	@   - r0 = 0, r1 = 0xffffffff, r2 = 0x04366000 (DTB)
	msr	cpsr_c, #0xd3
3:	mrc	p15, 0, apsr_nzcv, c7, c14, #3	@ test, clean and invalidate D-cache
	bne	3b
	mrc	p15, 0, r0, c1, c0, #0
	bic	r0, r0, #0x0007			@ clear M (MMU), A (align fault), and C (D-cache)
	bic	r0, r0, #0x1000			@ clear I (I-cache)
	mcr	p15, 0, r0, c1, c0, #0
	mov	r0, #0
	mcr	p15, 0, r0, c7, c10, #4		@ drain write buffer
	mcr	p15, 0, r0, c7, c5, #0		@ invalidate I-cache
	mcr	p15, 0, r0, c8, c7, #0		@ invalidate unified TLB (Rd SBZ)

	bl	boot_get_dtb
	mov	r2, r0				@ r2 = 0x04366000 (DTB)
	mov	r0, #0				@ r0 = 0
	mvn	r1, #0				@ r1 = 0xffffffff
	bx	r4

	.global clean_dcache
clean_dcache:
4:	mrc	p15, 0, apsr_nzcv, c7, c10, #3	@ test and clean D-cache
	bne	4b
	mov	r0, #0
	mcr	p15, 0, r0, c7, c10, #4		@ drain write buffer
	bx	lr

	.ltorg
