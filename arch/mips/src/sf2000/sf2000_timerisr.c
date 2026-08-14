/* SPDX-License-Identifier: Apache-2.0 */

#include <nuttx/config.h>
#include <stdint.h>

#include <nuttx/arch.h>
#include <nuttx/irq.h>
#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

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

  /* TIMER5 free-runs across warm reboots: Linux/UniFrog keep it running, so
   * an absolute read after a previous OS session includes that session's
   * entire uptime.  Publish the count we observe here as the per-boot
   * baseline for the bootloader's config/menu elapsed markers, which read
   * TIMER5 directly. */
  now = SF2000_REG32(SF2000_TIMER5);
  ((volatile uint32_t *)(uintptr_t)SF2000_RETAINED_RAW_ADDR)
    [SF2000_RETAINED_TIMER5_BASE_SLOT] = now;
  __asm__ volatile("sync" : : : "memory");
  SF2000_REG32(SF2000_TIMER5) = now;
  SF2000_REG32(SF2000_TIMER5 + 4) = now +
    (SF2000_TIMER_HZ / (1000000u / CONFIG_USEC_PER_TICK));
  SF2000_REG32(SF2000_TIMER5 + 8) =
    SF2000_TIMER_CTRL_EN | SF2000_TIMER_CTRL_IEN;
  irq_attach(SF2000_TIMER5_IRQ, sf2000_timerisr, NULL);
  up_enable_irq(SF2000_TIMER5_IRQ);
}
