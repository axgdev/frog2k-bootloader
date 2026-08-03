/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __ARCH_MIPS_SRC_SF2000_INCLUDE_EXCPTMACROS_H
#define __ARCH_MIPS_SRC_SF2000_INCLUDE_EXCPTMACROS_H

#include <nuttx/config.h>
#include <arch/irq.h>
#include <arch/mips32/cp0.h>

#ifdef __ASSEMBLY__

#define SF2000_EXCPT_PROLOGUE(tmp) \
  .set noat; \
  mfc0 k0, MIPS32_CP0_EPC; \
  mfc0 k1, MIPS32_CP0_STATUS; \
  addiu sp, sp, -XCPTCONTEXT_SIZE; \
  sw k0, REG_EPC(sp); \
  sw k1, REG_STATUS(sp); \
  mfhi k0; sw k0, REG_MFHI(sp); \
  mflo k0; sw k0, REG_MFLO(sp); \
  sw $1, REG_AT(sp); \
  sw v0, REG_V0(sp); sw v1, REG_V1(sp); \
  sw a0, REG_A0(sp); sw a1, REG_A1(sp); sw a2, REG_A2(sp); sw a3, REG_A3(sp); \
  sw t0, REG_T0(sp); sw t1, REG_T1(sp); sw t2, REG_T2(sp); sw t3, REG_T3(sp); \
  sw t4, REG_T4(sp); sw t5, REG_T5(sp); sw t6, REG_T6(sp); sw t7, REG_T7(sp); \
  sw s0, REG_S0(sp); sw s1, REG_S1(sp); sw s2, REG_S2(sp); sw s3, REG_S3(sp); \
  sw s4, REG_S4(sp); sw s5, REG_S5(sp); sw s6, REG_S6(sp); sw s7, REG_S7(sp); \
  sw t8, REG_T8(sp); sw t9, REG_T9(sp); \
  sw s8, REG_S8(sp); sw ra, REG_RA(sp); \
  addiu tmp, sp, XCPTCONTEXT_SIZE; sw tmp, REG_SP(sp)

#define SF2000_EXCPT_EPILOGUE(regs) \
  move k1, regs; \
  lw k0, REG_MFLO(k1); mtlo k0; \
  lw k0, REG_MFHI(k1); mthi k0; \
  lw $1, REG_AT(k1); lw v0, REG_V0(k1); lw v1, REG_V1(k1); \
  lw a0, REG_A0(k1); lw a1, REG_A1(k1); lw a2, REG_A2(k1); lw a3, REG_A3(k1); \
  lw t0, REG_T0(k1); lw t1, REG_T1(k1); lw t2, REG_T2(k1); lw t3, REG_T3(k1); \
  lw t4, REG_T4(k1); lw t5, REG_T5(k1); lw t6, REG_T6(k1); lw t7, REG_T7(k1); \
  lw s0, REG_S0(k1); lw s1, REG_S1(k1); lw s2, REG_S2(k1); lw s3, REG_S3(k1); \
  lw s4, REG_S4(k1); lw s5, REG_S5(k1); lw s6, REG_S6(k1); lw s7, REG_S7(k1); \
  lw t8, REG_T8(k1); lw t9, REG_T9(k1); lw sp, REG_SP(k1); \
  lw s8, REG_S8(k1); lw ra, REG_RA(k1); \
  lw k0, REG_STATUS(k1); lw k1, REG_EPC(k1); \
  mtc0 k0, MIPS32_CP0_STATUS; nop; nop; nop; \
  mtc0 k1, MIPS32_CP0_EPC; nop; nop; nop; eret; nop

#endif
#endif
