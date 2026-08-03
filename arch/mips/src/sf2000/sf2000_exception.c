/* SPDX-License-Identifier: Apache-2.0 */

#include <nuttx/config.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdbool.h>
#include <syscall.h>
#include <debug.h>

#include <nuttx/arch.h>
#include <nuttx/board.h>
#include <arch/board/board.h>
#include <arch/chip/cp0.h>
#include <arch/chip/retained.h>

#include "mips_internal.h"

uint32_t *sf2000_exception(uint32_t *regs)
{
  static bool exception_seen;
  static bool syscall_seen;
  uint32_t cause = cp0_getcause();

  if (!exception_seen)
    {
      exception_seen = true;
      sf2000_retained_mark("nuttx-exception", SF2000_RETAINED_KIND_BOOT,
                           cause);
      sf2000_retained_raw_mark(0x60u, regs[REG_EPC]);
    }

  board_autoled_on(LED_INIRQ);
  if ((cause & CP0_CAUSE_EXCCODE_MASK) == CP0_CAUSE_EXCCODE_SYS)
    {
      if (!syscall_seen)
        {
          syscall_seen = true;
          sf2000_retained_mark("nuttx-syscall", SF2000_RETAINED_KIND_BOOT,
                               regs[REG_A0]);
          sf2000_retained_raw_mark(0x61u, regs[REG_EPC]);
        }

      if (cause & CP0_CAUSE_BD)
        {
          regs[REG_EPC] += 8;
        }
      else
        {
          regs[REG_EPC] += 4;
        }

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
            _err("SF2000: unsupported syscall %" PRIu32 "\n", regs[REG_A0]);
            break;
        }

      regs = up_current_regs();
      up_set_current_regs(NULL);
      board_autoled_off(LED_INIRQ);
      return regs;
    }

  _err("SF2000: exception cause=%08" PRIx32 " epc=%08" PRIx32 "\n",
       cause, regs[REG_EPC]);
  up_set_current_regs(regs);
  PANIC_WITH_REGS("SF2000 exception", regs);
  return regs;
}
