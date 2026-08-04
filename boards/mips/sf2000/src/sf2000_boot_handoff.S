/* SPDX-License-Identifier: MIT */

/*
 * This routine is copied to uncached high RAM before it overwrites the
 * running NuttX image.  It deliberately has no calls, globals, or position-
 * dependent branches so it can hand off to any image using the family boot
 * contract.
 *
 * a0: source address in high uncached RAM
 * a1: number of bytes to copy
 * a2: physical cached destination (0x80000200 for ASD, 0x80001000 for BIN)
 * a3: stock-loader $gp required by the vendor ROM filesystem entry points
 */

	.set noreorder
	.set noat
	.set mips32

	.section .text.boot_handoff, "ax"
	.globl sf2000_boot_handoff_start
	.globl sf2000_boot_handoff_end
	.ent sf2000_boot_handoff_start
sf2000_boot_handoff_start:
	li	$t5, 0xa0000000
	li	$t6, 0xa7a10000
	li	$t7, 0x42544844	/* BTHD */
	sw	$t7, 0x40($t6)
	sw	$a1, 0x44($t6)
	sw	$a2, 0x48($t6)
	sw	$a3, 0x58($t6)

	move	$t0, $a0
	move	$t2, $a2
	or	$t0, $t0, $t5
	or	$t2, $t2, $t5

	/* Copy complete words first.  The source is uncached and remains above
	 * the running NuttX image for the entire operation. */
	srl	$t1, $a1, 2
	1:
	beq	$t1, $zero, 2f
	nop
	lw	$t3, 0($t0)
	addiu	$t0, $t0, 4
	addiu	$t1, $t1, -1
	sw	$t3, 0($t2)
	b	1b
	addiu	$t2, $t2, 4

2:
	andi	$t1, $a1, 3
	3:
	beq	$t1, $zero, 4f
	nop
	lbu	$t3, 0($t0)
	addiu	$t0, $t0, 1
	addiu	$t1, $t1, -1
	sb	$t3, 0($t2)
	b	3b
	addiu	$t2, $t2, 1

4:
	li	$t7, 0x434f5059	/* COPY */
	sw	$t7, 0x4c($t6)

	/* The copy deliberately uses KSEG1.  Discard every old cached alias in
	 * the destination range without writing it back: a write-back operation
	 * here can restore NuttX bytes over the newly copied image.  This is the
	 * same hit-invalidate sequence used by the physical stock-to-NuttX
	 * handoff.  The former 16 KiB index sweep did not reliably cover both
	 * ways of the HC15xx 32 KiB D-cache. */
	move	$t0, $a2
	addu	$t1, $a2, $a1
	addiu	$t1, $t1, 15
	li	$t2, -16
	and	$t1, $t1, $t2
5:
	sltu	$t3, $t0, $t1
	beq	$t3, $zero, 6f
	nop
	cache	0x11, 0($t0)
	cache	0x10, 0($t0)
	addiu	$t0, $t0, 16
	b	5b
	nop

6:
	sync
	li	$t7, 0x43414348	/* CACH */
	sw	$t7, 0x50($t6)
	move	$a0, $zero
	move	$a1, $zero
	move	$a2, $zero
	move	$gp, $a3
	move	$a3, $zero
	li	$t7, 0x4a554d50	/* JUMP */
	sw	$t7, 0x54($t6)
	li	$t9, 0x80001000
	jr	$t9
	nop
	sf2000_boot_handoff_end:
	.end sf2000_boot_handoff_start
