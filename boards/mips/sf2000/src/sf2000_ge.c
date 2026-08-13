/* SPDX-License-Identifier: Apache-2.0 */

#include <nuttx/arch.h>
#include <stdint.h>
#include <string.h>

#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

#include "sf2000_board.h"

#define SF2000_GE_CLOCK_BIT 4u
#define SF2000_GE_NODE_WORDS 9u
#define SF2000_GE_NODE_BYTES (SF2000_GE_NODE_WORDS * sizeof(uint32_t))
#define SF2000_GE_WAIT_MS 100u
#define SF2000_GE_SW_ACCESS (1u << 31)
#define SF2000_GE_IRQ_ENABLE (1u << 17)
#define SF2000_GE_RESET_REG SF2000_AUDIO_SYS_APLL_RESET
#define SF2000_GE_RESET_BIT (1u << 4)
#define SF2000_GE_RESET_HOLD_MS 10u

static uint32_t g_ge_next;
static unsigned int g_ge_frames;
static int g_ge_ready;
static unsigned int g_ge_trace;

static void sf2000_ge_trace_once(unsigned int bit, const char *name,
                                 uint32_t value)
{
  if ((g_ge_trace & bit) == 0u)
    {
      g_ge_trace |= bit;
      sf2000_retained_mark(name, SF2000_RETAINED_KIND_BOOT, value);
    }
}

static volatile uint32_t *sf2000_ge_context(void)
{
  return (volatile uint32_t *)SF2000_KSEG1(SF2000_GE_QUEUE_PHYS);
}

static volatile uint32_t *sf2000_ge_node(uint32_t physical)
{
  return (volatile uint32_t *)SF2000_KSEG1(physical);
}

static void sf2000_ge_hardware_reset(void)
{
  uint32_t reset = SF2000_REG32(SF2000_GE_RESET_REG);

  /* HCGE_RESET in the hcRTOS GE driver holds SYS_RESET[4] for 10 ms.  This
   * is an ownership boundary, not a short clock-domain synchronizer: a 10 us
   * pulse can leave the old command consumer alive after its software queue
   * has been replaced.  Keep this sequence shared by initialisation and OS
   * handoff so every next owner receives the same reset hardware state. */
  SF2000_REG32(SF2000_GE_RESET_REG) = reset | SF2000_GE_RESET_BIT;
  __asm__ volatile ("sync" : : : "memory");
  up_mdelay(SF2000_GE_RESET_HOLD_MS);
  SF2000_REG32(SF2000_GE_RESET_REG) = reset & ~SF2000_GE_RESET_BIT;
  __asm__ volatile ("sync" : : : "memory");
}

static int sf2000_ge_wait(void)
{
  uint32_t status;
  unsigned int elapsed;

  sf2000_ge_trace_once(1u << 4, "nuttx-ge-wait-enter", 0u);
  status = SF2000_REG32(SF2000_GE_STATUS);
  sf2000_ge_trace_once(1u << 10, "nuttx-ge-status-read", status);

  for (elapsed = 0; elapsed < SF2000_GE_WAIT_MS; elapsed++)
    {
      if ((status & SF2000_GE_STATUS_BUSY) == 0u)
        {
          if ((status & SF2000_GE_STATUS_DONE) != 0u)
            {
              /* STATUS is write-one-to-clear on HC15xx. */
              SF2000_REG32(SF2000_GE_STATUS) = SF2000_GE_STATUS_DONE;
            }
          return 0;
        }
      up_mdelay(1);
      status = SF2000_REG32(SF2000_GE_STATUS);
    }

  sf2000_ge_trace_once(1u << 5, "nuttx-ge-wait-timeout", status);
  return -1;
}

int sf2000_ge_initialize(void)
{
  volatile uint32_t *context = sf2000_ge_context();
  uint32_t control;
  uint32_t clock;

  /* The GE clock gate is active-low.  This is the same operation as the
   * vendor hc_clk_enable(GE_CLK), and is required when NuttX starts without
   * the HCRTOS GE driver having probed first. */
  SF2000_REG32(SF2000_SYSIO_CLOCK_GATE1) &= ~(1u << SF2000_GE_CLOCK_BIT);

  /* The GE clock gate is not the complete clock contract.  NuttX uses the
   * fastest recovered source, raw selector 3 / 238 MHz, while it owns the
   * engine.  Leaving the inherited value in place can make the first GE
   * status access hang on physical HC15xx silicon even though the gate is
   * open.  The selector names follow the vendor HCGE ABI: 0,1,2,3 map to
   * 198,148,225,238 MHz respectively. */
  clock = SF2000_REG32(SF2000_GE_SYS_CLOCK);
  sf2000_retained_mark("nuttx-ge-clock-before", SF2000_RETAINED_KIND_BOOT,
                       clock);
  clock = (clock & ~SF2000_GE_SYS_CLOCK_MASK) | SF2000_GE_SYS_CLOCK_238;
  SF2000_REG32(SF2000_GE_SYS_CLOCK) = clock;
  sf2000_retained_mark("nuttx-ge-clock-after", SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_GE_SYS_CLOCK));

  /* The queue lives in retained RAM, while the GE consumer registers and
   * its in-flight state survive the storage phase on some HC15xx boots.  A
   * context memset alone therefore leaves HQ_FIRST pointing at the old
   * tail.  Match the vendor/Linux reset sequence before publishing the new
   * queue context. */
  sf2000_ge_hardware_reset();

  memset((void *)context, 0, SF2000_GE_CONTEXT_BYTES);
  context[0] = SF2000_GE_QUEUE_MIN;
  context[1] = SF2000_GE_QUEUE_MAX;
  /* These fields are part of the HCGE command-queue ABI, not merely
   * bookkeeping for the Linux driver.  The physical GE observes the queue
   * as finished until the producer publishes its first node. */
  context[2] = 1u; /* is_finish */
  context[4] = 0u; /* is_reset is consumed by the software submitter */
  context[5] = SF2000_GE_QUEUE_MAX;
  context[6] = SF2000_GE_QUEUE_MIN;
  g_ge_next = SF2000_GE_QUEUE_MIN;

  SF2000_REG32(SF2000_GE_HQ_FIRST) = SF2000_GE_QUEUE_MIN;
  SF2000_REG32(SF2000_GE_HQ_LAST) = SF2000_GE_QUEUE_MIN;
  SF2000_REG32(SF2000_GE_STATUS) = SF2000_GE_STATUS_DONE;

  control = SF2000_REG32(SF2000_GE_CTRL);
  SF2000_REG32(SF2000_GE_CTRL) = control | SF2000_GE_SW_ACCESS |
                                 SF2000_GE_IRQ_ENABLE;
  g_ge_ready = 1;
  sf2000_retained_mark("nuttx-ge-ready", SF2000_RETAINED_KIND_BOOT,
                       SF2000_GE_QUEUE_PHYS);
  return 0;
}

