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

	/* The HC15xx cache contract is index based.  Write back the primary
	 * data-cache indices before overwriting the running image.  Otherwise a
	 * dirty line from NuttX can be written back after the uncached copy and
	 * corrupt the incoming loader. */
	li	$t0, 0x80000000
	li	$t1, 0x80004000
1:
	sltu	$t3, $t0, $t1
	beq	$t3, $zero, 2f
	nop
	cache	0x01, 0($t0)
	cache	0x01, 0($t0)
	addiu	$t0, $t0, 16
	b	1b
	nop

2:
	move	$t0, $a0
	move	$t2, $a2
	or	$t0, $t0, $t5
	or	$t2, $t2, $t5

	/* Copy complete words first.  The source is uncached and remains above
	 * the running NuttX image for the entire operation. */
	srl	$t1, $a1, 2
	3:
	beq	$t1, $zero, 4f
	nop
	lw	$t3, 0($t0)
	addiu	$t0, $t0, 4
	addiu	$t1, $t1, -1
	sw	$t3, 0($t2)
	b	3b
	addiu	$t2, $t2, 4


4:
	andi	$t1, $a1, 3
	5:
	beq	$t1, $zero, 6f
	nop
	lbu	$t3, 0($t0)
	addiu	$t0, $t0, 1
	addiu	$t1, $t1, -1
	sb	$t3, 0($t2)
	b	5b
	addiu	$t2, $t2, 1

6:
	/* Invalidate the primary instruction-cache indices after the copy so the
	 * target begins by fetching the new image. */
	li	$t0, 0x80000000
	li	$t1, 0x80004000
	7:
	sltu	$t3, $t0, $t1
	beq	$t3, $zero, 8f
	nop
	cache	0x00, 0($t0)
	cache	0x00, 0($t0)
	addiu	$t0, $t0, 16
	b	7b
	nop

8:
	sync
	move	$a0, $zero
	move	$a1, $zero
	move	$a2, $zero
	move	$a3, $zero
	li	$t9, 0x80001000
	jr	$t9
	nop
	sf2000_boot_handoff_end:
	.end sf2000_boot_handoff_start
