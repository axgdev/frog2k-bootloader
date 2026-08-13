/* SPDX-License-Identifier: Apache-2.0 */

/*
 * Codegen-independent board delay.
 *
 * NuttX's default up_udelay() (sched/clock/clock_delay.c) is a volatile
 * busy loop whose wall-clock length is calibrated once by
 * CONFIG_BOARD_LOOPSPERMSEC.  That constant is only correct for one
 * compiler profile: at -O2 the loop body is tighter than at -O0, so every
 * delay in the HC15xx SD identification path (host resets, the 74-clock
 * settle, and the 5 ms ACMD41 polling spacing) compresses in wall-clock
 * time.  On physical silicon the compressed 200-poll OCR budget ended
 * before the card's internal initialization finished, ACMD41 kept
 * reporting busy (0x40ff8000), and the 2 s storage watchdog rebooted the
 * bootloader before the menu could render (runs 291/292).  Run 290 with
 * the identical SDIO code at -O0 completed the same card in time.
 *
 * This override measures real time with the free-running 1 MHz TIMER2
 * channel.  TIMER5 is the NuttX scheduler tick, TIMER0/1 are the
 * second/millisecond channels the stock loader uses, and TIMER2-4 are
 * unclaimed by both, so delays have the same wall-clock length at every
 * -O level and with any future toolchain.  The channel is enabled without
 * its interrupt bit, so it never reaches the CPU IRQ bank.
 */

#include <nuttx/config.h>

#include <stdint.h>

#include <nuttx/arch.h>
#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

#define SF2000_DELAY_TIMER2 (SF2000_TIMER_BASE + 2u * SF2000_TIMER_STEP)
#define SF2000_DELAY_CTRL   (SF2000_DELAY_TIMER2 + 8u)

void up_udelay(useconds_t usec)
{
  static int initialized;
  uint32_t start;
  uint32_t now;

  if (usec == 0u)
    {
      return;
    }

  if (!initialized)
    {
      /* Re-base the free-running count so the first read is a stable
       * reference, then enable the channel without its interrupt line. */
      SF2000_REG32(SF2000_DELAY_TIMER2) = 0u;
      SF2000_REG32(SF2000_DELAY_CTRL) = SF2000_TIMER_CTRL_EN;
      __asm__ volatile("sync" : : : "memory");
      initialized = 1;
      sf2000_retained_mark("nuttx-udelay-hw",
                           SF2000_RETAINED_KIND_BOOT, 1u);
    }

  start = SF2000_REG32(SF2000_DELAY_TIMER2);
  for (;;)
    {
      unsigned int frozen;

      for (frozen = 0u; frozen < 200u; frozen++)
        {
          now = SF2000_REG32(SF2000_DELAY_TIMER2);
          if ((now - start) >= usec)
            {
              return;
            }
          if (now != start)
            {
              break;
            }
        }
      if (frozen == 200u)
        {
          /* The counter did not advance at all: either the handoff path
           * stopped the channel (sf2000_delay_stop) or the timer clock
           * was not yet running.  Re-arm instead of spinning forever. */
          SF2000_REG32(SF2000_DELAY_TIMER2) = 0u;
          SF2000_REG32(SF2000_DELAY_CTRL) = SF2000_TIMER_CTRL_EN;
          __asm__ volatile("sync" : : : "memory");
          start = SF2000_REG32(SF2000_DELAY_TIMER2);
        }
    }
}

void sf2000_delay_stop(void)
{
  /* Leave the delay timer idle at handoff.  The incoming OS owns its own
   * timer state; a running TIMER2 that only NuttX knows about would be a
   * silent clock consumer the payload cannot observe or stop. */
  SF2000_REG32(SF2000_DELAY_CTRL) = 0u;
  __asm__ volatile("sync" : : : "memory");
}
