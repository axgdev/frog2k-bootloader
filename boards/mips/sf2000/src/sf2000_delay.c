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
 * time and the card never completes its internal initialization inside the
 * bounded OCR budget.  Run 290 (a -O0 image) completed the same card with
 * the identical SDIO code and then read 152 sectors, so the deciding
 * variable was delay accuracy, not the driver; runs 291/292 (-O2) rebooted
 * via the storage watchdog before the menu could render.
 *
 * A hardware timer would be the usual reference, but the SF2000 timer
 * block's real-silicon behaviour is not fully documented: a TIMER2-based
 * up_udelay (commit a43f86f, validated only against QEMU's idealized
 * model) wedged on physical silicon during run 293, leaving the retained
 * journal frozen mid-OCR-poll.  Instead this override measures time with a
 * hand-written MIPS32r1 assembly loop whose instruction count is fixed by
 * construction.  The compiler cannot reorder or compress the inline asm
 * body, so every -O level and every toolchain produces the same wall-clock
 * delay, and the loop cannot hang: it is a plain counted decrement.
 *
 * The CPU core runs at the 459 MHz half-rate of the 918 MHz PLL
 * (linux/sf2000.dts).  Each iteration is addiu + bnez + nop; a taken
 * branch on the classic 5-stage MIPS32r1 pipeline costs 3-4 cycles, so
 * the loop is calibrated at 3 cycles and the rounded constant below only
 * ever makes a delay longer than requested (5-33%), which is the safe
 * direction for SD card identification.  The 2 s storage watchdog still
 * covers the full OCR window (200 x ~5.5 ms).
 */

#include <nuttx/config.h>

#include <stdint.h>

#include <nuttx/arch.h>
#include <arch/chip/retained.h>

#define SF2000_DELAY_CPU_MHZ         459u
#define SF2000_DELAY_CYCLES_PER_ITER 3u
#define SF2000_DELAY_LOOPS_PER_USEC  \
  ((SF2000_DELAY_CPU_MHZ + SF2000_DELAY_CYCLES_PER_ITER - 1u) / \
   SF2000_DELAY_CYCLES_PER_ITER)    /* 153 exact */
/* Rounded up to a whole iteration per microsecond plus margin. */
#define SF2000_DELAY_LOOPS_PER_USEC_ROUNDED \
  (SF2000_DELAY_LOOPS_PER_USEC + 7u)        /* 160 */

void up_udelay(useconds_t usec)
{
  static int reported;
  uint32_t count;

  if (usec == 0u)
    {
      return;
    }

  count = (uint32_t)usec * SF2000_DELAY_LOOPS_PER_USEC_ROUNDED;

  if (!reported)
    {
      reported = 1;
      sf2000_retained_mark("nuttx-udelay-asm", SF2000_RETAINED_KIND_BOOT,
                           SF2000_DELAY_LOOPS_PER_USEC_ROUNDED);
    }

  /* Fixed 3-instruction counted loop; the branch-delay slot is the nop.
   * `memory` keeps the compiler from moving or eliding the volatile asm
   * relative to any MMIO ordering the caller expects. */
  __asm__ volatile(
    "1:\n\t"
    "addiu %0, %0, -1\n\t"
    "bnez %0, 1b\n\t"
    "nop\n\t"
    : "+r"(count)
    :
    : "memory");
}
