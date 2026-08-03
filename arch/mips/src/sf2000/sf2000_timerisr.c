/* SPDX-License-Identifier: Apache-2.0 */

#include <nuttx/config.h>
#include <stdint.h>

#include <nuttx/arch.h>
#include <nuttx/irq.h>
#include <arch/chip/chip.h>

#include "clock/clock.h"
#include "mips_internal.h"

static int sf2000_timerisr(int irq, void *context, void *arg)
{
  mips_clrpend_irq(SF2000_TIMER5_IRQ);
  nxsched_process_timer();
  return 0;
}

void up_timer_initialize(void)
{
  uint32_t now;

  now = SF2000_REG32(SF2000_TIMER5);
  SF2000_REG32(SF2000_TIMER5) = now;
  SF2000_REG32(SF2000_TIMER5 + 4) = now +
    (SF2000_TIMER_HZ / (1000000u / CONFIG_USEC_PER_TICK));
  SF2000_REG32(SF2000_TIMER5 + 8) =
    SF2000_TIMER_CTRL_EN | SF2000_TIMER_CTRL_IEN;
  irq_attach(SF2000_TIMER5_IRQ, sf2000_timerisr, NULL);
  up_enable_irq(SF2000_TIMER5_IRQ);
}
