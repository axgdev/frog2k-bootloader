/* SPDX-License-Identifier: Apache-2.0 */

/*
 * Frequency- and codegen-independent board delay.
 *
 * NuttX's default up_udelay() (sched/clock/clock_delay.c) is a volatile
 * busy loop calibrated once by CONFIG_BOARD_LOOPSPERMSEC.  That constant is
 * only correct for one compiler profile and one CPU clock: at -O2 the loop
 * body is tighter than at -O0, and the CPU PLL rate in the bootloader is not
 * documented, so every delay in the HC15xx SD identification path (host
 * resets, the 74-clock settle, and the 5 ms ACMD41 polling spacing) can
 * compress in wall-clock time and the card never completes its internal
 * initialization inside the bounded OCR budget.
 *
 * Evidence for the delay being the deciding variable: run 290 (native
 * storage backend, -O0, busy-loop delays) booted the same card cleanly with
 * 152 sector reads, while runs 291-294 (native backend, -O2 and then a
 * fixed-loop override calibrated for 459 MHz) all stopped at ACMD41 with the
 * controller never reporting command DONE.  linux/sf2000.dts and
 * boot/linux-loader.c show the HC1512 SCPU PLL at 918 MHz with CP0 Count at
 * the 459 MHz half-rate; CONFIG_BOARD_LOOPSPERMSEC=100000 only fits that
 * -O0 loop at ~918 MHz.  The 459 MHz assumption therefore made every delay
 * ~1.6-2x too short on the real CPU, which also explains the corrupted CMD8
 * response (0x900 instead of 0x1aa) observed in run 294: CMD8 was issued
 * before the card had received the minimum idle clocks.
 *
 * This override therefore measures time with the one hardware reference that
 * is proven to run on physical silicon: TIMER5, the NuttX tick source
 * (sf2000_timerisr.c).  It is a free-running counter at SF2000_TIMER_HZ
 * (1 MHz), armed by up_timer_initialize() in clock_initialize() before any
 * board code runs, and the tick ISR only reads it and re-arms its own
 * compare register.  We access it strictly read-only, so there is no write
 * to any timer register (a TIMER2-based variant that wrote count/control
 * registers wedged on physical silicon in run 293 because the block's
 * real-silicon semantics differ from QEMU's idealized model).  Because the
 * delay is a count of 1 MHz ticks, it is independent of the CPU PLL rate and
 * of the compiler codegen profile at every -O level.
 *
 * If TIMER5's counter is ever observed frozen (pre-tick call or a timer
 * block that does not count), a bounded 3-instruction assembly loop
 * calibrated for the 918 MHz CPU rate (loops/use = 918/3 rounded up) keeps
 * delays within ~5% of requested.  The retained journal records which path
 * ran and a measured CP0 Count rate so the actual CPU clock is visible in
 * the boot log.
 */

#include <nuttx/config.h>

#include <stdint.h>

#include <nuttx/arch.h>
#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

/* Fallback loop calibration (918 MHz CPU, 3-cycle taken-branch iteration). */
#define SF2000_DELAY_CPU_MHZ         918u
#define SF2000_DELAY_CYCLES_PER_ITER 3u
#define SF2000_DELAY_LOOPS_PER_USEC  \
  ((SF2000_DELAY_CPU_MHZ + SF2000_DELAY_CYCLES_PER_ITER - 1u) / \
   SF2000_DELAY_CYCLES_PER_ITER)    /* 306 exact */
#define SF2000_DELAY_LOOPS_PER_USEC_ROUNDED \
  (SF2000_DELAY_LOOPS_PER_USEC + 14u)      /* 320, ~4.6% margin (errs long) */

static inline uint32_t sf2000_delay_usec_count(void)
{
  return SF2000_REG32(SF2000_TIMER5);
}

static inline uint32_t sf2000_delay_read_c0_count(void)
{
  uint32_t value;

  __asm__ volatile ("mfc0 %0, $9" : "=r"(value));
  return value;
}

/* Diagnostic only: measure the CP0 Count rate against the 1 MHz TIMER5
 * timebase and snapshot the SCPU PLL registers so the boot journal can state
 * the actual CPU clock.  The delay itself never depends on these values.
 * The window is bounded so a timer that froze mid-window cannot hang the
 * first delay; the 8 s runtime watchdog would reset a genuinely hung boot
 * in any case. */
