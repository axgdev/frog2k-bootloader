/* SPDX-License-Identifier: MIT */

/*
 * This routine is copied to cached high RAM before it overwrites the
 * running NuttX image.  It has no globals or position-dependent branches;
 * its only call is the fixed vendor ROM cache routine used by family
 * fastboot implementations.
 *
 * a0: source address in the high cached fastboot stage (0x87000000)
 * a1: number of bytes to copy
 * a2: physical cached destination (0x80000200 for ASD, 0x80001000 for BIN)
 * a3: stock-loader $gp preserved for the ambient vendor ABI
 */

	.set noreorder
	.set noat
	.set mips32

	.equ SF2000_BOOT_EXCEPTION_OFFSET, sf2000_boot_exception_vector - sf2000_boot_handoff_start
	.equ SF2000_BOOT_EXCEPTION_BYTES, sf2000_boot_exception_end - sf2000_boot_exception_vector

	.section .text.boot_handoff, "ax"
	.globl sf2000_boot_handoff_start
	.globl sf2000_boot_handoff_end
	.ent sf2000_boot_handoff_start
sf2000_boot_handoff_start:
	li	$t6, 0xa6820000
	sw	$zero, 0x6c($t6)
	li	$t7, 0x42544844	/* BTHD */
	sw	$t7, 0x40($t6)
	sw	$a1, 0x44($t6)
	sw	$a2, 0x48($t6)
	sw	$a3, 0x58($t6)
	/* Memory-ownership facts consumed by the QEMU handoff oracle.  These are
	 * the cached virtual addresses used by the vendor fastboot stage. */
	sw	$a0, 0x70($t6)
	li	$t7, 0x87ff7000
	sw	$t7, 0x74($t6)
	li	$t7, 0x87fe0000
	sw	$t7, 0x78($t6)
	move	$s0, $a0
	move	$s1, $a1
	move	$s2, $a2
	move	$s3, $a3

	move	$t0, $a0
	move	$t2, $a2

	/* The source is already the cached fastboot stage.  Copy to KSEG0 exactly
	 * like Unifrog fastboot stage-1; the vendor cache routine then writes the
	 * selected image back and makes its aliases visible. */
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

	/* Record both the cached destination and staged source entry words.  They
	 * survive a failed target boot and distinguish a bad copy from a cache or
	 * post-entry failure on physical devices without UART. */
	li	$t0, 0x80001000
	lw	$t7, 0($t0)
	sw	$t7, 0x5c($t6)
	lw	$t7, 4($t0)
	sw	$t7, 0x60($t6)
	subu	$t1, $t0, $s2
	addu	$t1, $s0, $t1
	lw	$t7, 0($t1)
	sw	$t7, 0x64($t6)
	lw	$t7, 4($t1)
	sw	$t7, 0x68($t6)

	/* The complete fastboot stage contains the stock GP and FatFs object.
	 * Restore the exact pre-NuttX object only after the selected image has
	 * been copied out of the stage; restoring it earlier would overwrite the
	 * source bytes of a large ASD.  The backup is below the fastboot stage
	 * and survives the copy. */
	li	$t0, 0xa6824000
	li	$t1, 0xa7f02000
	li	$t2, 147
	5:
	lw	$t7, 0($t0)
	sw	$t7, 0($t1)
	addiu	$t0, $t0, 4
	addiu	$t1, $t1, 4
	addiu	$t2, $t2, -1
	bne	$t2, $zero, 5b
	nop
	li	$t0, 0xa7f01800
	sw	$s3, 0($t0)
	li	$t7, 0x56414249	/* VABI: vendor state restored */
	sw	$t7, 0x7c($t6)

	/* Run with the same high stack and invoke the same ROM cache contract used
	 * by Unifrog fastboot after its cached payload copy.  The handoff itself
	 * is above the destination and remains resident while the low image is
	 * flushed. */
	li	$sp, 0x87fff000
	move	$a0, $s2
	move	$a1, $s1
	move	$gp, $s3
	li	$t9, 0x810032f4
	jalr	$t9
	nop

	sync
	li	$t6, 0xa6820000
	li	$t7, 0x52464c55	/* RFLU: ROM flush returned */
	sw	$t7, 0x6c($t6)
	li	$t7, 0x43414348	/* CACH */
	sw	$t7, 0x50($t6)
	/* Retain the CPU state inherited from NuttX.  Stock ASD images enter
	 * through the vendor warm-boot ABI and must receive that state unchanged;
	 * generic Linux/NuttX images get the deterministic state and retained
	 * exception vectors used by the direct-entry contract below. */
	mfc0	$t7, $12
	sw	$t7, 0x88($t6)
	mfc0	$t7, $13
	sw	$t7, 0x8c($t6)
	mfc0	$t7, $14
	sw	$t7, 0x90($t6)
	mfc0	$t7, $8
	sw	$t7, 0x94($t6)
	li	$t0, 0xa6820000
	lw	$s4, 0xd8($t0)
	bne	$s4, $zero, 10f
	nop
	mtc0	$zero, $12
	nop
	nop
	nop
	li	$t7, 0x53544154	/* STAT: target status is deterministic */
	sw	$t7, 0x98($t6)

	/* A fault before the incoming image reaches its C entry must survive a
	 * quick powercycle.  NuttX normally installs its vector window at the
	 * ROM-selected EBase (0x81002000), while a clean boot can use 0x80000000.
	 * Install the same minimal retained handler at both general-exception
	 * locations through KSEG1, then invalidate their cached instruction lines.
	 * The handler uses only k0/k1 and never calls into the image being replaced. */
	li	$t0, 0x80000180
	cache	0x11, 0($t0)
	li	$t0, 0x81002180
	cache	0x11, 0($t0)
	li	$t0, 0x87ff7000
	addiu	$t0, $t0, SF2000_BOOT_EXCEPTION_OFFSET
	li	$t1, SF2000_BOOT_EXCEPTION_BYTES
	li	$t2, 0xa1000180
	li	$t3, 0xa1002180
	6:
	beq	$t1, $zero, 7f
	nop
	lw	$t7, 0($t0)
	sw	$t7, 0($t2)
	sw	$t7, 0($t3)
	addiu	$t0, $t0, 4
	addiu	$t2, $t2, 4
	addiu	$t3, $t3, 4
	b	6b
	addiu	$t1, $t1, -4
	7:
	sync
	li	$t0, 0x80000180
	cache	0x10, 0($t0)
	li	$t0, 0x81002180
	cache	0x10, 0($t0)
	sync
	li	$t6, 0xa6820000
	li	$t7, 0x56454354	/* VECT: retained exception vectors installed */
	sw	$t7, 0x9c($t6)
	10:
	li	$t6, 0xa6820000
	li	$t7, 0x53544b50	/* STKP: stock state preserved */
	bne	$s4, $zero, 11f
	nop
	li	$t7, 0x53544b47	/* STKG: generic state normalized */
	11:
	sw	$t7, 0xe8($t6)
	/* The ROM routine is a data-cache writeback helper.  A resident NuttX
	 * image has already executed from the low KSEG0 addresses which the
	 * selected image is about to reuse, so a D-cache flush alone is not a
	 * sufficient instruction-fetch boundary on the physical HC15xx cache.
	 *
	 * Keep the two phases separate.  The vendor fastboot implementation and
	 * the Linux loader first sweep both D-cache ways, execute SYNC, and only
	 * then sweep both I-cache ways.  Interleaving the operations by index is
	 * not equivalent on the HC15xx: an I-cache invalidate can run before the
	 * corresponding dirty D-cache line has completed its writeback. */
	li	$t7, 0x44434247	/* DCBG: data-cache cleanup begins */
	sw	$t7, 0xc8($t6)
	li	$t0, 0x80000000
	li	$t1, 0x80004000
	5:
	cache	0x01, 0($t0)	/* Index_Writeback_Inv_D, way 0 */
	cache	0x01, 0($t0)	/* Index_Writeback_Inv_D, way 1 */
	addiu	$t0, $t0, 16
	sltu	$t2, $t0, $t1
	bne	$t2, $zero, 5b
	nop
	sync
	li	$t6, 0xa6820000
	li	$t7, 0x44434f4b	/* DCOK: data-cache cleanup complete */
	sw	$t7, 0xcc($t6)
	li	$t7, 0x49434247	/* ICBG: instruction-cache cleanup begins */
	sw	$t7, 0x80($t6)
	li	$t0, 0x80000000
	li	$t1, 0x80004000
	6:
	cache	0x00, 0($t0)	/* Index_Invalidate_I, way 0 */
	cache	0x00, 0($t0)	/* Index_Invalidate_I, way 1 */
	addiu	$t0, $t0, 16
	sltu	$t2, $t0, $t1
	bne	$t2, $zero, 6b
	nop
	sync
	nop
	nop
	nop
	nop
	nop
	li	$t7, 0x49434f4b	/* ICOK: instruction-cache cleanup complete */
	sw	$t7, 0x84($t6)
	move	$a0, $zero
	move	$a1, $zero
	move	$a2, $zero
	/* The vendor GP was captured before staging because its retained address
	 * is inside the full fastboot chunk.  Keep that captured value live for
	 * the incoming image and restore the vendor copy above instead of reading
	 * image bytes from 0xa7f01800 after staging. */
	move	$gp, $s3
	move	$a3, $zero
	li	$t7, 0x5052454a	/* PREJ: the next instruction transfers control */
	sw	$t7, 0xa0($t6)
	li	$t7, 0x4a554d50	/* JUMP: retained for compatibility */
	sw	$t7, 0x54($t6)
	li	$t9, 0x80001000
	jr	$t9
	nop
sf2000_boot_handoff_end:
	.end sf2000_boot_handoff_start

	/* This code is copied to both general-exception vector locations above.
	 * It intentionally does not use the stack, GP, or any image-owned symbol. */
	.align	2
	.ent sf2000_boot_exception_vector
sf2000_boot_exception_vector:
	li	$k0, 0xa6820000
	li	$k1, 0x45584350	/* EXCP */
	sw	$k1, 0xa4($k0)
	mfc0	$k1, $13
	sw	$k1, 0xa8($k0)
	mfc0	$k1, $14
	sw	$k1, 0xac($k0)
	mfc0	$k1, $8
	sw	$k1, 0xb0($k0)
	mfc0	$k1, $12
	sw	$k1, 0xb4($k0)
	sw	$sp, 0xb8($k0)
	sw	$ra, 0xbc($k0)
	sync
8:
	b	8b
	nop
	.end	sf2000_boot_exception_vector
	sf2000_boot_exception_end:
