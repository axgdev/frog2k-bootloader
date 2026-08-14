/* SPDX-License-Identifier: Apache-2.0 */

/*
 * Bounded, source-owned HC15xx SD read path.
 *
 * The legacy backend below reuses the stock loader's enumerated card state,
 * but does not call its HCRTOS disk layer: that layer can wait forever on
 * private callback state after NuttX has taken over interrupts.  The native
 * backend above owns the complete card-identification and bounded DMA state
 * machine.  Both paths expose the same read-only sector API.
 */

#include "sf2000_sdio.h"
#include "sf2000_watchdog.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <nuttx/arch.h>
#include <nuttx/cache.h>
#include <nuttx/irq.h>

#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

/* The HC15xx ROM sweeps a 16-byte-line, two-way primary cache over a
 * 0x4000-byte index span.  Its Config1 cache description is not reliable;
 * the Linux loader consequently uses this same fixed hardware contract.
 * DMA into cached KSEG0 memory is unsafe if a future configuration silently
 * re-enables generic Config1 auto-detection. */
#if !defined(CONFIG_MIPS32_DCACHE) || \
    defined(CONFIG_MIPS32_CACHE_AUTOINFO) || \
    CONFIG_MIPS32_DLINE_SIZE != 16 || CONFIG_MIPS32_DCACHE_SIZE != 32768
#  error "HC15xx SDIO DMA requires the fixed 32 KiB/16-byte D-cache contract"
#endif

#if defined(SF2000_NUTTX_STORAGE_NATIVE)

/*
 * Native HC15xx host implementation.
 *
 * This is intentionally a read-only MMC state machine rather than a copy of
 * the HCRTOS block layer.  It owns the SoC clock/pad/reset contract, performs
 * the normal SD identification sequence, and exposes bounded CMD17/CMD18
 * reads.  The FAT parser above it remains independent of both HCRTOS and
 * NuttX's optional filesystem stack.
 */

#define SF2000_SDIO_NATIVE_SECTOR       512u
#define SF2000_SDIO_NATIVE_INPUT_CLOCK 198000000u
#define SF2000_SDIO_NATIVE_MAX_CLOCK   25000000u
#define SF2000_SDIO_NATIVE_INIT_CLOCK  400000u
/* These wall-clock budgets were originally tuned against the -O0 NuttX
 * profile, whose fixed CONFIG_BOARD_LOOPSPERMSEC busy loop runs ~1.5-2x
 * slower than nominal.  Every delay therefore used to expire long.  With
 * the frequency-independent sf2000_delay.c up_udelay (1 MHz TIMER5) the
 * same constants became exact, and the physical identification stopped at
 * the first ACMD41: the 200 ms command budget was too short for this card's
 * power-up OCR window, and the 5 ms poll spacing was half of the 10 ms
 * period the Linux mmc core uses (SD_APP_OP_COND_PERIOD_US).  Runs 291-297
 * (every -O2 profile, including TIMER5-accurate delays) reproduced the
 * wedge; run 290 (-O0, inflated delays) booted the same card cleanly with
 * 152 sector reads.  The constants below are therefore the real required
 * durations, independent of compiler profile. */
#define SF2000_SDIO_NATIVE_INIT_SETTLE_US 2000u
#define SF2000_SDIO_NATIVE_HOST_RESET_US 50u
#define SF2000_SDIO_NATIVE_TIMEOUT     50000u /* 500 ms at 10 us/poll */
/* A ready card normally completes this window in well under 1 s.  Individual
 * controller command waits remain bounded by SF2000_SDIO_NATIVE_TIMEOUT and
 * are intentionally still covered by the storage watchdog: 150 attempts at
 * the 10 ms Linux-compatible poll period bound the success path at ~1.6 s,
 * while a card that wedges every command (each attempt then burns up to ~1 s
 * inside the CMD55/ACMD41 waits) is capped by the 2 s watchdog itself. */
#define SF2000_SDIO_NATIVE_OCR_ATTEMPTS 150u /* ~1.6 s at 10 ms/poll */
#define SF2000_SDIO_NATIVE_OCR_RETRY_DELAY_US 10000u
#define SF2000_SDIO_NATIVE_OCR_COMMAND_RETRIES 2u
#define SF2000_SDIO_NATIVE_MAX_BLOCKS  128u
#define SF2000_SDIO_NATIVE_OCR         0x40ff8000u
#define SF2000_SDIO_NATIVE_DMA_START   0x01u
#define SF2000_SDIO_NATIVE_DMA_DONE    0x40u
#define SF2000_SDIO_NATIVE_DMA_ERROR   0x80u
#define SF2000_SDIO_NATIVE_PHYS_MASK   0x1fffffffu

enum sf2000_sdio_native_response
{
  SF2000_SDIO_NATIVE_NO_RESPONSE,
  SF2000_SDIO_NATIVE_R1,
  SF2000_SDIO_NATIVE_R2,
  SF2000_SDIO_NATIVE_R3,
  SF2000_SDIO_NATIVE_R6,
  SF2000_SDIO_NATIVE_R7
};

enum sf2000_sdio_native_command_type
{
  SF2000_SDIO_NATIVE_AC,
  SF2000_SDIO_NATIVE_ADTC,
  SF2000_SDIO_NATIVE_BC,
  SF2000_SDIO_NATIVE_BCR
};

struct sf2000_sdio_native_state
{
  uint8_t ready;
  uint8_t high_capacity;
  uint8_t bus_width;
  uint16_t rca;
  uint16_t divider;
};

static struct sf2000_sdio_native_state g_sf2000_sdio_native;
static uint32_t g_sf2000_sdio_native_commands;
static uint32_t g_sf2000_sdio_native_reads;
static uint32_t g_sf2000_sdio_native_waits;
static uint32_t g_sf2000_sdio_native_recoveries;

/* KSEG1 makes device accesses uncached, but it does not by itself document
 * the ordering boundary required by the HC15xx command engine.  The vendor
 * Linux path reaches the same boundary through its I/O accessors.  Keep it
 * explicit here so -O2 cannot expose a posted command/acknowledge sequence
 * on a physical MIPS32r1 bus (QEMU's default model is intentionally looser).
 */
static void sf2000_sdio_native_io_barrier(void)
{
  __asm__ volatile ("sync" : : : "memory");
}

static int sf2000_sdio_native_command(
  uint8_t opcode, uint32_t argument,
  enum sf2000_sdio_native_command_type type,
  enum sf2000_sdio_native_response response, int data_read,
  uint32_t *short_response);

static void sf2000_sdio_native_mark(const char *name, uint32_t value)
{
  sf2000_retained_mark(name, SF2000_RETAINED_KIND_BOOT, value);
}

static void sf2000_sdio_native_update32(uint32_t address, uint32_t clear,
                                        uint32_t set)
{
  uint32_t value = SF2000_REG32(address);

  value &= ~clear;
  value |= set;
  SF2000_REG32(address) = value;
}

static void sf2000_sdio_native_host_reset(unsigned int delay_us)
{
  uint32_t reset = SF2000_REG32(SF2000_SDIO_RESET_GATE);

  SF2000_REG32(SF2000_SDIO_RESET_GATE) = reset | SF2000_SDIO_RESET_BIT;
  up_udelay(delay_us);
  SF2000_REG32(SF2000_SDIO_RESET_GATE) = reset & ~SF2000_SDIO_RESET_BIT;
  up_udelay(delay_us);
}

/* Mirror the vendor Linux hc15_recover_controller() for the case where the
 * HC15xx command engine is left with its start bit latched (a command that
 * never launched or never terminated, observed as CMD55 returning no
 * terminal event on physical SF2000 silicon).  Reset only the host IP, then
 * restore the clock divider, bus width, and terminal acknowledgement so the
 * next command starts from a clean engine.  The powered card keeps its own
 * state; card-level reset remains the caller's bounded CMD0 path. */
static void sf2000_sdio_native_recover_controller(void)
{
  uint32_t reset = SF2000_REG32(SF2000_SDIO_RESET_GATE);
  /* Mirror the vendor's recovery-trace budget: a wedged controller would
   * otherwise flood the retained journal with entry/done pairs and evict
   * the command markers that diagnose the failure.  The latched-opcode
   * marker from the call site stays unconditional. */
  int trace = g_sf2000_sdio_native_recoveries < 8u;

  if (trace)
    sf2000_sdio_native_mark("native-sdio-recover-entry",
                            (uint32_t)SF2000_REG8(SF2000_SDIO_RESP_CTRL));
  g_sf2000_sdio_native_recoveries++;
  SF2000_REG32(SF2000_SDIO_RESET_GATE) = reset | SF2000_SDIO_RESET_BIT;
  up_udelay(SF2000_SDIO_NATIVE_HOST_RESET_US);
  SF2000_REG32(SF2000_SDIO_RESET_GATE) = reset & ~SF2000_SDIO_RESET_BIT;
  up_udelay(SF2000_SDIO_NATIVE_HOST_RESET_US);
  SF2000_REG8(SF2000_SDIO_BASE + 0x03u) =
    (uint8_t)g_sf2000_sdio_native.divider;
  SF2000_REG8(SF2000_SDIO_CLKDIV_HI) =
    (uint8_t)(g_sf2000_sdio_native.divider >> 8);
  /* The Linux hc15 host restores the bus byte after a host reset, then
   * explicitly clears the force-clock bit (BUS bit 0) and zeroes the timing
   * register (hc15_recover_controller).  A stale timing mode or clock-force
   * bit left in the controller can stop the engine from clocking subsequent
   * no-data commands, which is the run 291-296 wedge signature (CMD55/ACMD41
   * start bit latched after a clean CMD8).  Match the Linux contract. */
  SF2000_REG8(SF2000_SDIO_BUS_WIDTH) =
    (SF2000_REG8(SF2000_SDIO_BUS_WIDTH) & 0xf1u) |
    (g_sf2000_sdio_native.bus_width == 4u ? 0x08u : 0x04u);
  SF2000_REG8(SF2000_SDIO_BUS_WIDTH) =
    SF2000_REG8(SF2000_SDIO_BUS_WIDTH) & ~0x01u;
  SF2000_REG8(SF2000_SDIO_TIMING) = 0u;
  SF2000_REG8(SF2000_SDIO_DMA_CTRL) = 0x40u;
  sf2000_sdio_native_io_barrier();
  if (trace)
    sf2000_sdio_native_mark("native-sdio-recover-done",
                            (uint32_t)SF2000_REG8(SF2000_SDIO_RESP_CTRL));
}

static void sf2000_sdio_native_prepare_soc(void)
{
  unsigned int pin;

  sf2000_sdio_native_mark("native-sdio-soc-before",
                          SF2000_REG32(SF2000_SDIO_SYS_SFCLK));
  for (pin = 16u; pin <= 21u; pin++)
    SF2000_REG8(SF2000_SDIO_SYS_PINMUX + pin) = 4u;
  SF2000_REG8(SF2000_SDIO_SYS_PINMUX + 22u) = 0u;
  sf2000_sdio_native_update32(SF2000_SDIO_SYS_GATE0,
                               1u << SF2000_SDIO_SYS_GATE_BIT, 0u);
  sf2000_sdio_native_update32(SF2000_SDIO_SYS_SFCLK,
                               SF2000_SDIO_SYS_CLK_MASK,
                               SF2000_SDIO_SYS_CLK_198 |
                               (1u << SF2000_SDIO_SYS_GATE_BIT));
  sf2000_sdio_native_update32(SF2000_SDIO_SYS_MISC, 0u,
                               (1u << 18) | (1u << 19));
  sf2000_sdio_native_update32(SF2000_SDIO_SYS_IOVOLT, 3u << 24,
                               1u << 24);
  /* Linux uses a 20 us reset interval when recovering the controller.  The
   * extra 15 us is below the card-identification budget but gives a stale
   * command/IRQ state time to leave the HC15xx block before CMD0. */
  sf2000_sdio_native_host_reset(SF2000_SDIO_NATIVE_HOST_RESET_US);
  sf2000_sdio_native_mark("native-sdio-soc-ready",
                          SF2000_REG32(SF2000_SDIO_SYS_SFCLK));
}

static void sf2000_sdio_native_set_clock(uint32_t requested)
{
  uint32_t divider = 0u;
  uint32_t actual = 0u;

  if (requested != 0u)
    {
      uint32_t denominator;

      if (requested > SF2000_SDIO_NATIVE_MAX_CLOCK)
        requested = SF2000_SDIO_NATIVE_MAX_CLOCK;
      denominator = requested * 2u;
      divider = (SF2000_SDIO_NATIVE_INPUT_CLOCK - 1u +
                 denominator - 1u) / denominator + 1u;
      if (divider > 0xffffu)
        divider = 0xffffu;
      denominator = (divider - 1u) * 2u;
      actual = (SF2000_SDIO_NATIVE_INPUT_CLOCK - 1u + denominator - 1u) /
               denominator;
    }

  SF2000_REG8(SF2000_SDIO_BASE + 0x03u) = (uint8_t)divider;
  SF2000_REG8(SF2000_SDIO_CLKDIV_HI) = (uint8_t)(divider >> 8);
  /* The Linux hc15 host programs the SD bus timing mode alongside the
   * divider (hc15_set_ios writes TIMING 0x50 = 0 before any command).  The
   * bootloader native path previously never touched 0x50, so it ran with
   * whatever mode the reset or the stock ROM left behind. */
  SF2000_REG8(SF2000_SDIO_TIMING) = 0u;
  g_sf2000_sdio_native.divider = (uint16_t)divider;
  sf2000_sdio_native_mark("native-sdio-clock", actual);
  if (g_sf2000_sdio_native_commands < 24u)
    sf2000_sdio_native_mark("native-sdio-timing",
                            SF2000_REG8(SF2000_SDIO_TIMING));
}

static void sf2000_sdio_native_set_bus(unsigned int width)
{
  uint8_t value = SF2000_REG8(SF2000_SDIO_BUS_WIDTH) & 0xf1u;

  if (width == 4u)
    value |= 0x08u;
  else
    {
      width = 1u;
      value |= 0x04u;
    }
  SF2000_REG8(SF2000_SDIO_BUS_WIDTH) = value;
  g_sf2000_sdio_native.bus_width = (uint8_t)width;
  sf2000_sdio_native_mark("native-sdio-bus", value);
}

static void sf2000_sdio_native_clear_pending(void)
{
  uint8_t irq;

  /* DMA_CTRL is a mixed control/status register.  Bits 6 and 7 are terminal
   * acknowledgements.  The vendor Linux driver reads the register and writes
   * back only those observed terminal bits before arming a new command or DMA
   * phase; never write an unmasked mixed-register value here.  This keeps the
   * controller's control bits intact and makes the pre-command boundary
   * explicit on physical HC15xx silicon. */
  sf2000_sdio_native_io_barrier();
  irq = SF2000_REG8(SF2000_SDIO_DMA_CTRL);
  SF2000_REG8(SF2000_SDIO_DMA_CTRL) = irq & 0xc0u;
  sf2000_sdio_native_io_barrier();
}

void sf2000_sdio_handoff_reset(void)
{
  uint32_t reset = SF2000_REG32(SF2000_SDIO_RESET_GATE);
  int idle_result = -ENODEV;

  /* Resetting only the host is not a neutral handoff: the powered card stays
   * selected in its negotiated (normally 4-bit) transfer state while the
   * host returns to 1-bit mode.  That split state is consistent with
   * UniFrog's hcRTOS mount path stalling after its boot logo.  First issue CMD0
   * through the still-coherent native session so the card returns to idle and
   * its default 1-bit state.  The incoming OS can then enumerate both sides
   * from a real reset boundary. */
  if (g_sf2000_sdio_native.ready != 0u)
    {
      sf2000_sdio_native_set_clock(SF2000_SDIO_NATIVE_INIT_CLOCK);
      idle_result = sf2000_sdio_native_command(
        0u, 0u, SF2000_SDIO_NATIVE_BC,
        SF2000_SDIO_NATIVE_NO_RESPONSE, 0, NULL);
      g_sf2000_sdio_native.ready = 0u;
    }
  sf2000_retained_mark("nuttx-sdio-handoff-cmd0",
                       SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)idle_result);

  /* The Linux loader re-enters the stock ROM FatFs immediately after the
   * handoff (bootlog_init calls rom_f_mount).  Reset the host IP and restore
   * neutral 1-bit PIO state after the card has also returned to idle. */
  SF2000_REG32(SF2000_SDIO_RESET_GATE) = reset | SF2000_SDIO_RESET_BIT;
  up_udelay(5u);
  SF2000_REG32(SF2000_SDIO_RESET_GATE) = reset & ~SF2000_SDIO_RESET_BIT;
  up_udelay(5u);

  SF2000_REG8(SF2000_SDIO_PIO_CTRL) = 0u;
  SF2000_REG8(SF2000_SDIO_DMA_CTRL) = 0u;
  SF2000_REG8(SF2000_SDIO_BUS_WIDTH) =
    (SF2000_REG8(SF2000_SDIO_BUS_WIDTH) & 0xf1u) | 0x04u;
  SF2000_REG8(SF2000_SDIO_BASE + 0x03u) = 0u;
  SF2000_REG8(SF2000_SDIO_CLKDIV_HI) = 0u;
  up_udelay(1000u);

  sf2000_retained_mark("nuttx-sdio-handoff-reset",
                       SF2000_RETAINED_KIND_BOOT, reset);
}

static uint8_t sf2000_sdio_native_command_control(
  enum sf2000_sdio_native_command_type type,
  enum sf2000_sdio_native_response response, int data_read)
{
  uint8_t value;

  /* Linux hc15_cmd_type() combines the MMC command class and response
   * encoding in this byte.  The class bits are significant on physical
   * HC15xx parts: ACMD41 is BCR+R3 (0x32), not just R3 (0x30). */
  switch (type)
    {
      case SF2000_SDIO_NATIVE_BC:
        value = 0x04u;
        break;
      case SF2000_SDIO_NATIVE_BCR:
        value = 0x02u;
        break;
      case SF2000_SDIO_NATIVE_ADTC:
        value = data_read ? 0x08u : 0x0au;
        break;
      case SF2000_SDIO_NATIVE_AC:
      default:
        value = 0u;
        break;
    }

  if (response != SF2000_SDIO_NATIVE_NO_RESPONSE)
    {
      if (response == SF2000_SDIO_NATIVE_R2)
        value |= 0x20u;
      else if (response == SF2000_SDIO_NATIVE_R3)
        /* Linux hc15_cmd_type() maps MMC_RSP_PRESENT (R3) to 0x30. */
        value |= 0x30u;
      else if (response == SF2000_SDIO_NATIVE_R6 ||
               response == SF2000_SDIO_NATIVE_R7)
        value |= 0x40u;
      else
        value |= 0x10u;
    }

  /* The vendor host uses its encoded bus-width byte as an HC15xx command
   * mode input too: encoded width 2 (4-bit SD) contributes bit 7 to every
   * command-control value.  Omitting it after ACMD6 still produces a command
   * terminal interrupt, but card-to-memory DMA does not update RAM. */
  if (g_sf2000_sdio_native.bus_width == 4u)
    value |= 0x80u;
  return value;
}

static int sf2000_sdio_native_wait(uint8_t opcode, uint8_t command_control,
                                   enum sf2000_sdio_native_response response,
                                   uint8_t *irq_out, uint8_t *status_out)
{
  uint8_t irq = 0u;
  uint8_t status = 0u;
  uint8_t command = 0u;
  uint8_t normalized = 0u;
  int start_done = 0;
  int data_done = 0;
  unsigned int poll;
  int result = -ETIMEDOUT;

  for (poll = 0u; poll < SF2000_SDIO_NATIVE_TIMEOUT; poll++)
    {
      irq = SF2000_REG8(SF2000_SDIO_DMA_CTRL);
      command = SF2000_REG8(SF2000_SDIO_RESP_CTRL);
      /* A command without a data phase completes either with the DONE bit
       * or when the HC15xx clears the start bit.  Physical silicon never
       * asserts DONE for R3 (ACMD41) responses even though the engine runs
       * the command to completion and delivers the response registers; the
       * Linux hc15 host treats exactly this start-bit-clear state as the
       * terminal event for every no-data command (hc15_wait_irq
       * allow_start_done, data == NULL).  The ADTC class bit 3 marks a data
       * phase, which still requires DONE.  Requiring DONE for R3 froze the
       * OCR poll on the device (runs 291-295) even though CMD8/CMD55
       * completed; run 295 captured ACMD41 with the start bit cleared but
       * irq 0x00, the exact state Linux accepts here.  Like Linux, the
       * start-done acceptance intentionally takes precedence over the
       * IRQSTS error bit below: a completed no-data command is judged by
       * the normalized CMDSTS decoder, not by a phase-specific IRQ bit. */
      if ((irq & SF2000_SDIO_NATIVE_DMA_DONE) != 0u ||
          ((command_control & 0x08u) == 0u && (command & 1u) == 0u))
        {
          start_done = (irq & SF2000_SDIO_NATIVE_DMA_DONE) == 0u;
          result = 0;
          break;
        }
      if ((irq & SF2000_SDIO_NATIVE_DMA_ERROR) != 0u)
        {
          result = -EIO;
          break;
        }
      up_udelay(10u);
    }

  status = SF2000_REG8(SF2000_SDIO_STATUS);
  /* Acknowledge only terminal bits after completion as well.  Writing the raw
   * mixed-register value can rewrite DMA control/start bits (0x21) while the
   * caller is still consuming the result. */
  SF2000_REG8(SF2000_SDIO_DMA_CTRL) = irq & 0xc0u;
  /* A command accepted by the engine can still leave CMDCTL bit 0 latched
   * for a short window after the terminal event: the HC15xx clears the start
   * bit only when the engine reaches its fully-idle state.  Run 296 captured
   * this on the device (CMD8 completed with DONE while cmdctl still read
   * 0x43) and the very next CMD55 then wedged with the start bit latched for
   * the full 200 ms budget.  Linux's mmc core naturally spaces requests far
   * enough apart that the engine is idle before the next launch; a native
   * launch a few microseconds after DONE races the clear.  Wait a bounded
   * window here; if the engine never settles, report a timeout so the caller
   * recovers the host before reprogramming. */
  if (result == 0 && (command & 1u) != 0u)
    {
      unsigned int settle;

      for (settle = 0u; settle < 100u; settle++)
        {
          if ((SF2000_REG8(SF2000_SDIO_RESP_CTRL) & 1u) == 0u)
            break;
          up_udelay(10u);
        }
      if ((SF2000_REG8(SF2000_SDIO_RESP_CTRL) & 1u) != 0u)
        {
          sf2000_sdio_native_mark("native-sdio-start-stuck",
                                  (uint32_t)opcode);
          result = -ETIMEDOUT;
        }
    }
  data_done = (command_control & 0x08u) != 0u &&
              (irq & SF2000_SDIO_NATIVE_DMA_DONE) != 0u &&
              (irq & SF2000_SDIO_NATIVE_DMA_ERROR) == 0u;
  /*
   * The raw status register contains terminal engine state as well as the
   * command error bits.  0xe4 is the usual successful terminal value, while
   * physical SF2000 cards have also been observed to leave 0xe8 here after a
   * successful no-data command.  The vendor host adapter decodes all raw
   * bits, but the MMC core treats only normalized command-done/CRC bits as a
   * command failure.  Do the same; treating every status bit as fatal makes
   * the physical controller look like a failed mount even after CMD0 has
   * completed.
   */
  if (status != 0xe4u && !data_done)
    {
      if ((status & 0x01u) != 0u)
        normalized |= 0x01u;
      if ((status & 0x02u) != 0u)
        normalized |= 0x02u;
      if ((status & 0x08u) != 0u)
        normalized |= 0x04u;
      if ((status & 0x10u) != 0u)
        normalized |= 0x08u;
      if ((status & 0x40u) != 0u)
        normalized |= 0x10u;
      if ((status & 0x04u) != 0u)
        normalized |= 0x20u;
      if ((status & 0x20u) != 0u)
        normalized |= 0x40u;
      if ((status & 0x80u) != 0u)
        normalized |= 0x80u;
    }
  if (result == 0)
    {
      if ((normalized & 0x01u) != 0u)
        result = -EILSEQ;
      else if ((normalized & 0x02u) != 0u)
        result = -ETIMEDOUT;
    }

  /*
   * Register 0x01 does not have one phase-independent error encoding.  The
   * command-only path normally settles at 0xe4, while logn061 captured a
   * completed CMD17 as IRQ 0x44/status 0xe6.  The controller's independent
   * DMA IRQ byte is authoritative for an ADTC transfer: bit 6 means the data
   * engine completed and bit 7 means it failed.  Reinterpreting the low bits
   * of the terminal data state as command timeout/CRC flags rejected a sector
   * that the stock-backed reader accepts.  Continue validating command-only
   * phases with the normalized status decoder above, but accept a DMA phase
   * only when DONE is set and ERROR is clear.
   */
  if (data_done && g_sf2000_sdio_native_waits < 24u)
    sf2000_sdio_native_mark("native-sdio-data-terminal",
                            (uint32_t)irq | ((uint32_t)status << 8));

  /* Keep the retained journal useful after a directory stress run.  The
   * command counter covers only the card-identification commands; using it
   * as the trace limit would log every data transfer forever. */
  if (g_sf2000_sdio_native_waits < 24u || result != 0)
    {
      sf2000_sdio_native_mark("native-sdio-cmd", opcode);
      sf2000_sdio_native_mark("native-sdio-cmdctl", command_control);
      sf2000_sdio_native_mark("native-sdio-cmdctl-read", command);
      sf2000_sdio_native_mark("native-sdio-irq",
                              (uint32_t)irq | ((uint32_t)status << 8));
      sf2000_sdio_native_mark("native-sdio-wait",
                              (uint32_t)(-result) |
                              ((uint32_t)start_done << 31));
      /* Poll index at completion/timeout, scaled to milliseconds.  This is
       * the decisive diagnostic for a wall-clock budget regression: the run
       * 291-297 wedges spent ~200 ms (poll 20000) on the first ACMD41, while
       * the -O0 working profile is estimated (inflated poll interval) to
       * have reached the card's power-up OCR inside ~350 ms.  Excludes the
       * separate start-clear settle wait, so it understates a fully latched
       * command by up to 1 ms. */
      sf2000_sdio_native_mark("native-sdio-wait-ms",
                              (poll + 1u) / 100u);
    }
  if (result != 0)
    sf2000_sdio_native_mark("native-sdio-fail",
                            (uint32_t)opcode | ((uint32_t)status << 8));
  if (irq_out != NULL)
    *irq_out = irq;
  if (status_out != NULL)
    *status_out = status;
  g_sf2000_sdio_native_waits++;
  return result;
}

static uint32_t sf2000_sdio_native_short_response(uint32_t *first_out,
                                                   uint32_t *second_out)
{
  uint32_t first = SF2000_REG32(SF2000_SDIO_BASE + 0x10u);
  uint32_t second = SF2000_REG32(SF2000_SDIO_BASE + 0x14u);

  if (first_out != NULL)
    *first_out = first;
  if (second_out != NULL)
    *second_out = second;
  return (second << 24) | (first >> 8);
}

static int sf2000_sdio_native_command(
  uint8_t opcode, uint32_t argument,
  enum sf2000_sdio_native_command_type type,
  enum sf2000_sdio_native_response response, int data_read,
  uint32_t *short_response)
{
  uint8_t command_control =
    sf2000_sdio_native_command_control(type, response, data_read);
  uint8_t command_index = 0x40u | (opcode & 0x3fu);
  uint32_t response_first = 0u;
  uint32_t response_second = 0u;
  int result;

  if (!data_read)
    command_index |= 0x80u;
  /* The vendor Linux driver and the known-good abe34a2 image clear stale
   * terminal state before programming a new command.  Clearing after
   * RESP_CTRL programming can leave the HC15xx response/IRQ latches associated
   * with the previous command; run 287 reproduced that as CMD55 returning the
   * stale CMD8 response followed by an ACMD41 timeout. */
  sf2000_sdio_native_clear_pending();
  if ((SF2000_REG8(SF2000_SDIO_RESP_CTRL) & 1u) != 0u)
    {
      /* A previous command left the HC15xx start bit latched: it never
       * launched or never terminated.  The vendor host reads CMDCTL and
       * recovers the controller before programming the next command; do the
       * same so the new start-bit write is not silently dropped. */
      sf2000_sdio_native_recover_controller();
    }
  SF2000_REG32(SF2000_SDIO_ARGUMENT) = argument;
  SF2000_REG8(SF2000_SDIO_COMMAND) = command_index;
  if (g_sf2000_sdio_native_commands < 24u)
    {
      /* Keep a breadcrumb before the start bit is written.  If the HC15xx
       * wedges during a command, the storage watchdog can preserve this
       * marker even when the completion-side journal entry is never made. */
      sf2000_sdio_native_mark(
        "native-sdio-submit",
        (uint32_t)opcode | ((uint32_t)command_control << 8));
      sf2000_sdio_native_mark("native-sdio-arg", argument);
    }
  SF2000_REG8(SF2000_SDIO_RESP_CTRL) = command_control;
  /* The vendor host and the Linux hc15 driver raise the start bit with a
   * read-modify-write (hc_mmc_host_hw_start_cmd / hc15_start_command) so
   * the engine's own CMDCTL state is never clobbered by a blind write.
   * The latched-start recovery above keeps bit 0 clear before this runs. */
  SF2000_REG8(SF2000_SDIO_RESP_CTRL) =
    (uint8_t)(SF2000_REG8(SF2000_SDIO_RESP_CTRL) | 1u);
  sf2000_sdio_native_io_barrier();
  result = sf2000_sdio_native_wait(opcode, command_control, response,
                                   NULL, NULL);
  if (result != 0 && (SF2000_REG8(SF2000_SDIO_RESP_CTRL) & 1u) != 0u)
    {
      /* The engine latched the start bit but never produced a terminal
       * event.  Unstick it so the caller's retry or the OCR poll can launch
       * a fresh command instead of timing out forever (run 291). */
      sf2000_sdio_native_mark("native-sdio-recover-latched", opcode);
      sf2000_sdio_native_recover_controller();
    }
  if (result == 0 && response != SF2000_SDIO_NATIVE_NO_RESPONSE &&
      short_response != NULL)
    {
      *short_response = sf2000_sdio_native_short_response(
        &response_first, &response_second);
      /* Keep the raw HC15xx response framing alongside the Linux-compatible
       * decoded value.  CMD8 is the decisive boundary between the modern
       * SD path and the legacy-card fallback, so retain it even when a future
       * stress run evicts the rest of the command journal. */
      if (opcode == 8u || g_sf2000_sdio_native_commands < 16u)
        {
          sf2000_sdio_native_mark("native-sdio-resp-r10", response_first);
          sf2000_sdio_native_mark("native-sdio-resp-r14", response_second);
          sf2000_sdio_native_mark("native-sdio-resp0", *short_response);
        }
    }
  g_sf2000_sdio_native_commands++;
  return result;
}

static int sf2000_sdio_native_restart_identification(void)
{
  int result;

  /* A completed but malformed CMD8 is still a controller/card state
   * transition.  Restart the host before probing CMD55; otherwise the HC15xx
   * can retain the malformed R7 framing and never launch the next command. */
  sf2000_sdio_native_host_reset(20u);
  sf2000_sdio_native_set_clock(SF2000_SDIO_NATIVE_INIT_CLOCK);
  sf2000_sdio_native_set_bus(1u);
  up_udelay(SF2000_SDIO_NATIVE_INIT_SETTLE_US);
  result = sf2000_sdio_native_command(
    0u, 0u, SF2000_SDIO_NATIVE_BC,
    SF2000_SDIO_NATIVE_NO_RESPONSE, 0, NULL);
  return result;
}

static int sf2000_sdio_native_card_init(void)
{
  uint32_t response = 0u;
  uint32_t ocr_argument;
  unsigned int attempt;
  int result;
  int legacy = 0;

  memset(&g_sf2000_sdio_native, 0, sizeof(g_sf2000_sdio_native));
  sf2000_sdio_native_prepare_soc();
  sf2000_sdio_native_set_clock(SF2000_SDIO_NATIVE_INIT_CLOCK);
  sf2000_sdio_native_set_bus(1u);
  /* A reset host must provide at least 74 idle clocks before CMD0.  At the
   * conservative 400 kHz identification rate, one millisecond supplies 400
   * clocks and also lets a powered card leave a half-finished APP_CMD/OCR
   * exchange.  Run 272 showed that a 5 us host reset followed immediately by
   * CMD0 could leave CMD41 and then CMD55 timing out on every UI retry. */
  up_udelay(SF2000_SDIO_NATIVE_INIT_SETTLE_US);
  /* Record what the controller came up with before the first command so a
   * physical failure can be matched against the Linux hc15 contract (which
   * programs TIMING 0x50 = 0 and clears the BUS force-clock bit). */
  sf2000_sdio_native_mark("native-sdio-timing-reset",
                          SF2000_REG8(SF2000_SDIO_TIMING));
  sf2000_sdio_native_mark("native-sdio-bus-reset",
                          SF2000_REG8(SF2000_SDIO_BUS_WIDTH));
  sf2000_sdio_native_mark("native-sdio-cmdidx-reset",
                          SF2000_REG8(SF2000_SDIO_COMMAND));
  result = sf2000_sdio_native_command(
    0u, 0u, SF2000_SDIO_NATIVE_BC,
    SF2000_SDIO_NATIVE_NO_RESPONSE, 0, NULL);
  if (result != 0)
    return result;
  result = sf2000_sdio_native_command(
    8u, 0x1aau, SF2000_SDIO_NATIVE_BCR,
    SF2000_SDIO_NATIVE_R7, 0, &response);
  if (result != 0)
    {
      legacy = 1;
      result = sf2000_sdio_native_restart_identification();
      if (result != 0)
        return result;
    }
  else if ((response & 0xfffu) != 0x1aau)
    {
      /* CMD8 is not implemented by SD v1.x cards.  They commonly complete
       * the command with an R1 illegal-command response instead of timing
       * out.  The HC15xx can also return a completed but malformed R7 such as
       * 0x900/0x920.  Do not reset the host again after a completed but
       * ambiguous response: the known-good abe34a2 path kept the controller
       * session intact and immediately used the SD-v1-safe zero-argument OCR
       * probe.  Restarting here was introduced later and run 288 stopped
       * immediately after that extra CMD0, before CMD55/ACMD41 could complete.
       * Promote only if ACMD41 explicitly advertises HCS. */
      legacy = 1;
      sf2000_sdio_native_mark("native-sdio-cmd8-legacy", response);
    }

  /* The safe zero-argument probe also handles SDHC cards whose CMD8 response
   * is damaged by HC15xx framing: promote to the modern OCR as soon as
   * ACMD41 advertises high-capacity support. */
  ocr_argument = legacy ? 0u : SF2000_SDIO_NATIVE_OCR;
  sf2000_sdio_native_mark("native-sdio-ocr-argument", ocr_argument);
  for (attempt = 0u; attempt < SF2000_SDIO_NATIVE_OCR_ATTEMPTS; attempt++)
    {
      unsigned int command_retry;

      result = -ETIMEDOUT;
      for (command_retry = 0u;
           command_retry < SF2000_SDIO_NATIVE_OCR_COMMAND_RETRIES;
           command_retry++)
        {
          result = sf2000_sdio_native_command(
            55u, 0u, SF2000_SDIO_NATIVE_BCR,
            SF2000_SDIO_NATIVE_R1, 0, &response);
          if (result == 0)
            break;
          if (result != -ETIMEDOUT)
            return result;
          sf2000_sdio_native_mark("native-sdio-ocr-cmd55-retry",
                                  command_retry + 1u);
          up_udelay(SF2000_SDIO_NATIVE_OCR_RETRY_DELAY_US);
        }
      if (result != 0)
        {
          /* A card still finishing its internal initialization after ACMD41
           * may drop CMD55 for a bounded window.  This is not a card
           * failure: keep polling the OCR pair inside the outer attempt
           * budget instead of aborting identification and restarting from
           * CMD0, which interrupts the card's init and can wedge it
           * permanently.  The controller recovery above un-sticks the
           * engine between polls. */
          sf2000_sdio_native_mark("native-sdio-ocr-cmd55-busy", 1u);
          up_udelay(SF2000_SDIO_NATIVE_OCR_RETRY_DELAY_US);
          continue;
        }

      result = sf2000_sdio_native_command(
        41u, ocr_argument,
        SF2000_SDIO_NATIVE_BCR,
        SF2000_SDIO_NATIVE_R3, 0, &response);
      if (result == -ETIMEDOUT)
        {
          sf2000_sdio_native_mark("native-sdio-ocr-cmd41-retry", 1u);
          up_udelay(SF2000_SDIO_NATIVE_OCR_RETRY_DELAY_US);
          continue;
        }
      if (result != 0)
        return result;
      if (attempt < 8u && g_sf2000_sdio_native_waits < 24u)
        sf2000_sdio_native_mark("native-sdio-ocr-resp", response);
      if ((response & 0x80000000u) != 0u)
        break;
      if (ocr_argument == 0u && (response & 0x40000000u) != 0u)
        {
          ocr_argument = SF2000_SDIO_NATIVE_OCR;
          sf2000_sdio_native_mark("native-sdio-ocr-modern", response);
        }
      /* ACMD41 may leave a card internally busy for several milliseconds.
       * A one-millisecond retry can issue CMD55 while DAT0 is still held and
       * turn a valid card into the repeated timeout seen in runs 272/276. */
      up_udelay(SF2000_SDIO_NATIVE_OCR_RETRY_DELAY_US);
    }
  if (attempt == SF2000_SDIO_NATIVE_OCR_ATTEMPTS)
    {
      sf2000_sdio_native_mark("native-sdio-ocr-timeout", attempt);
      return -ETIMEDOUT;
    }
  g_sf2000_sdio_native.high_capacity =
    (response & 0x40000000u) != 0u;

  result = sf2000_sdio_native_command(
    2u, 0u, SF2000_SDIO_NATIVE_BCR,
    SF2000_SDIO_NATIVE_R2, 0, NULL);
  if (result != 0)
    return result;
  result = sf2000_sdio_native_command(
    3u, 0u, SF2000_SDIO_NATIVE_BCR,
    SF2000_SDIO_NATIVE_R6, 0, &response);
  if (result != 0)
    return result;
  g_sf2000_sdio_native.rca = (uint16_t)(response >> 16);
  if (g_sf2000_sdio_native.rca == 0u)
    g_sf2000_sdio_native.rca = 1u;
  result = sf2000_sdio_native_command(
    9u, (uint32_t)g_sf2000_sdio_native.rca << 16,
    SF2000_SDIO_NATIVE_AC,
    SF2000_SDIO_NATIVE_R2, 0, NULL);
  if (result != 0)
    return result;
  result = sf2000_sdio_native_command(
    7u, (uint32_t)g_sf2000_sdio_native.rca << 16,
    SF2000_SDIO_NATIVE_AC,
    SF2000_SDIO_NATIVE_R1, 0, &response);
  if (result != 0)
    return result;
  if (!g_sf2000_sdio_native.high_capacity)
    {
      result = sf2000_sdio_native_command(
        16u, SF2000_SDIO_NATIVE_SECTOR, SF2000_SDIO_NATIVE_AC,
        SF2000_SDIO_NATIVE_R1, 0, &response);
      if (result != 0)
        return result;
    }

  /* Use the same 4-bit encoding as the Linux/vendor host after card select.
   * If an old card rejects ACMD6, retain the already-working 1-bit mode. */
  result = sf2000_sdio_native_command(
    55u, (uint32_t)g_sf2000_sdio_native.rca << 16,
    SF2000_SDIO_NATIVE_AC,
    SF2000_SDIO_NATIVE_R1, 0, &response);
  if (result == 0)
    {
      result = sf2000_sdio_native_command(
        6u, 2u, SF2000_SDIO_NATIVE_AC,
        SF2000_SDIO_NATIVE_R1, 0, &response);
      if (result == 0)
        sf2000_sdio_native_set_bus(4u);
    }
  if (result != 0)
    sf2000_sdio_native_set_bus(1u);
  sf2000_sdio_native_set_clock(SF2000_SDIO_NATIVE_MAX_CLOCK);
  g_sf2000_sdio_native.ready = 1u;
  sf2000_sdio_native_mark(
    "native-sdio-ready", (uint32_t)g_sf2000_sdio_native.rca |
    ((uint32_t)g_sf2000_sdio_native.high_capacity << 31) |
    ((uint32_t)g_sf2000_sdio_native.bus_width << 24));
  return 0;
}

static int sf2000_sdio_native_transfer(void *buffer, uint32_t sector,
                                       uint32_t count)
{
  uintptr_t start = (uintptr_t)buffer;
  uint32_t physical = (uint32_t)(start & SF2000_SDIO_NATIVE_PHYS_MASK);
  uint32_t argument = sector;
  uint32_t length = count * SF2000_SDIO_NATIVE_SECTOR;
  uint8_t opcode = count == 1u ? 17u : 18u;
  uint8_t command_control =
    sf2000_sdio_native_command_control(SF2000_SDIO_NATIVE_ADTC,
                                       SF2000_SDIO_NATIVE_R1, 1);
  uint8_t command_index = 0x40u | opcode;
  uint8_t status = 0u;
  uint32_t response = 0u;
  int result;

  if (!g_sf2000_sdio_native.high_capacity)
    {
      if (sector > 0x007fffffu)
        return -EOVERFLOW;
      argument = sector * SF2000_SDIO_NATIVE_SECTOR;
    }
  /* Clear terminal state before touching the next DMA descriptor.  The
   * vendor hc15_run_command() does this before block/DMA setup, not after the
   * descriptor has been programmed; retaining that boundary avoids carrying a
   * previous transfer's completion into the new data phase. */
  sf2000_sdio_native_clear_pending();
  /* Mirror the identification path: a previous transfer or command that left
   * the start bit latched must be recovered before the RMW start write below
   * can raise a fresh edge. */
  if ((SF2000_REG8(SF2000_SDIO_RESP_CTRL) & 1u) != 0u)
    sf2000_sdio_native_recover_controller();
  up_flush_dcache(start, start + length);
  SF2000_REG16(SF2000_SDIO_BLOCK_SIZE) = SF2000_SDIO_NATIVE_SECTOR;
  SF2000_REG8(SF2000_SDIO_BLOCK_COUNT) = (uint8_t)(count - 1u);
  SF2000_REG8(SF2000_SDIO_COUNT_HI) = (uint8_t)((count - 1u) >> 8);
  SF2000_REG32(SF2000_SDIO_DMA_RD_ADDR) = physical;
  SF2000_REG32(SF2000_SDIO_DMA_RD_LEN) = length;
  /* The source Linux/vendor host writes the DMA start as a 32-bit value. */
  SF2000_REG32(SF2000_SDIO_DMA_CTRL) = SF2000_SDIO_NATIVE_DMA_START;
  SF2000_REG32(SF2000_SDIO_ARGUMENT) = argument;
  SF2000_REG8(SF2000_SDIO_COMMAND) = command_index;
  SF2000_REG8(SF2000_SDIO_RESP_CTRL) = command_control;
  /* Read-modify-write the start bit, matching hc_mmc_host_hw_start_cmd. */
  SF2000_REG8(SF2000_SDIO_RESP_CTRL) =
    (uint8_t)(SF2000_REG8(SF2000_SDIO_RESP_CTRL) | 1u);
  sf2000_sdio_native_io_barrier();
  result = sf2000_sdio_native_wait(opcode, command_control,
                                   SF2000_SDIO_NATIVE_R1, NULL, &status);
  if (result == 0)
    {
      response = sf2000_sdio_native_short_response(NULL, NULL);
      (void)response;
      /* up_invalidate_dcache is a no-op on this target, but the DMA wrote
       * fresh card data to `start` through the bus; the CPU must not see
       * stale cached lines.  asm volatile keeps the sweep in the binary. */
      {
        uintptr_t p = start & ~(uintptr_t)15u;
        uintptr_t end = start + length;

        __asm__ volatile(
          "1:\n\t"
          "sltu $8, %0, %1\n\t"
          "beq $8, $zero, 2f\n\t"
          "nop\n\t"
          "cache 0x11, 0(%0)\n\t"
          "addiu %0, %0, 16\n\t"
          "b 1b\n\t"
          "nop\n\t"
          "2:\n\t"
          "sync"
          : "+r"(p)
          : "r"(end)
          : "$8", "memory");
      }
    }
  if (result == 0 && count > 1u)
    result = sf2000_sdio_native_command(
      12u, 0u, SF2000_SDIO_NATIVE_AC,
      SF2000_SDIO_NATIVE_R1, 0, &response);
  if (g_sf2000_sdio_native_reads < 12u || result != 0)
    {
      sf2000_sdio_native_mark("native-sdio-lba", sector);
      sf2000_sdio_native_mark("native-sdio-blocks", count);
      sf2000_sdio_native_mark("native-sdio-dma", physical);
      sf2000_sdio_native_mark("native-sdio-sample0",
                              *(const uint32_t *)(uintptr_t)buffer);
      sf2000_sdio_native_mark("native-sdio-sample1",
                              *((const uint32_t *)(uintptr_t)buffer + 1));
      if (result != 0)
        sf2000_sdio_native_mark("native-sdio-read-fail",
                                sector | ((uint32_t)status << 24));
    }
  g_sf2000_sdio_native_reads++;
  return result;
}

int sf2000_sdio_read(uint8_t drive, void *buffer, uint32_t sector,
                     uint32_t count)
{
  uint8_t *destination = buffer;
  uint32_t completed = 0u;

  if (drive != 0u || buffer == NULL || count == 0u ||
      ((uintptr_t)buffer & 31u) != 0u ||
      ((uintptr_t)buffer & (SF2000_SDIO_NATIVE_SECTOR - 1u)) != 0u)
    return -EINVAL;

  while (completed < count)
    {
      uint32_t chunk = count - completed;
      unsigned int attempt;

      if (chunk > SF2000_SDIO_NATIVE_MAX_BLOCKS)
        chunk = SF2000_SDIO_NATIVE_MAX_BLOCKS;
      for (attempt = 0u; attempt < 2u; attempt++)
        {
          int result;

          if (!g_sf2000_sdio_native.ready &&
              sf2000_sdio_native_card_init() != 0)
            {
              g_sf2000_sdio_native.ready = 0u;
              /* Card identification is bounded to one second, but a failed
               * identification may be retried once.  Give each retry its own
               * storage-watchdog window instead of letting two valid bounded
               * attempts add up to the two-second deadline. */
              sf2000_watchdog_storage_begin(
                sector + completed);
              sf2000_retained_mark("native-sdio-card-retry",
                                   SF2000_RETAINED_KIND_BOOT, attempt + 1u);
              continue;
            }
          result = sf2000_sdio_native_transfer(
            destination + completed * SF2000_SDIO_NATIVE_SECTOR,
            sector + completed, chunk);
          if (result == 0)
            break;
          sf2000_sdio_native_mark("native-sdio-reinit", (uint32_t)-result);
          g_sf2000_sdio_native.ready = 0u;
          sf2000_watchdog_storage_begin(sector + completed);
        }
      if (attempt == 2u)
        return -EIO;
      completed += chunk;
    }
  return 0;
}

int sf2000_sdio_reinitialize(void)
{
  unsigned int attempt;
  int result;

  /* A physical HC15xx transfer can report terminal success without updating
   * its DMA destination.  A normal command retry cannot distinguish that
   * state from valid card data, so give the filesystem validator a bounded
   * way to restart both host and card identification from CMD0. */
  sf2000_sdio_native_mark("native-sdio-mount-reinit",
                          g_sf2000_sdio_native_reads);
  result = -EIO;
  for (attempt = 0u; attempt < 2u; attempt++)
    {
      g_sf2000_sdio_native.ready = 0u;
      result = sf2000_sdio_native_card_init();
      if (result == 0)
        break;
      sf2000_sdio_native_mark("native-sdio-mount-retry-card",
                              (attempt << 16) | (uint32_t)-result);
    }
  sf2000_sdio_native_mark("native-sdio-mount-reinit-result",
                          result == 0 ? 0u : (uint32_t)-result);
  return result;
}

#else

#define SF2000_SDIO_SECTOR_SIZE       512u
/*
 * The vendor request layer gives a data phase roughly 100 ms before its
 * timeout worker resets the HC15xx host.  The old standalone path polled for
 * only 20 ms, which made a perfectly valid FAT directory look unavailable
 * when an SD card briefly took longer to return one sector (logn046 stopped
 * at root-directory LBA 0x74c2).  Keep the wait bounded, but use the same
 * data-phase budget as the known-good vendor contract.
 */
#define SF2000_SDIO_POLL_LIMIT        100000u
#define SF2000_SDIO_COMMAND_READ_ONE  17u
#define SF2000_SDIO_RESPONSE_DATA_R1  0x98u
#define SF2000_SDIO_DMA_ENABLE        0x20u
#define SF2000_SDIO_DMA_START         0x01u
#define SF2000_SDIO_DMA_DONE          0x40u
#define SF2000_SDIO_DMA_ERROR         0x80u
#define SF2000_KSEG_PHYS_MASK         0x1fffffffu

struct sf2000_sdio_profile
{
  uint8_t clock_low;
  uint8_t clock_high;
  uint8_t bus_width;
  uint8_t timing;
};

static void sf2000_sdio_profile_save(struct sf2000_sdio_profile *profile)
{
  profile->clock_low = SF2000_REG8(SF2000_SDIO_BASE + 0x03u);
  profile->clock_high = SF2000_REG8(SF2000_SDIO_CLKDIV_HI);
  profile->bus_width = SF2000_REG8(SF2000_SDIO_BUS_WIDTH);
  profile->timing = SF2000_REG8(SF2000_SDIO_TIMING);
}

static void sf2000_sdio_profile_restore(
  const struct sf2000_sdio_profile *profile)
{
  SF2000_REG8(SF2000_SDIO_BASE + 0x03u) = profile->clock_low;
  SF2000_REG8(SF2000_SDIO_CLKDIV_HI) = profile->clock_high;
  SF2000_REG8(SF2000_SDIO_BUS_WIDTH) = profile->bus_width;
  SF2000_REG8(SF2000_SDIO_TIMING) = profile->timing;
}

static void sf2000_sdio_recover(const struct sf2000_sdio_profile *profile)
{
  uint32_t reset = SF2000_REG32(SF2000_SDIO_RESET_GATE);

  /* Reset only the host IP.  The card remains powered and selected, so the
   * inherited divider, width, and timing profile can be restored directly. */
  SF2000_REG32(SF2000_SDIO_RESET_GATE) = reset | SF2000_SDIO_RESET_BIT;
  up_udelay(5);
  SF2000_REG32(SF2000_SDIO_RESET_GATE) =
    reset & ~SF2000_SDIO_RESET_BIT;
  up_udelay(5);
  sf2000_sdio_profile_restore(profile);
  SF2000_REG8(SF2000_SDIO_PIO_CTRL) = 0u;
  SF2000_REG8(SF2000_SDIO_DMA_CTRL) = SF2000_SDIO_DMA_ENABLE;
  /* Give the card and the reset state machine a short settling interval
   * before the next command.  This is intentionally much shorter than the
   * data timeout and does not turn a failed read into an unbounded wait. */
  up_udelay(1000);
  sf2000_retained_mark("nuttx-sdio-recovered",
                       SF2000_RETAINED_KIND_BOOT, reset);
}

static int sf2000_sdio_read_one(void *buffer, uint32_t sector)
{
  static int cache_contract_reported;
  struct sf2000_sdio_profile profile;
  uintptr_t start = (uintptr_t)buffer;
  uint32_t physical = (uint32_t)(start & SF2000_KSEG_PHYS_MASK);
  irqstate_t flags;
  unsigned int attempt;

  if (!cache_contract_reported)
    {
      sf2000_retained_mark("nuttx-sdio-cache-fixed",
                           SF2000_RETAINED_KIND_BOOT,
                           ((uint32_t)CONFIG_MIPS32_DCACHE_SIZE << 8) |
                           CONFIG_MIPS32_DLINE_SIZE);
      cache_contract_reported = 1;
    }

  sf2000_sdio_profile_save(&profile);
  for (attempt = 0; attempt < 2u; attempt++)
    {
      uint8_t dma_status = 0u;
      unsigned int poll;

      /* A DMA read must not race a dirty KSEG0 alias.  Flush before handing
       * ownership to the controller and invalidate again before CPU use. */
      up_flush_dcache(start, start + SF2000_SDIO_SECTOR_SIZE);
      flags = enter_critical_section();

      dma_status = SF2000_REG8(SF2000_SDIO_DMA_CTRL);
      if (dma_status != 0u)
        {
          SF2000_REG8(SF2000_SDIO_DMA_CTRL) = dma_status;
        }
      SF2000_REG16(SF2000_SDIO_BLOCK_SIZE) = SF2000_SDIO_SECTOR_SIZE;
      SF2000_REG8(SF2000_SDIO_BLOCK_COUNT) = 0u;
      SF2000_REG8(SF2000_SDIO_COUNT_HI) = 0u;
      SF2000_REG32(SF2000_SDIO_DMA_RD_ADDR) = physical;
      SF2000_REG32(SF2000_SDIO_DMA_RD_LEN) = SF2000_SDIO_SECTOR_SIZE;
      /* The inherited stock-host mode uses byte control writes and requires
       * both the memory-DMA state and start bit, matching its 0x20 -> 0x21
       * sequence. */
      SF2000_REG8(SF2000_SDIO_DMA_CTRL) = SF2000_SDIO_DMA_ENABLE;
      SF2000_REG8(SF2000_SDIO_DMA_CTRL) =
        SF2000_SDIO_DMA_ENABLE | SF2000_SDIO_DMA_START;
      SF2000_REG32(SF2000_SDIO_ARGUMENT) = sector;
      SF2000_REG8(SF2000_SDIO_COMMAND) =
        (SF2000_REG8(SF2000_SDIO_COMMAND) & 0x40u) |
        SF2000_SDIO_COMMAND_READ_ONE;
      SF2000_REG8(SF2000_SDIO_RESP_CTRL) =
        SF2000_SDIO_RESPONSE_DATA_R1;
      SF2000_REG8(SF2000_SDIO_RESP_CTRL) |= 1u;

      for (poll = 0u; poll < SF2000_SDIO_POLL_LIMIT; poll++)
        {
          dma_status = SF2000_REG8(SF2000_SDIO_DMA_CTRL);
          if ((dma_status & (SF2000_SDIO_DMA_DONE |
                             SF2000_SDIO_DMA_ERROR)) != 0u)
            {
              break;
            }
          up_udelay(1);
        }
      if (dma_status != 0u)
        {
          SF2000_REG8(SF2000_SDIO_DMA_CTRL) = dma_status;
        }
      leave_critical_section(flags);

      if (poll < SF2000_SDIO_POLL_LIMIT &&
          (dma_status & SF2000_SDIO_DMA_DONE) != 0u &&
          (dma_status & SF2000_SDIO_DMA_ERROR) == 0u)
        {
          /* up_invalidate_dcache is a no-op; invalidate the DMA destination's
           * cached lines explicitly so the CPU reads the fresh card data. */
          {
            uintptr_t p = start & ~(uintptr_t)15u;
            uintptr_t end = start + SF2000_SDIO_SECTOR_SIZE;

            __asm__ volatile(
              "1:\n\t"
              "sltu $8, %0, %1\n\t"
              "beq $8, $zero, 2f\n\t"
              "nop\n\t"
              "cache 0x11, 0(%0)\n\t"
              "addiu %0, %0, 16\n\t"
              "b 1b\n\t"
              "nop\n\t"
              "2:\n\t"
              "sync"
              : "+r"(p)
              : "r"(end)
              : "$8", "memory");
          }
          return 0;
        }

      sf2000_retained_mark(poll == SF2000_SDIO_POLL_LIMIT ?
                           "nuttx-sdio-timeout" : "nuttx-sdio-error",
                           SF2000_RETAINED_KIND_BOOT,
                           (sector & 0x00ffffffu) |
                           ((uint32_t)dma_status << 24));
      sf2000_sdio_recover(&profile);
    }

  return -ETIMEDOUT;
}

int sf2000_sdio_read(uint8_t drive, void *buffer, uint32_t sector,
                     uint32_t count)
{
  uint8_t *destination = buffer;
  uint32_t completed;

  if (drive != 0u || buffer == NULL || count == 0u ||
      ((uintptr_t)buffer & (SF2000_SDIO_SECTOR_SIZE - 1u)) != 0u)
    {
      return -EINVAL;
    }

  for (completed = 0u; completed < count; completed++)
    {
      int result = sf2000_sdio_read_one(
        destination + completed * SF2000_SDIO_SECTOR_SIZE,
        sector + completed);

      if (result != 0)
        {
          return result;
        }
    }
  return 0;
}

#endif
