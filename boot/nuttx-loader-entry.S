/* SPDX-License-Identifier: MIT */

	.set noreorder
	.set noat
	.set mips32

	.section .text.start, "ax"
	.globl _start
	.ent _start
_start:
	/* Keep the transient loader stack below the persistent recovery range. */
	li	$sp, 0x879f0000
	jal	nuttx_loader_main
	nop

1:
	b	1b
	nop
	.end _start

	/*
	 * This routine is copied to uncached high RAM before it replaces the
	 * low-RAM loader with the NuttX image.  It must be position independent:
	 * all branches are local and all hardware addresses are explicit.
	 */
	.section .text.handoff, "ax"
	.set noreorder
	.set noat
	.set mips32
	.globl nuttx_payload_handoff_start
	.globl nuttx_payload_handoff_end
	.ent nuttx_payload_handoff_start
nuttx_payload_handoff_start:
	/* Read the embedded payload through its uncached KSEG1 alias. */
	lui	$t5, 0x2000
	or	$t0, $a0, $t5
	srl	$t1, $a1, 2
	li	$t2, 0xa0001000
1:
	beq	$t1, $zero, 2f
	nop
	lw	$t3, 0($t0)
	addiu	$t0, $t0, 4
	addiu	$t1, $t1, -1
	sw	$t3, 0($t2)
	addiu	$t2, $t2, 4
	b	1b
	nop

2:
	/* The raw image is normally word-aligned; keep the loader correct if
	 * that invariant changes in a future NuttX build. */
	andi	$t1, $a1, 3
	beq	$t1, $zero, 3f
	nop
	lbu	$t3, 0($t0)
	addiu	$t0, $t0, 1
	addiu	$t1, $t1, -1
	sb	$t3, 0($t2)
	addiu	$t2, $t2, 1
	b	2b
	nop

3:
	/* Retain the handoff stage if the next image fails before NuttX logs. */
	li	$t6, 0xa6820000
	li	$t7, 0x48414e44
	sw	$t7, 0x20($t6)

	/* Make the uncached writes visible and invalidate the KSEG0 aliases.
	 *
	 * Do not use cache 0x15 (write-back/invalidate) here.  The loader and the
	 * incoming NuttX image intentionally overlap at 0x80001000.  A dirty
	 * loader D-cache line would otherwise be written back over the freshly
	 * copied NuttX text before the first instruction fetch. */
#ifndef NUTTX_LOADER_SKIP_CACHE_OPS
	li	$t0, 0x80001000
	/* Invalidate exactly the destination image.  The source address is in the
	 * loader's high-RAM payload section and is unrelated to the cache range at
	 * which the new image will execute; using a0 here made the sweep endpoint
	 * depend on the loader layout instead of the payload size. The final bound
	 * is rounded up to the enclosing 16-byte cache line deliberately. */
	addu	$t1, $t0, $a1
	addiu	$t1, $t1, 15
	li	$t2, -16
	and	$t1, $t1, $t2
4:
	sltu	$t3, $t0, $t1
	beq	$t3, $zero, 5f
	nop
	cache	0x11, 0($t0)
	cache	0x10, 0($t0)
	addiu	$t0, $t0, 16
	b	4b
	nop

5:
	sync
#endif
	li	$t6, 0xa6820000
	li	$t7, 0x43414348
	sw	$t7, 0x24($t6)
	/* NuttX's reset entry does not take arguments. */
	move	$a0, $zero
	move	$a1, $zero
	move	$a2, $zero
	move	$a3, $zero
	li	$t6, 0xa6820000
	li	$t7, 0x4a554d50
	sw	$t7, 0x28($t6)
	li	$t9, 0x80001000
	jr	$t9
	nop
	nuttx_payload_handoff_end:
	.end nuttx_payload_handoff_start
