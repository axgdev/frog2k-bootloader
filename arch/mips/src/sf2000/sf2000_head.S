/* SPDX-License-Identifier: Apache-2.0 */

#include <nuttx/config.h>
#include <arch/mips32/registers.h>
#include <arch/chip/excptmacros.h>

#define SF2000_STACK_TOP (_ebss + CONFIG_IDLETHREAD_STACKSIZE - 8)
#define SF2000_HEAP_BASE SF2000_STACK_TOP

  .file "sf2000_head.S"
  .set nomips16
  .globl __start
  .globl halt
  .globl g_idle_topstack
  .globl nx_start
  .globl sf2000_exception
  .globl sf2000_decodeirq
  .globl sf2000_lowinit

  .macro VECTOR target
    la k0, \target
    jr k0
    nop
  .endm

  .section .start,"ax",@progbits
  .set noreorder
  .ent __start
__start:
  /* Leave a probe even if the first C instruction faults.  The existing
   * bootloader dumps this retained word block after a quick powercycle. */
  li t4, 0xa6810000
  li t5, 0x4e555458
  sw t5, 0(t4)
  li t5, 1
  sw t5, 4(t4)
  li t5, 0
  sw t5, 12(t4)

  /* The SF2000 backlight is active-low on GPIO R05.  Do this before any
   * stack, BSS, or NuttX initialization so it is also a visual CPU-start
   * indicator when the later display setup fails. */
  /* Use an aligned read/modify/write for the pinmux.  The physical register
   * is byte-addressable, but aligned accesses also keep the early path
   * usable on QEMU's simple SYSIO model. */
  li t4, 0xb88004e4
  lw t5, 0(t4)
  li t6, -65281
  and t5, t5, t6
  sw t5, 0(t4)
  li t4, 0xb88000f8
  lw t5, 0(t4)
  ori t5, t5, 0x0020
  sw t5, 0(t4)
  li t4, 0xb88000f4
  lw t5, 0(t4)
  li t6, -33
  and t5, t5, t6
  sw t5, 0(t4)

  la sp, SF2000_STACK_TOP
  la gp, _gp
  la t0, _sbss
  la t1, _ebss
1:
  bgeu t0, t1, 2f
  nop
  sw zero, 0(t0)
  addiu t0, t0, 4
  b 1b
  nop
2:
  la t0, _data_loaddr
  la t1, _sdata
  la t2, _edata
3:
  bgeu t1, t2, 4f
  nop
  lw t3, 0(t0)
  sw t3, 0(t1)
  addiu t0, t0, 4
  addiu t1, t1, 4
  b 3b
  nop
4:
  la t0, sf2000_lowinit
  jalr t0
  nop
  la t0, nx_start
  jalr t0
  nop
halt:
5:
  b 5b
  nop
  .end __start

  .section .gen_excpt,"ax",@progbits
  .set noreorder
_gen_exception:
  VECTOR sf2000_exception_handler

  .section .ebase_excpt,"ax",@progbits
_ebase_exception0:
  VECTOR sf2000_interrupt_handler
  .section .ebase_excpt1,"ax",@progbits
_ebase_exception1:
  VECTOR sf2000_interrupt_handler
  .section .ebase_excpt2,"ax",@progbits
_ebase_exception2:
  VECTOR sf2000_interrupt_handler
  .section .ebase_excpt3,"ax",@progbits
_ebase_exception3:
  VECTOR sf2000_interrupt_handler
  .section .ebase_excpt4,"ax",@progbits
_ebase_exception4:
  VECTOR sf2000_interrupt_handler
  .section .ebase_excpt5,"ax",@progbits
_ebase_exception5:
  VECTOR sf2000_interrupt_handler
  .section .ebase_excpt6,"ax",@progbits
_ebase_exception6:
  VECTOR sf2000_interrupt_handler
  .section .ebase_excpt7,"ax",@progbits
_ebase_exception7:
  VECTOR sf2000_interrupt_handler

  .section .bev_excpt,"ax",@progbits
_bev_exception:
  VECTOR sf2000_exception_handler
  .section .int_excpt,"ax",@progbits
_int_exception:
  VECTOR sf2000_interrupt_handler

  .section .text,"ax",@progbits
  .set noreorder
sf2000_exception_handler:
  SF2000_EXCPT_PROLOGUE(t0)
  move a0, sp
  la t0, sf2000_exception
  jalr t0
  nop
  SF2000_EXCPT_EPILOGUE(v0)

sf2000_interrupt_handler:
  SF2000_EXCPT_PROLOGUE(t0)
  move a0, sp
  la t0, sf2000_decodeirq
  jalr t0
  nop
  SF2000_EXCPT_EPILOGUE(v0)

  .sdata
  .type g_idle_topstack, object
g_idle_topstack:
  .long SF2000_HEAP_BASE
  .size g_idle_topstack, .-g_idle_topstack