static int sf2000_ge_submit_copy(void)
{
  volatile uint32_t *context;
  volatile uint32_t *node;
  uint32_t first;
  uint32_t last;
  uint32_t control;
  uint32_t wrap = 0u;

  if (!g_ge_ready)
    {
      sf2000_ge_trace_once(1u << 6, "nuttx-ge-not-ready", 0u);
      return -1;
    }

  if (sf2000_ge_wait() < 0)
    {
      return -1;
    }

  if (g_ge_frames == 0u)
    {
      sf2000_retained_mark("nuttx-ge-submit-begin",
                           SF2000_RETAINED_KIND_BOOT, g_ge_next);
    }

  if (g_ge_next + SF2000_GE_NODE_BYTES > SF2000_GE_QUEUE_MAX)
    {
      /* A synchronous one-node submission leaves no old work in flight.  A
       * wrapped HQ_FIRST is nevertheless a hardware contract: publish the
       * command context immediately before the queue, including the old
       * consumer pointer, before rewinding the producer. */
      uint32_t old_first = SF2000_REG32(SF2000_GE_HQ_FIRST);

      context = sf2000_ge_context();
      context[0] = SF2000_GE_QUEUE_MIN;
      context[1] = SF2000_GE_QUEUE_MAX;
      context[2] = 0u;
      context[5] = old_first;
      context[6] = SF2000_GE_QUEUE_MIN | 1u;
      __asm__ volatile ("sync" : : : "memory");
      g_ge_next = SF2000_GE_QUEUE_MIN;
      wrap = 1u;
    }

  first = g_ge_next;
  last = first + SF2000_GE_NODE_BYTES - sizeof(uint32_t);
  node = sf2000_ge_node(first);

  context = sf2000_ge_context();
  context[2] = 0u; /* is_finish: work is now being published */
  context[6] = (last + sizeof(uint32_t)) | wrap;
  __asm__ volatile ("sync" : : : "memory");

  /* HCGE's direct RGB16 blit node.  The GE copies the complete render
   * surface into the fixed GMA scanout surface; the panel never observes the
   * partially rendered source. */
  node[0] = 0x02000307u;
  node[1] = 0x00000002u;
  node[2] = SF2000_FRAMEBUFFER;
  node[3] = (6u << 12) | (SF2000_FRAMEBUFFER_STRIDE / 2u);
  node[4] = SF2000_RENDER_FRAMEBUFFER;
  node[5] = (6u << 12) | (SF2000_FRAMEBUFFER_STRIDE / 2u);
  node[6] = 0u;
  node[7] = (SF2000_FRAMEBUFFER_H << 16) | SF2000_FRAMEBUFFER_W;
  node[8] = 0u;
  __asm__ volatile ("sync" : : : "memory");

  if (g_ge_frames == 0u)
    {
      sf2000_retained_mark("nuttx-ge-submit-queue",
                           SF2000_RETAINED_KIND_BOOT, first);
    }

  SF2000_REG32(SF2000_GE_HQ_FIRST) = first;
  SF2000_REG32(SF2000_GE_HQ_LAST) = last;
  control = SF2000_REG32(SF2000_GE_CTRL);
  SF2000_REG32(SF2000_GE_CTRL) = control | SF2000_GE_SW_ACCESS |
                                 SF2000_GE_IRQ_ENABLE;
  if (g_ge_frames == 0u)
    {
      sf2000_retained_mark("nuttx-ge-submit-doorbell",
                           SF2000_RETAINED_KIND_BOOT, last);
    }
  /* GE_START[1:0] is a mode field.  Bit 1 selects the hardware queue; bit 0
   * selects the low queue and must not leak from the stock/vendor owner. */
  control = SF2000_REG32(SF2000_GE_START);
  sf2000_ge_trace_once(1u << 7, "nuttx-ge-start-before", control);
  SF2000_REG32(SF2000_GE_START) = (control & ~3u) | 2u;
  sf2000_ge_trace_once(1u << 8, "nuttx-ge-start-after",
                       SF2000_REG32(SF2000_GE_START));
  g_ge_next = last + sizeof(uint32_t);
  return 0;
}

