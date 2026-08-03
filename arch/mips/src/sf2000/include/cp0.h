/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __ARCH_MIPS_SRC_SF2000_INCLUDE_CP0_H
#define __ARCH_MIPS_SRC_SF2000_INCLUDE_CP0_H

#include <stdint.h>
#include <arch/mips32/cp0.h>

static inline uint32_t cp0_getintctl(void)
{
  uint32_t value;
  __asm__ volatile ("mfc0 %0, $12, 1" : "=r" (value));
  return value;
}

static inline void cp0_putintctl(uint32_t value)
{
  __asm__ volatile ("mtc0 %0, $12, 1\n\tnop\n\tnop\n\tnop" : : "r" (value));
}

static inline uint32_t cp0_getebase(void)
{
  uint32_t value;
  __asm__ volatile ("mfc0 %0, $15, 1" : "=r" (value));
  return value;
}

static inline void cp0_putebase(uint32_t value)
{
  __asm__ volatile ("mtc0 %0, $15, 1\n\tnop\n\tnop\n\tnop" : : "r" (value));
}

#endif
