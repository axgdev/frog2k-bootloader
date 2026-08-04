/* SPDX-License-Identifier: MIT */

/*
 * Call the stock ROM disk_read entry while preserving NuttX's ABI globals.
 * The ROM implementation uses the $gp captured by the pre-NuttX loader; a
 * normal C call from NuttX would instead expose NuttX's own GOT pointer.
 *
 * a0..a3: pdrv, buffer, sector, count
 * v0:    ROM disk_read result
 */

	.set noreorder
	.set noat
	.set mips32

	.section .text, "ax"
	.globl sf2000_stock_disk_read
	.ent sf2000_stock_disk_read
sf2000_stock_disk_read:
	addiu	$sp, $sp, -32
	sw	$ra, 28($sp)
	sw	$gp, 24($sp)
	li	$t0, 0xa7f01800
	lw	$gp, 0($t0)
	li	$t9, 0x8101ffb4
	jalr	$t9
	nop
	lw	$gp, 24($sp)
	lw	$ra, 28($sp)
	jr	$ra
	addiu	$sp, $sp, 32
	.end	sf2000_stock_disk_read
