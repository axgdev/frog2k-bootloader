/* SPDX-License-Identifier: Apache-2.0 */

#include <nuttx/config.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdbool.h>
#include <syscall.h>
#include <debug.h>

#include <nuttx/arch.h>
#include <nuttx/board.h>
#include <nuttx/irq.h>
#include <arch/board/board.h>
#include <arch/chip/cp0.h>
#include <arch/chip/retained.h>

#include "mips_internal.h"

uint32_t *sf2000_decodeirq(uint32_t *regs)
{
  static bool irq_seen;
  uint32_t pending;
  uint32_t cause;
  int irq = -1;

  cause = cp0_getcause();
  if (cause & CP0_CAUSE_IP0)
    {
      /* NuttX >= 13.0.0 dispatches MIPS32 system calls through software
       * interrupt 0 (CP0 Cause bit 8) instead of the syscall instruction.
       * SW0 is internal to the CPU, so the external IRQ controller reports
       * nothing pending here (STATUS1 == 0); without handling it the CPU
       * would livelock in the interrupt vector until the watchdog reset.
       * Handle the SYS_* context-switch commands (mirroring mips_swint0)
       * and clear the pending bit. */
      switch (regs[REG_A0])
        {
          case SYS_save_context:
            mips_copystate((uint32_t *)regs[REG_A1], regs);
            break;

          case SYS_restore_context:
            up_set_current_regs((uint32_t *)regs[REG_A1]);
            break;

          case SYS_switch_context:
            mips_copystate((uint32_t *)regs[REG_A1], regs);
            up_set_current_regs((uint32_t *)regs[REG_A2]);
            break;

          default:
            _err("SF2000: unsupported SW0 syscall %" PRIu32 "\n",
                 regs[REG_A0]);
            break;
        }

      cause &= ~CP0_CAUSE_IP0;
      cp0_putcause(cause);

      /* If an external IRQ was pending at the same time as the SW0
       * syscall it stays asserted in the IRQ controller and is serviced
       * on the next interrupt entry (the external lines are level
       * sensitive), so returning here is safe. */

      regs = up_current_regs();
      up_set_current_regs(NULL);
      return regs;
    }

  pending = SF2000_REG32(SF2000_IRQ_STATUS1);
  if (!irq_seen)
    {
      irq_seen = true;
      sf2000_retained_mark("nuttx-irq-handler",
                           SF2000_RETAINED_KIND_BOOT, pending);
      sf2000_retained_raw_mark(0x62u, regs[REG_EPC]);
    }
  if (pending != 0)
    {
      irq = 31 - __builtin_clz(pending);
    }

  board_autoled_on(LED_INIRQ);
  up_set_current_regs(regs);
  if (irq >= 0)
    {
      irq_dispatch(irq, regs);
    }
  regs = up_current_regs();
  up_set_current_regs(NULL);
  board_autoled_off(LED_INIRQ);
  return regs;
}
