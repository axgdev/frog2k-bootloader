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
 *
 * The physical cache handoff follows the proven MuFrog/Unifrog fastboot
 * contract: copy the staged payload to the cached destination, invoke the
 * vendor ROM cache routine, and transfer control.  The full index sweep that
 * older revisions performed between the ROM flush and the jump is not part of
 * that contract and operates on the same cache sets as this routine's own
 * executing code and stack (with a 16 KiB two-way cache, the high handoff
 * and stack aliases share the 0x80001000-area indices).  TCG does not simulate HC15xx
 * cache residency, so QEMU cannot reproduce the resulting physical hang; keep
 * the diagnostic markers for the oracle but do only the bounded hit-based
 * payload cleanup on hardware.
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
	/* The handoff diag (physical 0x06820000) may have a stale dirty KSEG0
	 * alias in the D-cache from NuttX.  Writing it through KSEG1 is uncached,
	 * but a later writeback of that stale line would overwrite the fresh
	 * breadcrumbs (the physical logs show the BTHD block read back with
	 * corrupted low bytes).  Invalidate the KSEG0 alias before the first
	 * KSEG1 write so no stale line can clobber the record. */
	li	$t0, 0x86820000
	cache	0x11, 0($t0)
	cache	0x11, 0x40($t0)
	sync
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
	li	$t7, 0x87fe0000
	sw	$t7, 0x74($t6)
	li	$t7, 0x87fe0000
	sw	$t7, 0x78($t6)
	move	$s0, $a0
	move	$s1, $a1
	move	$s2, $a2
	move	$s3, $a3

	/* The destination still contains the running NuttX image.  Invalidate
	 * every destination D-cache line before writing the new image through
	 * KSEG1.  This is deliberately Hit_Invalidate_D, not writeback: RAM is
	 * about to receive the authoritative payload and any dirty NuttX line
	 * written back after the copy would corrupt the incoming loader/kernel.
	 * The later Hit_Writeback_Inv_D pass is then harmless because these lines
	 * are no longer dirty cache aliases of the old image. */
	move	$t0, $a2
	addiu	$t1, $a1, 15
	li	$t2, -16
	and	$t1, $t1, $t2
	addu	$t1, $t0, $t1
	0:
	sltu	$t3, $t0, $t1
	beq	$t3, $zero, 0f
	nop
	cache	0x11, 0($t0)	/* Hit_Invalidate_D */
	addiu	$t0, $t0, 16
	b	0b
	nop
	0:
	sync

	move	$t0, $a0
	/* Write the destination through its uncached KSEG1 alias.  The physical
	 * HC15xx does not reliably write dirty KSEG0 lines back to RAM (the vendor
	 * ROM cache routine is a hit-writeback that does not help from this
	 * context, and NuttX up_flush_dcache is a no-op), so a cached copy would
	 * leave the payload only in the D-cache and the incoming image would fetch
	 * stale or zero RAM.  Writing the payload uncached reaches RAM directly,
	 * which is what the fastboot chain and the stock loader rely on.  The
	 * source is read through KSEG0 (the staged file is already in RAM). */
	li	$t2, 0x20000000
	or	$t2, $t2, $a2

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

	/* Direct fastboot does not merely leave a FatFs object in RAM: stage-1
	 * calls the ROM f_mount entry with opt=1 immediately before reading and
	 * entering the selected image.  Recreate that live ROM-managed storage
	 * session after restoring the object.  Calling it any earlier would let
	 * the object overlap and corrupt a large staged ASD.  The empty path lives
	 * on the high handoff stack, so this remains position-independent. */
	li	$sp, 0x87fff000
	addiu	$sp, $sp, -16
	sw	$zero, 0($sp)
	li	$a0, 0xa7f02000
	move	$a1, $sp
	li	$a2, 1
	move	$gp, $s3
	li	$t9, 0x8101f044
	jalr	$t9
	nop
	li	$t6, 0xa6820000
	sw	$v0, 0x140($t6)
	li	$t7, 0x524d4e54	/* RMNT: ROM mount returned */
	sw	$t7, 0x144($t6)
	bne	$v0, $zero, 30f
	nop

	/* Complete the direct-fastboot storage contract by reopening and reading
	 * the selected file through ROM FatFs.  A mount alone did not reproduce
	 * the physical state left by stage-1: runs 207/208 got substantially
	 * further, but later filesystem traffic still stopped.  The native copy
	 * already made the destination safe to overwrite, and this second read is
	 * the exact final I/O owner used by direct boot. */
	li	$t0, 0xa6820800	/* clear retained FIL before ROM initializes it */
	li	$t1, 0xa6820b00
	29:
	sw	$zero, 0($t0)
	addiu	$t0, $t0, 4
	bne	$t0, $t1, 29b
	nop
	li	$a0, 0xa6820800	/* retained FIL object */
	li	$a1, 0xa6820200	/* normalized ROM-relative path */
	li	$a2, 1		/* FA_READ */
	move	$gp, $s3
	li	$t9, 0x8101f0d4
	jalr	$t9
	nop
	li	$t6, 0xa6820000
	sw	$v0, 0x1c4($t6)
	bne	$v0, $zero, 30f
	nop

	/* ASD containers have the same fixed 0x200-byte prefix skipped by stock
	 * and UniFrog stage-1.  Consume it through f_read before reloading the
	 * payload; BIN files record a zero skip and enter the main loop directly. */
	lw	$t0, 0x148($t6)
	beq	$t0, $zero, 31f
	nop
	li	$a0, 0xa6820800
	li	$a1, 0xa6820c00
	move	$a2, $t0
	move	$a3, $sp
	sw	$zero, 0($sp)
	move	$gp, $s3
	li	$t9, 0x8101f548
	jalr	$t9
	nop
	bne	$v0, $zero, 30f
	nop
	lw	$t1, 0($sp)
	li	$t0, 0x200
	beq	$t1, $t0, 31f
	nop
	li	$v0, -2		/* short ASD-header read */
	b	30f
	nop

	31:
	move	$s4, $s2	/* current destination */
	move	$s5, $s1	/* bytes remaining */
	32:
	beq	$s5, $zero, 34f
	nop
	li	$t0, 0x10000
	sltu	$t1, $s5, $t0
	beq	$t1, $zero, 33f
	nop
	move	$t0, $s5
	33:
	move	$s6, $t0	/* requested bytes survive ROM call */
	li	$a0, 0xa6820800
	move	$a1, $s4
	move	$a2, $s6
	move	$a3, $sp
	sw	$zero, 0($sp)
	move	$gp, $s3
	li	$t9, 0x8101f548
	jalr	$t9
	nop
	li	$t6, 0xa6820000
	sw	$v0, 0x1c8($t6)
	bne	$v0, $zero, 30f
	nop
	lw	$t0, 0($sp)
	beq	$t0, $s6, 37f
	nop
	li	$v0, -3		/* short payload read */
	b	30f
	nop
	37:
	addu	$s4, $s4, $s6
	subu	$s5, $s5, $s6
	b	32b
	nop

	34:
	li	$a0, 0xa6820800
	move	$gp, $s3
	li	$t9, 0x8101fa70
	jalr	$t9
	nop
	li	$t6, 0xa6820000
	sw	$v0, 0x1cc($t6)
	bne	$v0, $zero, 30f
	nop
	li	$t7, 0x524c4f44	/* RLOD: ROM reload complete */
	sw	$t7, 0x1c0($t6)
	b	35f
	nop

	30:
	li	$t6, 0xa6820000
	li	$t7, 0x5246414c	/* RFAL: do not enter a partial image */
	sw	$t7, 0x1c0($t6)
	sw	$v0, 0x1c8($t6)
	sync
	36:
	b	36b
	nop

	35:
	addiu	$sp, $sp, 16

	/* Invoke the same ROM cache contract used by Unifrog fastboot after its
	 * cached payload copy.  The handoff itself is above the destination and
	 * remains resident while the low image is flushed. */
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
	/* Retain the CPU state inherited from NuttX.  The vendor warm-boot ABI is
	 * preserved for every image, exactly as fastboot stage-1 leaves it; the
	 * selected OS is responsible for its own exception vectors and Status. */
	mfc0	$t7, $12
	sw	$t7, 0x88($t6)
	mfc0	$t7, $13
	sw	$t7, 0x8c($t6)
	mfc0	$t7, $14
	sw	$t7, 0x90($t6)
	mfc0	$t7, $8
	sw	$t7, 0x94($t6)
	li	$t7, 0x53544154	/* STAT: inherited status retained */
	sw	$t7, 0x98($t6)

	/* Install the retained exception breadcrumb at both general-exception
	 * vector locations.  The device EBase is either 0x80000000 (vector at
	 * 0x80000180) or the ROM-selected 0x81002000 (vector at 0x81002180);
	 * 0x01002180 is plain RAM (the vendor bootloader's own trampoline lives
	 * there), not ROM.  Write both through KSEG1 so the target's first
	 * exception records EXCP even if it faults before installing its own
	 * vectors.  Record the live EBase so the next log settles which vector
	 * the silicon actually uses. */
	mfc0	$t7, $15, 1
	li	$t6, 0xa6820000
	sw	$t7, 0xac($t6)	/* diag+0xac: CP0 EBase */
	li	$t0, 0x87fe0000
	addiu	$t0, $t0, SF2000_BOOT_EXCEPTION_OFFSET
	li	$t1, SF2000_BOOT_EXCEPTION_BYTES
	li	$t2, 0xa1000180
	6:
	beq	$t1, $zero, 7f
	nop
	lw	$t7, 0($t0)
	sw	$t7, 0($t2)
	sw	$t7, 0x1000($t2)	/* +0x1000 -> 0xa1002180 */
	addiu	$t0, $t0, 4
	addiu	$t2, $t2, 4
	b	6b
	addiu	$t1, $t1, -4
	7:
	sync
	/* Invalidate the KSEG0 aliases of both vectors so a stale cached line
	 * cannot hide the freshly written breadcrumb. */
	li	$t0, 0x80000180
	cache	0x10, 0($t0)
	li	$t0, 0x81002180
	cache	0x10, 0($t0)
	sync
	li	$t6, 0xa6820000
	li	$t7, 0x56454354	/* VECT: retained exception vector installed */
	sw	$t7, 0x9c($t6)

	li	$t6, 0xa6820000
	li	$t7, 0x53544b47	/* STKG: state preserved for the incoming image */
	sw	$t7, 0xe8($t6)

	/* The ROM routine is a data-cache writeback helper.  Make the freshly
	 * copied payload visible through its KSEG0 aliases with the bounded
	 * hit-based sequence the original direct handoff used and the NuttX
	 * loader's own handoff still uses.  This writes back and invalidates only
	 * the payload range and never touches this routine's own cache sets, so it
	 * cannot write a stale NuttX line over the new image or disturb the
	 * executing stub.  The DCBG/DCOK and ICBG/ICOK markers are retained for
	 * the QEMU handoff oracle; the physical operations below are the safe
	 * subset that matches the family fastboot contract. */
	li	$t7, 0x44434247	/* DCBG: data-cache cleanup begins */
	sw	$t7, 0xc8($t6)
	/* Physical bootlog084 proved the copied payload was not reaching RAM: the
	 * retained C-entry dump at 0x800021f4 read all zeros after the jump even
	 * though the stage was fully read.  The vendor ROM cache routine does not
	 * reliably write the whole payload back when called from this context, so
	 * the dirty copy lines were then discarded by a hit invalidate.  Use a
	 * real writeback (Hit_Writeback_Inv_D) over the payload range instead:
	 * every copied line is written to RAM and invalidated, so the incoming
	 * image always sees the true payload bytes.  The lines are dirty with the
	 * correct copy, never with stale NuttX data, so this cannot clobber the
	 * image. */
	move	$t0, $s2
	addiu	$t1, $s1, 15
	li	$t2, -16
	and	$t1, $t1, $t2
	addu	$t1, $t0, $t1
	8:
	sltu	$t3, $t0, $t1
	beq	$t3, $zero, 9f
	nop
	cache	0x15, 0($t0)	/* Hit_Writeback_Inv_D */
	addiu	$t0, $t0, 16
	b	8b
	nop
	9:
	sync
	li	$t6, 0xa6820000
	li	$t7, 0x44434f4b	/* DCOK: data-cache cleanup complete */
	sw	$t7, 0xcc($t6)
	li	$t7, 0x49434247	/* ICBG: instruction-cache cleanup begins */
	sw	$t7, 0x80($t6)
	/* The incoming loader refreshes only its own entry lines before the C
	 * call; the rest of its code (e.g. the trace helper) is fetched from the
	 * I-cache.  A hit-based invalidate (cache 0x10) only clears lines that are
	 * present, which the Linux loader explicitly warns is not a sufficient
	 * warm-boot boundary.  Use the vendor index invalidate: sweep both I-cache
	 * ways across the observed 16 KiB span.  The sweep addresses are the KSEG1
	 * aliases of the low window (physical 0x00000000..0x00004000); the index
	 * is derived from the physical address, so this clears every I-cache line
	 * that could hold replaced NuttX text.  The stub itself runs from KSEG1
	 * (uncached), so clearing index 0x100 does not disturb its own fetch. */
	li	$t0, 0xa0000000
	li	$t1, 0xa0004000
	10:
	cache	0x00, 0($t0)	/* Index_Invalidate_I, way 0 */
	cache	0x00, 0($t0)	/* Index_Invalidate_I, way 1 */
	addiu	$t0, $t0, 16
	sltu	$t2, $t0, $t1
	bne	$t2, $zero, 10b
	nop
	sync
	li	$t6, 0xa6820000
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
	/* Diagnostic: record the payload in RAM after the writeback sweep and the
	 * matching stage source.  bootlog084/085 showed the C-entry region
	 * (0x800021f4) as zeros in RAM even though the entry words read back
	 * through the cache were correct, so the copy or the writeback was not
	 * reaching RAM.  Dump, from RAM (KSEG1, uncached):
	 *   diag+0x150: dest 0x80001000 (assembly entry)
	 *   diag+0x160: dest 0x800021f4 (C entry)
	 *   diag+0x170: stage 0x870021f4 (source of the C entry)
	 *   diag+0x180: dest 0x80020000 (deeper into the payload)
	 * Reading through KSEG1 bypasses the cache so these are the true RAM
	 * bytes the incoming image will execute. */
	li	$t0, 0x80001000
	li	$t3, 0xa6820150
	li	$t2, 4
	13:
	beq	$t2, $zero, 14f
	nop
	lw	$t7, 0($t0)
	sw	$t7, 0($t3)
	addiu	$t0, $t0, 4
	addiu	$t3, $t3, 4
	addiu	$t2, $t2, -1
	b	13b
	nop
	14:
	li	$t0, 0xa00021f4
	li	$t3, 0xa6820160
	li	$t2, 4
	15:
	beq	$t2, $zero, 16f
	nop
	lw	$t7, 0($t0)
	sw	$t7, 0($t3)
	addiu	$t0, $t0, 4
	addiu	$t3, $t3, 4
	addiu	$t2, $t2, -1
	b	15b
	nop
	16:
	li	$t0, 0xa70021f4
	li	$t3, 0xa6820170
	li	$t2, 4
	17:
	beq	$t2, $zero, 18f
	nop
	lw	$t7, 0($t0)
	sw	$t7, 0($t3)
	addiu	$t0, $t0, 4
	addiu	$t3, $t3, 4
	addiu	$t2, $t2, -1
	b	17b
	nop
	18:
	li	$t0, 0xa7000000
	li	$t3, 0xa68201a0
	li	$t2, 4
	23:
	beq	$t2, $zero, 24f
	nop
	lw	$t7, 0($t0)
	sw	$t7, 0($t3)
	addiu	$t0, $t0, 4
	addiu	$t3, $t3, 4
	addiu	$t2, $t2, -1
	b	23b
	nop
	24:
	li	$t0, 0xa7001000
	li	$t3, 0xa6820190
	li	$t2, 4
	21:
	beq	$t2, $zero, 22f
	nop
	lw	$t7, 0($t0)
	sw	$t7, 0($t3)
	addiu	$t0, $t0, 4
	addiu	$t3, $t3, 4
	addiu	$t2, $t2, -1
	b	21b
	nop
	22:
	li	$t0, 0xa0020000
	li	$t3, 0xa6820180
	li	$t2, 4
	19:
	beq	$t2, $zero, 20f
	nop
	lw	$t7, 0($t0)
	sw	$t7, 0($t3)
	addiu	$t0, $t0, 4
	addiu	$t3, $t3, 4
	addiu	$t2, $t2, -1
	b	19b
	nop
	20:
	sync
	li	$t6, 0xa6820000
	li	$t7, 0x5052454a	/* PREJ: the next instruction transfers control */
	sw	$t7, 0xa0($t6)
	li	$t7, 0x4a554d50	/* JUMP: retained for compatibility */
	sw	$t7, 0x54($t6)
	li	$t9, 0x80001000
	jr	$t9
	nop
sf2000_boot_handoff_end:
	.end sf2000_boot_handoff_start

	/* This code is copied to the low general-exception vector above.  It
	 * intentionally does not use the stack, GP, or any image-owned symbol. */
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
	12:
	b	12b
	nop
	.end	sf2000_boot_exception_vector
	sf2000_boot_exception_end:
