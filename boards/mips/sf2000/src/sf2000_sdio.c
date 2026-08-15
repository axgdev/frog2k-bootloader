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
/* Fixed, codegen-independent engine settle after every no-data command
 * completion.  The -O0 profile's inflated busy loops used to supply this gap
 * accidentally; exact TIMER5 timing exposed the launch race (run 299).  20 us
 * is 8 SD clocks at the 400 kHz init rate, the minimum inter-command gap the
 * SD spec and the Linux mmc core both observe. */
#define SF2000_SDIO_NATIVE_ENGINE_SETTLE_US 20u
/* Run 300 on physical silicon read every response one command late: with the
 * full-byte ack, CMD55 returned 0x40ff8000 (the previous ACMD41 OCR) and
 * ACMD41 returned 0x120 (the previous CMD55 R1), each read roughly 30 us
 * after the terminal event.  The HC15xx delivers the response registers only
 * after the engine has drained the whole response window, which lags the
 * terminal event by about one 48-bit response (~120 us at 400 kHz) plus card
 * turnaround.  Hold that window before the response read (and therefore
 * before the next launch); the stock-ROM path that used to enumerate this
 * card paced commands this far apart naturally.  500 us is the 48-bit
 * response plus turnaround at the 400 kHz init rate, doubled for margin. */
#define SF2000_SDIO_NATIVE_RESPONSE_SETTLE_US 500u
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
/* The memory-to-card DMA engine starts with 3 (Linux hc15_start_dma:
 * data->flags & MMC_DATA_READ ? 0x01 : 0x03); writing 1 for a write would
 * arm the card-to-memory engine with a stale read address. */
#define SF2000_SDIO_NATIVE_DMA_START_WRITE 0x03u
#define SF2000_SDIO_NATIVE_DMA_DONE    0x40u
#define SF2000_SDIO_NATIVE_DMA_ERROR   0x80u
/* Post-write card busy window.  The data phase completes when the
 * controller has handed the block to the card; DAT0 then stays low while
 * the card programs its flash.  A follow-up command issued inside that
 * window can be rejected by the card, so hold one millisecond before the
 * next command on this rare, small-file path (boot.cfg). */
#define SF2000_SDIO_NATIVE_WRITE_BUSY_US 1000u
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
static uint32_t g_sf2000_sdio_native_writes;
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
  /* Hold the engine out of reset long enough (TIMER5-based up_udelay, so
   * identical at every optimization level) that the next launch cannot race
   * the reset deassertion.  Run 299 showed the engine needing a full host
   * reset between otherwise identical R3 launches, so the post-reset
   * boundary is as timing-sensitive as the post-completion one. */
  up_udelay(SF2000_SDIO_NATIVE_HOST_RESET_US);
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

void sf2000_sdio_handoff_reset(int is_linux)
{
  uint32_t reset = SF2000_REG32(SF2000_SDIO_RESET_GATE);
  int idle_result = -ENODEV;

#if !defined(SF2000_UNIFROG_HANDOFF_CLOCKON)
  /* LEAVE is the default UniFrog boundary (diagnostic "leave" mode promoted
   * to production): hand the card and controller to UniFrog exactly as the
   * bootloader used them - card identified and selected, bus at 25 MHz /
   * 4-bit, controller live.  The high-RAM handoff stub re-enters the ROM
   * FatFs (f_mount opt=1) for every image, so this mode only changes what
   * that ROM re-entry finds: a live controller session instead of a
   * post-reset one, matching the stock bisrv -> vendor app boundary.
   * Run 322 pinned the intermittent UniFrog hang to the post-reset re-entry:
   * the vendor disk layer skips its own re-init when the FatFs object says
   * mounted, and a card CMD0'd to idle (unselected) at the identification
   * clock leaves its first read waiting forever on a response that never
   * comes (the vendor poll loop has no timeout).  Run 338 proved the clocked
   * re-init boundary could still wedge; LEAVE removes the wedge by keeping
   * the card selected on the live bus, which is the state the stock firmware
   * hands to its own apps.  Linux keeps the neutral CMD0+reset path below
   * (its loader re-enters the ROM FatFs and programs its own clock). */
  if (is_linux == 0)
    {
      /* DMA_CTRL is a mixed control/status register and the native driver
       * normally writes back only the terminal-ack bits.  At handoff no DMA
       * is in flight (the staged image was fully read), so a full zero is
       * the neutral state the vendor driver expects when it re-arms its own
       * commands. */
      SF2000_REG8(SF2000_SDIO_DMA_CTRL) = 0u;
      g_sf2000_sdio_native.ready = 0u;
      up_udelay(1000u);
      sf2000_retained_mark("nuttx-sdio-handoff-mode",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      return;
    }
#endif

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

#if defined(SF2000_UNIFROG_HANDOFF_CLOCKON)
  /* CLOCKON A/B variant (the run-322 clocked-bus fix): after the IP reset,
   * re-arm the 400 kHz identification divider and keep force-clock set, so
   * the ROM FatFs re-mount and the incoming RTOS always have a clocked bus.
   * Kept only as the build-time alternative to LEAVE (the production
   * default) so the two boundaries stay comparable on hardware. */
  if (is_linux == 0)
    {
      sf2000_sdio_native_set_clock(SF2000_SDIO_NATIVE_INIT_CLOCK);
      SF2000_REG8(SF2000_SDIO_BUS_WIDTH) =
        SF2000_REG8(SF2000_SDIO_BUS_WIDTH) | 0x01u;
      up_udelay(1000u);
      sf2000_retained_mark("nuttx-sdio-handoff-mode",
                           SF2000_RETAINED_KIND_BOOT, 2u);
      return;
    }
#endif

  /* Deterministic neutral handoff for Linux: also clear the force-clock bit
   * (BUS bit 0), matching the Linux hc15_recover_controller contract.  The
   * production identification never sets it, but the probe build's Phase-5
   * cells do, and a probe residue must not leak into a stock OS. */
  SF2000_REG8(SF2000_SDIO_BUS_WIDTH) =
    SF2000_REG8(SF2000_SDIO_BUS_WIDTH) & ~0x01u;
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
  /* Acknowledge the completion by writing the complete observed IRQ byte
   * back, exactly as the vendor host (hc_mmc_host_hw_get_and_clear_irq:
   * lbu $3,48($2) / sb $3,48($2)) and the Linux hc15 driver (hc15_wait_irq:
   * writeb(irq, HC15_REG_IRQSTS)) do.  This mixed control/status byte holds
   * the engine's terminal latches as well as control bits.  The terminal
   * bits are write-1-to-clear; acknowledging only the 0xc0 mask leaves any
   * other latched status bit set.  On physical HC15xx silicon an R3 (ACMD41)
   * completion latches exactly such residual bits, and the next launch then
   * wedges until a full host reset clears them (run 299's every-other
   * toggle: success -> wedge -> recover -> success, unaffected by any inter-
   * command delay).  Writing the observed byte back clears every latched
   * status bit while preserving control bits, which is why both working
   * drivers use it.  The write is strictly post-completion: for a data
   * phase this ack runs only after DONE, so a control bit written back
   * cannot abort a live transfer.  The pre-command drain in
   * sf2000_sdio_native_clear_pending() intentionally keeps the masked 0xc0
   * write, matching Linux's hc15_clear_pending_irq(): that boundary runs
   * before a fresh launch and must not rewrite control bits; this one runs
   * after completion when the engine is idle. */
  SF2000_REG8(SF2000_SDIO_DMA_CTRL) = irq;
  /* A command accepted by the engine can still leave CMDCTL bit 0 latched
   * for a short window after the terminal event: the HC15xx clears the start
   * bit only when the engine reaches its fully-idle state.  Run 296 captured
   * this on the device (CMD8 completed with DONE while cmdctl still read
   * 0x43) and the very next CMD55 then wedged with the start bit latched for
   * the full 200 ms budget.  Linux's mmc core naturally spaces requests far
   * enough apart that the engine is idle before the next launch; a native
   * launch a few microseconds after DONE races the clear.  Wait a bounded
   * window here; if the engine never settles, report a timeout so the caller
   * recovers the host before reprogramming.  When the start bit has already
   * cleared, still hold the fixed SF2000_SDIO_NATIVE_ENGINE_SETTLE_US gap so
   * the next launch cannot race the engine's response-path drain. */
  if (result == 0)
    {
      unsigned int settle;

      if ((command & 1u) != 0u)
        {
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
      /* Run 300 read every response one command late: the HC15xx delivers
       * the response registers only after the engine drains the response
       * window, which lags the terminal event by about one 48-bit response
       * (~120 us at 400 kHz) plus card turnaround.  The reads then happened
       * ~30 us after DONE, inside that window, so CMD55 returned the
       * previous ACMD41 OCR and ACMD41 returned the previous CMD55 R1, and
       * the OCR loop never saw the ready bit.  Data commands already have
       * their response by DONE (it precedes the data phase), so the longer
       * settle applies only to no-data response commands; no-data commands
       * without a response keep the short engine settle.  The settle also
       * keeps the next launch from racing the response drain (the run
       * 296-301 wedge signature).
       *
       * The settle is a fixed controller latency, not a bus-proportional
       * window: run 300 measured the HC15xx delivering the response
       * registers roughly 30 us after the terminal event (the engine drains
       * the whole response window first), which is a hardware pipeline
       * delay independent of the bus clock.  Scaling it by the clock ratio
       * as if it were 1/f (commit 6b805a2) clamped the runtime settle to
       * 20 us at 25 MHz, below the documented delivery lag, so the fixed
       * budget is restored.  The 6b805a2 change set (scaled settle, wider
       * file chunk, R1 check) is the suspected trigger of the UniFrog
       * handoff stall seen on runs 305/307/309 (run 302's fixed-budget
       * build booted Linux and UniFrog cleanly); the A/B hardware test
       * isolates which variable it was.  The cost is ~500 us per CMD12
       * (one per multi-block read); the response settle is what makes the
       * R1/R7/R3 reads trustworthy, so the fixed budget stays. */
      if (result == 0 && (command_control & 0x08u) == 0u)
        {
          if (response != SF2000_SDIO_NATIVE_NO_RESPONSE)
            up_udelay(SF2000_SDIO_NATIVE_RESPONSE_SETTLE_US);
          else
            up_udelay(SF2000_SDIO_NATIVE_ENGINE_SETTLE_US);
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
   * RESP_CTRL programming can leave the HC15xx response/IRQ latches
   * associated with the previous command; run 287 reproduced that as CMD55
   * returning the stale CMD8 response followed by an ACMD41 timeout. */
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
  /* Run 299 characterized a launch race on physical HC15xx silicon at -O2:
   * the same R3 command could complete normally, return a stale response
   * instantly (the start-bit write dropped, so the wait read the previous
   * completion's residue), or wedge with the start bit latched and no
   * terminal event.  A dropped launch is indistinguishable from a
   * completion on the register interface (start clear, no terminal IRQ),
   * so -- like the vendor host and the Linux mmc core -- the driver does
   * not attempt launch verification here: the callers validate every
   * response (CMD8 echo, CMD55 APP_CMD, OCR ready bit) and retry, and the
   * full-byte completion ack below removes the residual engine state that
   * caused the drops in the first place.  The -O0 profile's inflated busy
   * loops masked the race; exact TIMER5 timing exposed it. */
  result = sf2000_sdio_native_wait(opcode, command_control, response,
                                   NULL, NULL);
  if (result != 0)
    {
      /* The engine latched the start bit but never produced a terminal
       * event, or reported an error.  Linux hc15_wait_irq recovers the
       * controller when its poll loop fails; this driver extends that to
       * every non-successful wait (including normalized-status CRC/timeout
       * errors, where the host reset preserves card state and the caller
       * retries anyway), so the caller's retry or the OCR poll always
       * launches from a clean engine instead of timing out forever
       * (run 291). */
      if ((SF2000_REG8(SF2000_SDIO_RESP_CTRL) & 1u) != 0u)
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

#if !defined(SF2000_NUTTX_STORAGE_PROBE)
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
#endif /* !SF2000_NUTTX_STORAGE_PROBE */

#if defined(SF2000_NUTTX_STORAGE_PROBE)

/*
 * On-device HC15xx characterization probe (diagnostic build only).
 *
 * Run 298 proved the -O2 identification failure is not a wall-clock budget
 * problem: with a 500 ms command budget the engine still latches the ACMD41
 * start bit and never raises a terminal event (no DONE, no ERROR, STATUS
 * frozen at 0xec), while every R1-encoded command (CMD0/CMD8/CMD55)
 * completes instantly with the same card responses the -O0 working profile
 * saw.  The production driver is byte-identical between the working -O0 and
 * failing -O2 builds, so the difference lives in the -O2 instruction stream
 * around the R3-encoded launch.
 *
 * This probe replaces card identification in probe builds and runs a
 * bounded, read-only matrix over the identification-phase commands to
 * characterize the controller on silicon: response/class encodings, the
 * cmdidx no-data bit, launch pacing, the CMD55->ACMD41 gap, card settle
 * time, force-clock/timing, the OCR argument, and a no-CMD55 variant.  It
 * never writes to the card and never engages a data phase.  Every cell gets
 * its own storage-watchdog window; the complete matrix is left in the
 * retained journal so it survives the power-cycle that recovers it.
 */

#define SF2000_SDIO_PROBE_CMD_BUDGET_US    20000u
#define SF2000_SDIO_PROBE_ACMD41_BUDGET_US 100000u
#define SF2000_SDIO_PROBE_REGISTER_DUMPS   4u
#define SF2000_SDIO_PROBE_SKIPPED          100

struct sf2000_sdio_probe_cell
{
  uint8_t cmd55_ctl;        /* raw RESP_CTRL byte for CMD55 */
  uint8_t acmd41_ctl;       /* raw RESP_CTRL byte for ACMD41 */
  uint8_t no_data;          /* bit0: cmdidx 0x80 for CMD55, bit1: ACMD41 */
  uint8_t force_clock;      /* set BUS_WIDTH bit 0 */
  uint8_t timing;           /* TIMING register value */
  uint8_t skip_cmd55;       /* launch ACMD41 with no CMD55 prefix */
  uint8_t phase;            /* matrix phase tag */
  uint32_t acmd41_arg;      /* ACMD41 argument */
  unsigned int gap_us;      /* CMD55 completion -> ACMD41 launch delay */
  unsigned int pace_us;     /* spacing between launch register writes */
  unsigned int pre_cmd8_us; /* CMD0 completion -> CMD8 delay */
};

static const struct sf2000_sdio_probe_cell sf2000_sdio_probe_matrix[] =
{
  /* Phase 0: ACMD41 response/class encoding sweep, CMD55 fixed BCR+R1. */
  { .phase = 0, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32 },
  { .phase = 0, .cmd55_ctl = 0x12, .acmd41_ctl = 0x30 },
  { .phase = 0, .cmd55_ctl = 0x12, .acmd41_ctl = 0x12 },
  { .phase = 0, .cmd55_ctl = 0x12, .acmd41_ctl = 0x10 },
  { .phase = 0, .cmd55_ctl = 0x12, .acmd41_ctl = 0x02 },
  { .phase = 0, .cmd55_ctl = 0x12, .acmd41_ctl = 0x00 },
  { .phase = 0, .cmd55_ctl = 0x12, .acmd41_ctl = 0x3a },
  { .phase = 0, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .no_data = 0x01 },
  { .phase = 0, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .no_data = 0x02 },
  { .phase = 0, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .no_data = 0x00 },
  /* Phase 1: CMD55 encoding sweep, ACMD41 fixed BCR+R3. */
  { .phase = 1, .cmd55_ctl = 0x10, .acmd41_ctl = 0x32 },
  { .phase = 1, .cmd55_ctl = 0x02, .acmd41_ctl = 0x32 },
  { .phase = 1, .cmd55_ctl = 0x00, .acmd41_ctl = 0x32 },
  { .phase = 1, .cmd55_ctl = 0x52, .acmd41_ctl = 0x32 },
  { .phase = 1, .cmd55_ctl = 0x30, .acmd41_ctl = 0x32 },
  /* Phase 2: delay between CMD55 completion and the ACMD41 launch. */
  { .phase = 2, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .gap_us = 100u },
  { .phase = 2, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .gap_us = 1000u },
  { .phase = 2, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .gap_us = 5000u },
  { .phase = 2, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .gap_us = 25000u },
  { .phase = 2, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .gap_us = 100000u },
  /* Phase 3: spacing between the ACMD41 launch register writes. */
  { .phase = 3, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .pace_us = 1u },
  { .phase = 3, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .pace_us = 5u },
  { .phase = 3, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .pace_us = 20u },
  { .phase = 3, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .pace_us = 100u },
  /* Phase 4: idle time after CMD0 before CMD8 (card boot window). */
  { .phase = 4, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .pre_cmd8_us = 5000u },
  { .phase = 4, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .pre_cmd8_us = 25000u },
  { .phase = 4, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .pre_cmd8_us = 100000u },
  { .phase = 4, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .pre_cmd8_us = 250000u },
  /* Phase 5: force-clock and timing-register variants. */
  { .phase = 5, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .force_clock = 1 },
  { .phase = 5, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .timing = 0x50 },
  { .phase = 5, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .force_clock = 1,
    .timing = 0x50 },
  /* Phase 6: modern OCR argument and a no-CMD55 variant. */
  { .phase = 6, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32,
    .acmd41_arg = 0x40ff8000u },
  { .phase = 6, .cmd55_ctl = 0x12, .acmd41_ctl = 0x32, .skip_cmd55 = 1 }
};

#define SF2000_SDIO_PROBE_CELLS \
  (sizeof(sf2000_sdio_probe_matrix) / sizeof(sf2000_sdio_probe_matrix[0]))

struct sf2000_sdio_probe_result
{
  uint8_t irq;
  uint8_t status;
  uint8_t cmdctl;           /* last RESP_CTRL read inside the wait */
  uint8_t done;
  uint8_t start_clear;
  unsigned int wait_us;
  int result;
  /* Decoded response sampled after the terminal event at ~0/100/300/500 us,
   * to measure when the HC15xx delivers the response registers (run 300
   * read every response one command late ~30 us after DONE: the delivery
   * window can lag the terminal event by a full 48-bit response).  If the
   * value never changes from the pre-delivery residue, the registers are
   * latched at the next launch instead and the production driver needs the
   * deferred read. */
  uint32_t resp_sweep[4];
};

static unsigned int g_probe_wedge_dumps;

static void sf2000_sdio_probe_wait(struct sf2000_sdio_probe_result *out,
                                   uint8_t command_control,
                                   unsigned int budget_us)
{
  uint8_t irq = 0u;
  uint8_t status = 0u;
  uint8_t command = 0u;
  unsigned int poll;
  int result = -ETIMEDOUT;

  for (poll = 0u; poll < budget_us / 10u; poll++)
    {
      irq = SF2000_REG8(SF2000_SDIO_DMA_CTRL);
      command = SF2000_REG8(SF2000_SDIO_RESP_CTRL);
      /* Accept the same terminal events as the production wait: DONE, or a
       * start-bit clear for a no-data command. */
      if ((irq & SF2000_SDIO_NATIVE_DMA_DONE) != 0u ||
          ((command_control & 0x08u) == 0u && (command & 1u) == 0u))
        {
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
  /* Vendor/Linux parity: acknowledge by writing the complete observed IRQ
   * byte back, mirroring sf2000_sdio_native_wait() (run 299 showed the
   * masked 0xc0 acknowledgement leaves R3-specific latch bits set, wedging
   * the next launch until a host reset). */
  SF2000_REG8(SF2000_SDIO_DMA_CTRL) = irq;
  if (result == 0)
    {
      unsigned int settle;
      unsigned int sweep;

      if ((command & 1u) != 0u)
        {
          for (settle = 0u; settle < 100u; settle++)
            {
              if ((SF2000_REG8(SF2000_SDIO_RESP_CTRL) & 1u) == 0u)
                break;
              up_udelay(10u);
            }
          if ((SF2000_REG8(SF2000_SDIO_RESP_CTRL) & 1u) != 0u)
            result = -ETIMEDOUT;
        }
      /* Mirror the production response-arrival settle (run 300 read every
       * response one command late ~30 us after DONE) while sampling the
       * decoded response at ~0/100/300/500 us so the delivery window can
       * be measured on silicon.  Applies to every no-data completion,
       * including the response-less CMD0 (harmless, slightly slower) and
       * the 136-bit R2 responses of CMD2/CMD9. */
      if (result == 0 && (command_control & 0x08u) == 0u)
        {
          out->resp_sweep[0] = (uint32_t)SF2000_REG32(SF2000_SDIO_BASE + 0x14u) << 24 |
                               (uint32_t)SF2000_REG32(SF2000_SDIO_BASE + 0x10u) >> 8;
          up_udelay(100u);
          for (sweep = 1u; sweep < 4u; sweep++)
            {
              up_udelay(200u);
              out->resp_sweep[sweep] =
                (uint32_t)SF2000_REG32(SF2000_SDIO_BASE + 0x14u) << 24 |
                (uint32_t)SF2000_REG32(SF2000_SDIO_BASE + 0x10u) >> 8;
            }
        }
    }
  out->irq = irq;
  out->status = status;
  out->cmdctl = command;
  out->done = (irq & SF2000_SDIO_NATIVE_DMA_DONE) != 0u;
  out->start_clear = result == 0 && (command & 1u) == 0u;
  out->wait_us = (poll + 1u) * 10u;
  out->result = result;
}

static int sf2000_sdio_probe_command(uint8_t opcode, uint32_t argument,
                                     uint8_t command_control,
                                     unsigned int no_data,
                                     unsigned int pace_us,
                                     unsigned int budget_us,
                                     struct sf2000_sdio_probe_result *res,
                                     uint32_t *response)
{
  uint8_t command_index = 0x40u | (opcode & 0x3fu);
  uint32_t first = 0u;
  uint32_t second = 0u;
  uint32_t decoded = 0u;
  int result;

  if (no_data != 0u)
    command_index |= 0x80u;
  /* Mirror sf2000_sdio_native_command(): no launch verification (a dropped
   * start-bit write is indistinguishable from a completion on the register
   * interface), rely on the cell's response validation and the always-
   * recover-on-failure path below. */
  sf2000_sdio_native_clear_pending();
  if ((SF2000_REG8(SF2000_SDIO_RESP_CTRL) & 1u) != 0u)
    sf2000_sdio_native_recover_controller();
  SF2000_REG32(SF2000_SDIO_ARGUMENT) = argument;
  if (pace_us != 0u)
    up_udelay(pace_us);
  SF2000_REG8(SF2000_SDIO_COMMAND) = command_index;
  if (pace_us != 0u)
    up_udelay(pace_us);
  SF2000_REG8(SF2000_SDIO_RESP_CTRL) = command_control;
  if (pace_us != 0u)
    up_udelay(pace_us);
  SF2000_REG8(SF2000_SDIO_RESP_CTRL) =
    (uint8_t)(SF2000_REG8(SF2000_SDIO_RESP_CTRL) | 1u);
  sf2000_sdio_native_io_barrier();
  sf2000_sdio_probe_wait(res, command_control, budget_us);
  result = res->result;
  /* Mirror sf2000_sdio_native_command(): recover on every non-successful
   * wait so the probe characterizes the production recovery behavior. */
  if (result != 0)
    sf2000_sdio_native_recover_controller();
  if (result == 0 && response != NULL)
    {
      first = SF2000_REG32(SF2000_SDIO_BASE + 0x10u);
      second = SF2000_REG32(SF2000_SDIO_BASE + 0x14u);
      decoded = (second << 24) | (first >> 8);
      *response = decoded;
    }
  return result;
}

static void sf2000_sdio_probe_dump_regs(unsigned int cell)
{
  sf2000_retained_mark("sdio-probe-reg", SF2000_RETAINED_KIND_BOOT, cell);
  sf2000_retained_mark("sdio-probe-reg1", SF2000_RETAINED_KIND_BOOT,
    (uint32_t)SF2000_REG8(SF2000_SDIO_RESP_CTRL) |
    ((uint32_t)SF2000_REG8(SF2000_SDIO_STATUS) << 8) |
    ((uint32_t)SF2000_REG8(SF2000_SDIO_COMMAND) << 16) |
    ((uint32_t)SF2000_REG8(SF2000_SDIO_DMA_CTRL) << 24));
  sf2000_retained_mark("sdio-probe-reg2", SF2000_RETAINED_KIND_BOOT,
    SF2000_REG32(SF2000_SDIO_ARGUMENT));
  sf2000_retained_mark("sdio-probe-reg3", SF2000_RETAINED_KIND_BOOT,
    (uint32_t)SF2000_REG16(SF2000_SDIO_BLOCK_SIZE) |
    ((uint32_t)SF2000_REG8(SF2000_SDIO_BLOCK_COUNT) << 16) |
    ((uint32_t)SF2000_REG8(SF2000_SDIO_BUS_WIDTH) << 24));
  sf2000_retained_mark("sdio-probe-reg4", SF2000_RETAINED_KIND_BOOT,
    (uint32_t)SF2000_REG8(SF2000_SDIO_PIO_CTRL) |
    ((uint32_t)SF2000_REG8(SF2000_SDIO_CLKDIV_HI) << 8) |
    ((uint32_t)SF2000_REG8(SF2000_SDIO_COUNT_HI) << 16) |
    ((uint32_t)SF2000_REG8(SF2000_SDIO_TIMING) << 24));
  sf2000_retained_mark("sdio-probe-reg5", SF2000_RETAINED_KIND_BOOT,
    SF2000_REG32(SF2000_SDIO_SYS_SFCLK));
  sf2000_retained_mark("sdio-probe-reg6", SF2000_RETAINED_KIND_BOOT,
    SF2000_REG32(SF2000_SDIO_RESET_GATE));
  sf2000_retained_mark("sdio-probe-reg7", SF2000_RETAINED_KIND_BOOT,
    SF2000_REG32(SF2000_SDIO_DMA_RD_ADDR));
  sf2000_retained_mark("sdio-probe-reg8", SF2000_RETAINED_KIND_BOOT,
    SF2000_REG32(SF2000_SDIO_DMA_RD_LEN));
  sf2000_retained_mark("sdio-probe-reg9", SF2000_RETAINED_KIND_BOOT,
    SF2000_REG32(SF2000_SDIO_DMA_CTRL));
  sf2000_retained_mark("sdio-probe-regA", SF2000_RETAINED_KIND_BOOT,
    SF2000_REG32(SF2000_SDIO_BASE + 0x10u));
  sf2000_retained_mark("sdio-probe-regB", SF2000_RETAINED_KIND_BOOT,
    SF2000_REG32(SF2000_SDIO_BASE + 0x14u));
}

static uint32_t sf2000_sdio_probe_outcome(int result)
{
  if (result == SF2000_SDIO_PROBE_SKIPPED)
    return 7u;
  if (result == 0)
    return 0u;
  if (result == -ETIMEDOUT)
    return 1u;
  return 2u;
}

static int sf2000_sdio_probe_run_cell(unsigned int cell_index)
{
  const struct sf2000_sdio_probe_cell *cell =
    &sf2000_sdio_probe_matrix[cell_index];
  struct sf2000_sdio_probe_result res;
  uint32_t response = 0u;
  uint32_t flags = 0u;
  uint32_t cell_value;
  uint8_t pace_class;
  int r0 = 0;
  int r8 = SF2000_SDIO_PROBE_SKIPPED;
  int r55 = SF2000_SDIO_PROBE_SKIPPED;
  int r41 = SF2000_SDIO_PROBE_SKIPPED;

  pace_class = cell->pace_us == 0u ? 0u :
               (cell->pace_us <= 1u ? 1u :
               (cell->pace_us <= 5u ? 2u :
               (cell->pace_us <= 20u ? 3u : 4u)));

  sf2000_watchdog_storage_begin(cell_index);
  /* Run 301 showed a per-cell host reset leaves the engine dead (every
   * subsequent command returned the 0x900 response-register residue), so
   * cells share the controller session prepared once in probe_run().  Only
   * the card is returned to idle below. */
  sf2000_sdio_native_set_clock(SF2000_SDIO_NATIVE_INIT_CLOCK);
  sf2000_sdio_native_set_bus(1u);
  if (cell->force_clock != 0u)
    SF2000_REG8(SF2000_SDIO_BUS_WIDTH) =
      SF2000_REG8(SF2000_SDIO_BUS_WIDTH) | 0x01u;
  if (cell->timing != 0u)
    SF2000_REG8(SF2000_SDIO_TIMING) = cell->timing;
  up_udelay(SF2000_SDIO_NATIVE_INIT_SETTLE_US);

  r0 = sf2000_sdio_probe_command(0u, 0u, 0x04u, 0u, 0u,
                                 SF2000_SDIO_PROBE_CMD_BUDGET_US, &res,
                                 NULL);
  if (r0 != 0)
    goto log_cell;
  flags |= 0x100u;
  if (cell->pre_cmd8_us != 0u)
    up_udelay(cell->pre_cmd8_us);
  r8 = sf2000_sdio_probe_command(8u, 0x1aau, 0x42u, 1u, 0u,
                                 SF2000_SDIO_PROBE_CMD_BUDGET_US, &res,
                                 &response);
  if (r8 != 0)
    goto log_cell;
  flags |= 0x200u;
  if ((response & 0xfffu) == 0x1aau)
    flags |= 0x10u;
  sf2000_retained_mark("sdio-probe-r8", SF2000_RETAINED_KIND_BOOT,
                       (sf2000_sdio_probe_outcome(r8) << 30) |
                       (response & 0x3fffffffu));
  if (!cell->skip_cmd55)
    {
      r55 = sf2000_sdio_probe_command(55u, 0u, cell->cmd55_ctl,
                                      (cell->no_data >> 0) & 1u, 0u,
                                      SF2000_SDIO_PROBE_CMD_BUDGET_US, &res,
                                      &response);
      if (r55 == 0 && (response & 0x20u) != 0u)
        flags |= 0x08u;
      sf2000_retained_mark("sdio-probe-r55", SF2000_RETAINED_KIND_BOOT,
                           (sf2000_sdio_probe_outcome(r55) << 30) |
                           (response & 0x3fffffffu));
      if (r55 == 0 && cell->gap_us != 0u)
        up_udelay(cell->gap_us);
    }
  r41 = sf2000_sdio_probe_command(41u, cell->acmd41_arg, cell->acmd41_ctl,
                                  (cell->no_data >> 1) & 1u, cell->pace_us,
                                  SF2000_SDIO_PROBE_ACMD41_BUDGET_US, &res,
                                  &response);
  if (r41 == 0)
    {
      if (res.done != 0u)
        flags |= 0x01u;
      if (res.start_clear != 0u)
        flags |= 0x02u;
      if (response != 0u)
        flags |= 0x04u;
    }
  sf2000_retained_mark("sdio-probe-r41", SF2000_RETAINED_KIND_BOOT,
                       (sf2000_sdio_probe_outcome(r41) << 30) |
                       (response & 0x3fffffffu));
  sf2000_retained_mark("sdio-probe-acmd41", SF2000_RETAINED_KIND_BOOT,
                       ((uint32_t)res.irq << 24) |
                       ((uint32_t)res.status << 16) |
                       ((res.wait_us / 1000u) & 0xffffu));
  if (r41 == 0 || r41 == -ETIMEDOUT)
    {
      sf2000_retained_mark("sdio-probe-sweep0", SF2000_RETAINED_KIND_BOOT,
                           res.resp_sweep[0]);
      sf2000_retained_mark("sdio-probe-sweep1", SF2000_RETAINED_KIND_BOOT,
                           res.resp_sweep[1]);
      sf2000_retained_mark("sdio-probe-sweep2", SF2000_RETAINED_KIND_BOOT,
                           res.resp_sweep[2]);
      sf2000_retained_mark("sdio-probe-sweep3", SF2000_RETAINED_KIND_BOOT,
                           res.resp_sweep[3]);
    }
  if (r0 == 0 && r8 == 0 && r41 != 0 &&
      g_probe_wedge_dumps < SF2000_SDIO_PROBE_REGISTER_DUMPS)
    {
      sf2000_retained_mark("sdio-probe-wedge", SF2000_RETAINED_KIND_BOOT,
                           ((uint32_t)res.cmdctl << 24) |
                           ((uint32_t)res.irq << 16) |
                           ((uint32_t)res.status << 8) |
                           sf2000_sdio_probe_outcome(r41));
      sf2000_sdio_probe_dump_regs(cell_index);
      g_probe_wedge_dumps++;
    }

log_cell:
  /* Self-describing parameter markers so the device logs can be decoded
   * without the source table.  params2: bits 1:0 no_data, 2 force_clock,
   * 3 timing!=0, 4 skip_cmd55, 7:5 pace class (0 none, 1-4 = 1/5/20/100us),
   * 9 acmd41_arg!=0. */
  sf2000_retained_mark("sdio-probe-params", SF2000_RETAINED_KIND_BOOT,
    ((uint32_t)cell->cmd55_ctl << 24) |
    ((uint32_t)cell->acmd41_ctl << 16) |
    ((((uint32_t)(cell->gap_us / 1000u)) & 0xffu) << 8) |
    (((uint32_t)(cell->pre_cmd8_us / 1000u)) & 0xffu));
  sf2000_retained_mark("sdio-probe-params2", SF2000_RETAINED_KIND_BOOT,
    (uint32_t)(cell->no_data & 0x3u) |
    ((uint32_t)cell->force_clock << 2) |
    ((uint32_t)(cell->timing != 0u) << 3) |
    ((uint32_t)cell->skip_cmd55 << 4) |
    ((uint32_t)pace_class << 5) |
    ((cell->acmd41_arg != 0u) ? 0x200u : 0u));
  cell_value =
    ((cell_index & 0x3fu) << 26) |
    ((uint32_t)(cell->phase & 0x7u) << 23) |
    (sf2000_sdio_probe_outcome(r41) << 20) |
    (sf2000_sdio_probe_outcome(r55) << 17) |
    flags;
  sf2000_retained_mark("sdio-probe-cell", SF2000_RETAINED_KIND_BOOT,
                       cell_value);
  /* Return: 1 = ACMD41 completed with a nonzero response, 0 = completed
   * without response data, negative = failed or skipped. */
  if (r41 == 0)
    return (flags & 0x04u) != 0u ? 1 : 0;
  return -1;
}

static int sf2000_sdio_probe_finish_ident(unsigned int best_cell)
{
  const struct sf2000_sdio_probe_cell *cell =
    &sf2000_sdio_probe_matrix[best_cell];
  struct sf2000_sdio_probe_result res;
  uint32_t response = 0u;
  uint32_t ocr_argument = cell->acmd41_arg;
  unsigned int attempt;
  int result;

  sf2000_sdio_native_host_reset(SF2000_SDIO_NATIVE_HOST_RESET_US);
  sf2000_sdio_native_set_clock(SF2000_SDIO_NATIVE_INIT_CLOCK);
  sf2000_sdio_native_set_bus(1u);
  if (cell->force_clock != 0u)
    SF2000_REG8(SF2000_SDIO_BUS_WIDTH) =
      SF2000_REG8(SF2000_SDIO_BUS_WIDTH) | 0x01u;
  if (cell->timing != 0u)
    SF2000_REG8(SF2000_SDIO_TIMING) = cell->timing;
  up_udelay(SF2000_SDIO_NATIVE_INIT_SETTLE_US);

  result = sf2000_sdio_probe_command(0u, 0u, 0x04u, 0u, 0u,
                                     SF2000_SDIO_PROBE_CMD_BUDGET_US, &res,
                                     NULL);
  if (result != 0)
    return result;
  if (cell->pre_cmd8_us != 0u)
    up_udelay(cell->pre_cmd8_us);
  result = sf2000_sdio_probe_command(8u, 0x1aau, 0x42u, 1u, 0u,
                                     SF2000_SDIO_PROBE_CMD_BUDGET_US, &res,
                                     &response);
  if (result != 0)
    return result;

  for (attempt = 0u; attempt < 100u; attempt++)
    {
      if (!cell->skip_cmd55)
        {
          result = sf2000_sdio_probe_command(55u, 0u, cell->cmd55_ctl,
                                             (cell->no_data >> 0) & 1u, 0u,
                                             SF2000_SDIO_PROBE_CMD_BUDGET_US,
                                             &res, &response);
          if (result != 0)
            {
              up_udelay(SF2000_SDIO_NATIVE_OCR_RETRY_DELAY_US);
              continue;
            }
          if (cell->gap_us != 0u)
            up_udelay(cell->gap_us);
        }
      result = sf2000_sdio_probe_command(41u, ocr_argument,
                                         cell->acmd41_ctl,
                                         (cell->no_data >> 1) & 1u,
                                         cell->pace_us,
                                         SF2000_SDIO_PROBE_ACMD41_BUDGET_US,
                                         &res, &response);
      if (result != 0)
        {
          up_udelay(SF2000_SDIO_NATIVE_OCR_RETRY_DELAY_US);
          continue;
        }
      sf2000_retained_mark("sdio-probe-ocr", SF2000_RETAINED_KIND_BOOT,
                           response);
      sf2000_retained_mark("sdio-probe-ocr-attempt",
                           SF2000_RETAINED_KIND_BOOT, attempt);
      if ((response & 0x80000000u) != 0u)
        break;
      if (ocr_argument == 0u && (response & 0x40000000u) != 0u)
        ocr_argument = SF2000_SDIO_NATIVE_OCR;
      up_udelay(SF2000_SDIO_NATIVE_OCR_RETRY_DELAY_US);
    }
  if (attempt == 100u)
    return -ETIMEDOUT;
  g_sf2000_sdio_native.high_capacity =
    (response & 0x40000000u) != 0u;

  /* Tail: intentionally mirrors sf2000_sdio_native_card_init(); keep in
   * sync with the production identification tail when it evolves. */
  result = sf2000_sdio_native_command(
    2u, 0u, SF2000_SDIO_NATIVE_BCR,
    SF2000_SDIO_NATIVE_R2, 0, NULL);
  sf2000_retained_mark("sdio-probe-tail", SF2000_RETAINED_KIND_BOOT,
                       2u | ((uint32_t)(result == 0 ? 0u : -result) << 16));
  if (result != 0)
    return result;
  result = sf2000_sdio_native_command(
    3u, 0u, SF2000_SDIO_NATIVE_BCR,
    SF2000_SDIO_NATIVE_R6, 0, &response);
  sf2000_retained_mark("sdio-probe-tail", SF2000_RETAINED_KIND_BOOT,
                       3u | ((uint32_t)(result == 0 ? 0u : -result) << 16));
  if (result != 0)
    return result;
  g_sf2000_sdio_native.rca = (uint16_t)(response >> 16);
  if (g_sf2000_sdio_native.rca == 0u)
    g_sf2000_sdio_native.rca = 1u;
  result = sf2000_sdio_native_command(
    9u, (uint32_t)g_sf2000_sdio_native.rca << 16,
    SF2000_SDIO_NATIVE_AC,
    SF2000_SDIO_NATIVE_R2, 0, NULL);
  sf2000_retained_mark("sdio-probe-tail", SF2000_RETAINED_KIND_BOOT,
                       9u | ((uint32_t)(result == 0 ? 0u : -result) << 16));
  if (result != 0)
    return result;
  result = sf2000_sdio_native_command(
    7u, (uint32_t)g_sf2000_sdio_native.rca << 16,
    SF2000_SDIO_NATIVE_AC,
    SF2000_SDIO_NATIVE_R1, 0, &response);
  sf2000_retained_mark("sdio-probe-tail", SF2000_RETAINED_KIND_BOOT,
                       7u | ((uint32_t)(result == 0 ? 0u : -result) << 16));
  if (result != 0)
    return result;
  if (!g_sf2000_sdio_native.high_capacity)
    {
      result = sf2000_sdio_native_command(
        16u, SF2000_SDIO_NATIVE_SECTOR, SF2000_SDIO_NATIVE_AC,
        SF2000_SDIO_NATIVE_R1, 0, &response);
      sf2000_retained_mark("sdio-probe-tail", SF2000_RETAINED_KIND_BOOT,
                           16u | ((uint32_t)(result == 0 ? 0u : -result)
                                  << 16));
      if (result != 0)
        return result;
    }

  /* 4-bit bus upgrade is optional; retain a working 1-bit mode on failure. */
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
  sf2000_retained_mark("sdio-probe-ready", SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)g_sf2000_sdio_native.rca |
                       ((uint32_t)g_sf2000_sdio_native.high_capacity << 31) |
                       ((uint32_t)g_sf2000_sdio_native.bus_width << 24));
  return 0;
}

static int sf2000_sdio_probe_run(void)
{
  unsigned int cell;
  int best = -1;
  int best_data = -1;
  int best_any = -1;
  int result;

  memset(&g_sf2000_sdio_native, 0, sizeof(g_sf2000_sdio_native));
  g_probe_wedge_dumps = 0u;
  sf2000_sdio_native_prepare_soc();
  sf2000_sdio_native_set_clock(SF2000_SDIO_NATIVE_INIT_CLOCK);
  sf2000_sdio_native_set_bus(1u);
  sf2000_retained_mark("sdio-probe-begin", SF2000_RETAINED_KIND_BOOT,
                       SF2000_SDIO_PROBE_CELLS);

  for (cell = 0u; cell < SF2000_SDIO_PROBE_CELLS; cell++)
    {
      int acmd41 = sf2000_sdio_probe_run_cell(cell);

      /* Prefer a cell that completed ACMD41 with a real response so the
       * follow-up identification polls a meaningful OCR; fall back to any
       * completion only when no cell produced response data. */
      if (acmd41 > 0 && best_data < 0)
        best_data = (int)cell;
      if (acmd41 >= 0 && best_any < 0)
        best_any = (int)cell;
    }
  best = best_data >= 0 ? best_data : best_any;
  sf2000_retained_mark("sdio-probe-best-data", SF2000_RETAINED_KIND_BOOT,
                       best_data < 0 ? 0xffffffffu : (uint32_t)best_data);
  sf2000_retained_mark("sdio-probe-matrix-end", SF2000_RETAINED_KIND_BOOT,
                       best < 0 ? 0xffffffffu : (uint32_t)best);
  if (best < 0)
    {
      /* No encoding completed ACMD41.  Hold the complete matrix in the
       * retained journal with the watchdog stopped so a power-cycle
       * reliably recovers every cell result. */
      sf2000_retained_mark("sdio-probe-all-fail", SF2000_RETAINED_KIND_BOOT,
                           g_probe_wedge_dumps);
      sf2000_watchdog_stop();
      for (;;)
        {
          /* Hold for log recovery. */
        }
    }

  sf2000_watchdog_storage_begin(0xffffu);
  result = sf2000_sdio_probe_finish_ident((unsigned int)best);
  sf2000_retained_mark("sdio-probe-ident-result", SF2000_RETAINED_KIND_BOOT,
                       result == 0 ? 0u : (uint32_t)(-result));
  if (result != 0)
    {
      sf2000_watchdog_stop();
      for (;;)
        {
          /* Identification with the best cell failed; hold for recovery. */
        }
    }
  return 0;
}

#endif /* SF2000_NUTTX_STORAGE_PROBE */

static int sf2000_sdio_native_card_init(void)
{
#if defined(SF2000_NUTTX_STORAGE_PROBE)
  return sf2000_sdio_probe_run();
#else
  uint32_t response = 0u;
  uint32_t ocr_argument;
  unsigned int attempt;
  int result;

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
      /* CMD8 timed out at the controller level: the engine or the card is
       * not ready.  Restart the host and re-issue CMD0 before proceeding. */
      result = sf2000_sdio_native_restart_identification();
      if (result != 0)
        return result;
    }
  else if ((response & 0xfffu) != 0x1aau)
    {
      /* CMD8's echo does not match 0x1aa: either an SD v1.x card (R1
       * illegal-command instead of R7), or the HC15xx framing delivered a
       * malformed R7 such as 0x900/0x920 (run 300 read the pre-command
       * residue because the response registers update one command late).
       * This is only a hint: the OCR argument below always carries HCS, and
       * the OCR's CCS bit decides capacity.  Do not reset the host here; the
       * controller session stays intact for CMD55/ACMD41. */
      sf2000_sdio_native_mark("native-sdio-cmd8-legacy", response);
    }

  /* Always send ACMD41 with the full supported OCR plus HCS, exactly like
   * the Linux mmc core: a v1.x card ignores HCS and completes init normally,
   * while an SDHC card needs HCS to finish its power-up.  Run 300 misread
   * CMD8 as 0x900 (the pre-command residue, one command early), took the
   * legacy branch, and sent ACMD41 with argument 0; the SDHC card then
   * never set the OCR busy bit and the OCR loop wedged into the watchdog.
   * The QEMU model encodes the same physical contract: with the malformed
   * CMD8 fault mode, ACMD41(arg=0) stays busy at 0x40ff8000 forever while
   * ACMD41(HCS) returns 0xc0ff8000 ready.  CMD8's echo is therefore only a
   * hint on this controller; the OCR's CCS bit, read with correct timing
   * thanks to the response settle in sf2000_sdio_native_wait(), decides
   * capacity. */
  ocr_argument = SF2000_SDIO_NATIVE_OCR;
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
#endif /* SF2000_NUTTX_STORAGE_PROBE */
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
      /* Validate the R1 status field of the data command the way the Linux
       * mmc core does (mmc_check_result, R1_STATUS mask 0xfff9c000): a card
       * can answer a block read with a genuine error (out of range,
       * address error, block length, CRC, ECC, illegal command) even when
       * the controller's DMA engine raises DONE.  Relying on the DMA error
       * bit alone would let such a card feed a garbage sector into the
       * filesystem validator.  The error mask excludes the current-state
       * and APP_CMD bits so a healthy card mid-transfer is never rejected.
       * A flagged error fails the transfer here and the caller's retry path
       * re-identifies the card before retrying the sector. */
      if ((response & 0xfff9c000u) != 0u)
        {
          sf2000_sdio_native_mark("native-sdio-r1-error",
                                  response & 0xfff9c000u);
          result = -EIO;
        }
      if (result == 0)
        {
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

/* Memory-to-card data phase, mirroring sf2000_sdio_native_transfer with the
 * write register pair and the write command encoding.  The HC15xx exposes
 * independent DMA pairs: 0x20/0x28 for card-to-memory, 0x24/0x2c for
 * memory-to-card, and the engine is armed through the same DMA_CTRL byte
 * with a different start value (3 for writes).  Linux writes the data-write
 * bit into the command index as well (hc15_run_command: !read_data ->
 * cmdidx |= 0x80), so the 0x80 bit distinguishes a write data phase from a
 * read data phase, mirroring the no-data bit used for CMD55/CMD12. */
static int sf2000_sdio_native_transfer_write(const void *buffer,
                                             uint32_t sector,
                                             uint32_t count)
{
  uintptr_t start = (uintptr_t)buffer;
  uint32_t physical = (uint32_t)(start & SF2000_SDIO_NATIVE_PHYS_MASK);
  uint32_t argument = sector;
  uint32_t length = count * SF2000_SDIO_NATIVE_SECTOR;
  uint8_t opcode = count == 1u ? 24u : 25u;
  uint8_t command_control =
    sf2000_sdio_native_command_control(SF2000_SDIO_NATIVE_ADTC,
                                       SF2000_SDIO_NATIVE_R1, 0);
  uint8_t command_index = 0x40u | opcode | 0x80u;
  uint8_t status = 0u;
  uint32_t response = 0u;
  int result;

  if (!g_sf2000_sdio_native.high_capacity)
    {
      if (sector > 0x007fffffu)
        return -EOVERFLOW;
      argument = sector * SF2000_SDIO_NATIVE_SECTOR;
    }
  sf2000_sdio_native_clear_pending();
  if ((SF2000_REG8(SF2000_SDIO_RESP_CTRL) & 1u) != 0u)
    sf2000_sdio_native_recover_controller();
  /* The DMA engine reads the payload from RAM.  up_flush_dcache is a no-op
   * on this target, but any dirty cached lines for the write buffer must
   * reach RAM before the engine starts: run 327 built the directory-entry
   * sector through the cache and the write DMA pushed stale RAM (leftover
   * data-sector read-backs) over the bios/ directory, emptying it.  A real
   * Hit Writeback Invalidate sweep (cache 0x15) mirrors the read path's
   * cache 0x11 sweep; asm volatile keeps it in the binary. */
  {
    uintptr_t p = start & ~(uintptr_t)15u;
    uintptr_t flush_end = start + length;

    __asm__ volatile(
      "1:\n\t"
      "sltu $8, %0, %1\n\t"
      "beq $8, $zero, 2f\n\t"
      "nop\n\t"
      "cache 0x15, 0(%0)\n\t"
      "addiu %0, %0, 16\n\t"
      "b 1b\n\t"
      "nop\n\t"
      "2:\n\t"
      "sync"
      : "+r"(p)
      : "r"(flush_end)
      : "$8", "memory");
  }
  SF2000_REG16(SF2000_SDIO_BLOCK_SIZE) = SF2000_SDIO_NATIVE_SECTOR;
  SF2000_REG8(SF2000_SDIO_BLOCK_COUNT) = (uint8_t)(count - 1u);
  SF2000_REG8(SF2000_SDIO_COUNT_HI) = (uint8_t)((count - 1u) >> 8);
  SF2000_REG32(SF2000_SDIO_DMA_WR_ADDR) = physical;
  SF2000_REG32(SF2000_SDIO_DMA_WR_LEN) = length;
  SF2000_REG32(SF2000_SDIO_DMA_CTRL) = SF2000_SDIO_NATIVE_DMA_START_WRITE;
  SF2000_REG32(SF2000_SDIO_ARGUMENT) = argument;
  SF2000_REG8(SF2000_SDIO_COMMAND) = command_index;
  SF2000_REG8(SF2000_SDIO_RESP_CTRL) = command_control;
  SF2000_REG8(SF2000_SDIO_RESP_CTRL) =
    (uint8_t)(SF2000_REG8(SF2000_SDIO_RESP_CTRL) | 1u);
  sf2000_sdio_native_io_barrier();
  result = sf2000_sdio_native_wait(opcode, command_control,
                                   SF2000_SDIO_NATIVE_R1, NULL, &status);
  if (result == 0)
    {
      response = sf2000_sdio_native_short_response(NULL, NULL);
      /* Same R1 status validation as the read path: a card can answer a
       * block write with a genuine error while the DMA engine raises DONE. */
      if ((response & 0xfff9c000u) != 0u)
        {
          sf2000_sdio_native_mark("native-sdio-wr-r1-error",
                                  response & 0xfff9c000u);
          result = -EIO;
        }
    }
  if (result == 0 && count > 1u)
    result = sf2000_sdio_native_command(
      12u, 0u, SF2000_SDIO_NATIVE_AC, SF2000_SDIO_NATIVE_R1, 0, &response);
  if (result == 0)
    {
      /* Let the card release DAT0 before the next command on this rare
       * path (the bootloader rewrites a one-sector boot.cfg). */
      up_udelay(SF2000_SDIO_NATIVE_WRITE_BUSY_US);
    }
  if (g_sf2000_sdio_native_writes < 8u || result != 0)
    {
      sf2000_sdio_native_mark("native-sdio-wr-lba", sector);
      sf2000_sdio_native_mark("native-sdio-wr-blocks", count);
      sf2000_sdio_native_mark("native-sdio-wr-dma", physical);
      sf2000_sdio_native_mark("native-sdio-wr-ctl",
                              (uint32_t)command_index |
                              ((uint32_t)command_control << 8));
      if (result != 0)
        sf2000_sdio_native_mark("native-sdio-write-fail",
                                sector | ((uint32_t)status << 24));
    }
  g_sf2000_sdio_native_writes++;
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

int sf2000_sdio_write(uint8_t drive, const void *buffer, uint32_t sector,
                      uint32_t count)
{
  const uint8_t *source = buffer;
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
              sf2000_watchdog_storage_begin(sector + completed);
              sf2000_retained_mark("native-sdio-wr-card-retry",
                                   SF2000_RETAINED_KIND_BOOT, attempt + 1u);
              continue;
            }
          result = sf2000_sdio_native_transfer_write(
            source + completed * SF2000_SDIO_NATIVE_SECTOR,
            sector + completed, chunk);
          if (result == 0)
            break;
          sf2000_sdio_native_mark("native-sdio-wr-reinit",
                                  (uint32_t)-result);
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

int sf2000_sdio_write(uint8_t drive, const void *buffer, uint32_t sector,
                      uint32_t count)
{
  (void)drive;
  (void)buffer;
  (void)sector;
  (void)count;
  /* The legacy (stock-host) backend is read-only; the boot.cfg writer is
   * native-only so a legacy build fails closed instead of corrupting the
   * card with an unproven byte-control write sequence. */
  return -ENOTSUP;
}

#endif