static void sf2000_delay_calibrate(uint32_t start_usec)
{
  uint32_t count0 = sf2000_delay_read_c0_count();
  unsigned int guard = 0u;

  while ((sf2000_delay_usec_count() - start_usec) < 1000u &&
         guard < 20000u)
    {
      guard++;
    }
  sf2000_retained_mark("nuttx-cpu-count-mhz", SF2000_RETAINED_KIND_BOOT,
                       guard < 20000u ?
                       (sf2000_delay_read_c0_count() - count0) / 1000u :
                       0xffffffffu);
  sf2000_retained_mark("nuttx-pll-074", SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(0x18800074u));
  sf2000_retained_mark("nuttx-pll-07c", SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(0x1880007cu));
  sf2000_retained_mark("nuttx-pll-380", SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(0x18800380u));
}

void up_udelay(useconds_t usec)
{
  /* Sticky so the diagnostics run once regardless of which path the first
   * call took.  `timer5_live` latches the first observation of an advancing
   * counter; `calibrated` guards the CP0 Count/PLL snapshot. */
  static int timer5_live;
  static int calibrated;
  uint32_t first;
  uint32_t second;
  uint32_t third;
  uint32_t start;

  if (usec == 0u)
    {
      return;
    }

  /* A single read pair can both land inside the same 1 us tick (KSEG1 reads
   * take a few hundred nanoseconds), so a third read makes the "frozen"
   * conclusion reliable before falling back.  All three reads can still land
   * inside one tick, and on a later call the sticky timer5_live flag is
   * already set, so a usable start value must be pinned in every branch: a
   * garbage (uninitialized) start here would make the spin below either
   * return instantly or never terminate, silently corrupting every timing
   * budget this driver's identification depends on. */
  first = sf2000_delay_usec_count();
  second = sf2000_delay_usec_count();
  if (second != first)
    {
      timer5_live = 1;
      start = second;
    }
  else
    {
      third = sf2000_delay_usec_count();
      if (third != second)
        {
          timer5_live = 1;
          start = third;
        }
      else
        {
          /* All reads observed the same tick.  First call: timer5_live stays
           * clear and the counted fallback below runs (start is unused).
           * Later call: the sticky flag is already set, so pin start to the
           * observed tick; the elapsed-time subtraction is then exact to
           * within the tick the reads saw.  If the counter is genuinely dead
           * the spin is bounded by the storage watchdog, the same outcome as
           * any other fatal stall. */
          start = third;
        }
    }

  if (timer5_live)
    {
      /* TIMER5 advances at 1 MHz: spin on the hardware microsecond counter.
       * Wrap-safe unsigned arithmetic; the 32-bit difference is the elapsed
       * microseconds. */
      if (!calibrated)
        {
          calibrated = 1;
          sf2000_retained_mark("nuttx-udelay-timer5",
                               SF2000_RETAINED_KIND_BOOT, 1u);
          sf2000_delay_calibrate(start);
        }
      while ((sf2000_delay_usec_count() - start) < usec)
        {
        }
      return;
    }

  /* TIMER5 not counting (pre-tick call or timer disabled): bounded counted
   * loop, calibrated to the 918 MHz CPU rate so delays err long by <5%.
   * `memory` keeps the compiler from moving or eliding the volatile asm
   * relative to any MMIO ordering the caller expects. */
  {
    static int fallback_reported;
    uint32_t count = (uint32_t)usec * SF2000_DELAY_LOOPS_PER_USEC_ROUNDED;

    if (!fallback_reported)
      {
        fallback_reported = 1;
        sf2000_retained_mark("nuttx-udelay-asm-fallback",
                             SF2000_RETAINED_KIND_BOOT,
                             SF2000_DELAY_LOOPS_PER_USEC_ROUNDED);
      }
    __asm__ volatile(
      "1:\n\t"
      "addiu %0, %0, -1\n\t"
      "bnez %0, 1b\n\t"
      "nop\n\t"
      : "+r"(count)
      :
      : "memory");
  }
}
