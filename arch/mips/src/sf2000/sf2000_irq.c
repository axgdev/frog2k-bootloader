/* SPDX-License-Identifier: Apache-2.0 */

#include <nuttx/config.h>
#include <nuttx/irq.h>
#include <nuttx/arch.h>

#include <arch/irq.h>
#include <arch/chip/cp0.h>
#include <arch/chip/retained.h>

#include "mips_internal.h"

static inline uint32_t sf2000_status1(void)
{
  return SF2000_REG32(SF2000_IRQ_STATUS1);
}

void up_irqinitialize(void)
{
  uint32_t status;
  uint32_t cause;
  uint32_t intctl;

  sf2000_retained_mark("nuttx-irq-enter", SF2000_RETAINED_KIND_BOOT, 1u);
  SF2000_REG32(SF2000_IRQ_ENABLE1) = 0;
  SF2000_REG32(SF2000_IRQ_ENABLE2) = 0;
  sf2000_retained_mark("nuttx-irq-masked", SF2000_RETAINED_KIND_BOOT, 1u);

  intctl = cp0_getintctl();
  sf2000_retained_mark("nuttx-irq-intctl-read",
                       SF2000_RETAINED_KIND_BOOT, intctl);
  intctl &= ~(0x1fu << 5);
  intctl |= 1u << 5;
  cp0_putintctl(intctl);
  sf2000_retained_mark("nuttx-irq-intctl-done",
                       SF2000_RETAINED_KIND_BOOT, intctl);

  cause = cp0_getcause();
  sf2000_retained_mark("nuttx-irq-cause-read",
                       SF2000_RETAINED_KIND_BOOT, cause);
  cause |= CP0_CAUSE_IV;
  cp0_putcause(cause);
  __asm__ volatile ("nop\n\t nop\n\t nop" : : : "memory");
  sf2000_retained_mark("nuttx-irq-cause-done",
                       SF2000_RETAINED_KIND_BOOT, cause);

  status = cp0_getstatus();
  sf2000_retained_mark("nuttx-irq-status-read",
                       SF2000_RETAINED_KIND_BOOT, status);
  status &= ~(CP0_STATUS_ERL | CP0_STATUS_EXL | CP0_STATUS_BEV);
  status &= ~CP0_STATUS_INT_MASK;
  status |= 1u << (8 + SF2000_EIRQ3_LINE);
  cp0_putstatus(status);
  sf2000_retained_mark("nuttx-irq-status-masked",
                       SF2000_RETAINED_KIND_BOOT, status);

  /* Enable global interrupts only after the vector and CP0 configuration
   * checkpoints have been published.  This prevents a pending device IRQ
   * from racing the final setup on the physical silicon. */
  status |= CP0_STATUS_IE;
  cp0_putstatus(status);
  sf2000_retained_mark("nuttx-irq-ready",
                       SF2000_RETAINED_KIND_BOOT, status);
}

void up_disable_irq(int irq)
{
  if ((unsigned)irq < 32)
    {
      SF2000_REG32(SF2000_IRQ_ENABLE1) &= ~(1u << irq);
    }
  else if ((unsigned)irq < 64)
    {
      SF2000_REG32(SF2000_IRQ_ENABLE2) &= ~(1u << (irq - 32));
    }
}

void up_enable_irq(int irq)
{
  if ((unsigned)irq < 32)
    {
      SF2000_REG32(SF2000_IRQ_ENABLE1) |= 1u << irq;
    }
  else if ((unsigned)irq < 64)
    {
      SF2000_REG32(SF2000_IRQ_ENABLE2) |= 1u << (irq - 32);
    }
}

bool up_pending_irq(int irq)
{
  if ((unsigned)irq < 32)
    {
      return (sf2000_status1() & (1u << irq)) != 0;
    }
  else if ((unsigned)irq < 64)
    {
      return (SF2000_REG32(SF2000_IRQ_STATUS2) &
              (1u << (irq - 32))) != 0;
    }

  return false;
}

void mips_clrpend_irq(int irq)
{
  if (irq == SF2000_TIMER5_IRQ)
    {
      SF2000_REG32(SF2000_TIMER5 + 8) =
        SF2000_TIMER_CTRL_EN | SF2000_TIMER_CTRL_IEN |
        SF2000_TIMER_CTRL_INT;
    }
}