void sf2000_ge_handoff_reset(void)
{
  uint32_t gate;
  uint32_t clock;
  volatile uint32_t *context = sf2000_ge_context();

  /* The handoff path does not call sf2000_ge_initialize(), and hcRTOS only
   * opens the GE gate during probe.  Its vendor reset reads GE_STATUS before
   * issuing HCGE_SET_CLOCK, so establish the same stable selector-3 source
   * before that first incoming status access.  Selector 3 is the vendor ABI's
   * 238 MHz source; the old constant name incorrectly called it 198 MHz. */
  gate = SF2000_REG32(SF2000_SYSIO_CLOCK_GATE1);
  SF2000_REG32(SF2000_SYSIO_CLOCK_GATE1) =
    gate & ~(1u << SF2000_GE_CLOCK_BIT);
  __asm__ volatile ("sync" : : : "memory");
  clock = SF2000_REG32(SF2000_GE_SYS_CLOCK);
  sf2000_retained_mark("nuttx-ge-handoff-clock-before",
                       SF2000_RETAINED_KIND_BOOT, clock);
  clock = (clock & ~SF2000_GE_SYS_CLOCK_MASK) | SF2000_GE_SYS_CLOCK_238;
  SF2000_REG32(SF2000_GE_SYS_CLOCK) = clock;
  sf2000_retained_mark("nuttx-ge-handoff-clock-after",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_GE_SYS_CLOCK));

  /* A handoff is the ownership boundary.  Do not poll the inherited STATUS
   * register before asserting reset: HC15xx can retain a latched BUSY/DONE
   * value after the previous owner has stopped, and a status read in that
   * state can stall the command-domain bus on physical silicon.  GMA has
   * already been disabled above, and the reset is specifically provided to
   * terminate any remaining GE work.  Waiting here is both unnecessary and
   * makes the bootloader depend on the outgoing owner's completion contract. */
  sf2000_retained_mark("nuttx-ge-handoff-begin",
                       SF2000_RETAINED_KIND_BOOT, 0u);
  sf2000_ge_hardware_reset();
  sf2000_retained_mark("nuttx-ge-handoff-reset-done",
                       SF2000_RETAINED_KIND_BOOT, 0u);

  /* A reset owner must not publish its private queue as the next owner's
   * empty queue.  The hcRTOS vendor driver allocates a different coherent
   * arena and installs its IRQ before that arena is ready.  Leaving NuttX's
   * retained addresses in HQ_FIRST/HQ_LAST makes the first incoming
   * doorbell re-enter an inherited command-domain state on physical HC15xx.
   * Linux and every vendor image explicitly allocate and publish their own
   * queue, so hand over the reset state itself: no producer, no consumer and
   * no locally enabled completion source. */
  memset((void *)context, 0, SF2000_GE_CONTEXT_BYTES);
  __asm__ volatile ("sync" : : : "memory");
  /* STATUS is write-one-to-clear.  HC15xx leaves DONE latched across reset,
   * so acknowledge the known completion bit directly.  Do not read STATUS
   * until the incoming owner has enabled and initialized the domain. */
  SF2000_REG32(SF2000_GE_STATUS) = SF2000_GE_STATUS_DONE;
  SF2000_REG32(SF2000_GE_CTRL) = 0u;
  SF2000_REG32(SF2000_GE_START) = 0u;
  SF2000_REG32(SF2000_GE_HQ_FIRST) = 0u;
  SF2000_REG32(SF2000_GE_HQ_LAST) = 0u;
  __asm__ volatile ("sync" : : : "memory");

  /* Terminate the old clock-domain owner after all GE MMIO is complete, but
   * do not leave the device gated across the image boundary.  The HC15xx ROM
   * reset state and the proven direct-boot path both enter the next image
   * with this active-low gate open.  Some incoming drivers (Linux) perform a
   * complete clock/reset claim, while vendor programs may only issue the
   * idempotent hc_clk_enable() write before their first GE MMIO transaction.
   *
   * Give the gate a real disabled interval, then restore the cold-compatible
   * enabled state.  This keeps the ownership edge that invalidates NuttX's
   * command consumer without making correctness depend on a particular next
   * OS knowing that a previous OS deliberately left GE disabled. */
  gate = SF2000_REG32(SF2000_SYSIO_CLOCK_GATE1);
  SF2000_REG32(SF2000_SYSIO_CLOCK_GATE1) =
    gate | (1u << SF2000_GE_CLOCK_BIT);
  __asm__ volatile ("sync" : : : "memory");
  up_udelay(10u);
  SF2000_REG32(SF2000_SYSIO_CLOCK_GATE1) =
    gate & ~(1u << SF2000_GE_CLOCK_BIT);
  __asm__ volatile ("sync" : : : "memory");
  sf2000_retained_mark("nuttx-ge-handoff-reset",
                       SF2000_RETAINED_KIND_BOOT,
                       0u);
  sf2000_retained_mark("nuttx-ge-handoff-queue",
                       SF2000_RETAINED_KIND_BOOT,
                       0u);
  sf2000_retained_mark("nuttx-ge-handoff-gate-cycle",
                       SF2000_RETAINED_KIND_BOOT,
                       1u << SF2000_GE_CLOCK_BIT);
  sf2000_retained_mark("nuttx-ge-handoff-gate",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_SYSIO_CLOCK_GATE1) &
                       (1u << SF2000_GE_CLOCK_BIT));
}

int sf2000_ge_copy_frame(void)
{
  sf2000_ge_trace_once(1u << 9, "nuttx-ge-copy-enter", g_ge_frames);
  if (sf2000_ge_submit_copy() < 0 || sf2000_ge_wait() < 0)
    {
      if (g_ge_frames == 0u ||
          (g_ge_frames & (g_ge_frames - 1u)) == 0u)
        {
          sf2000_retained_mark("nuttx-ge-copy-fail",
                               SF2000_RETAINED_KIND_BOOT, g_ge_frames);
        }
      return -1;
    }

  g_ge_frames++;
  {
    volatile uint32_t *context = sf2000_ge_context();

    context[2] = 1u; /* is_finish */
    context[4] = 0u;
    context[6] = g_ge_next;
    __asm__ volatile ("sync" : : : "memory");
  }
  if (g_ge_frames == 1u || (g_ge_frames % 60u) == 0u)
    {
      sf2000_retained_mark("nuttx-ge-frame", SF2000_RETAINED_KIND_BOOT,
                           g_ge_frames);
    }
  return 0;
}
