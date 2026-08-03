/* SPDX-License-Identifier: Apache-2.0 */

/*
 * Bounded, source-owned HC15xx SD read path.
 *
 * The stock loader has already enumerated and selected the card.  Reusing
 * that electrical/card state is useful, but calling its HCRTOS disk layer is
 * not: that layer can wait forever on private callback state after NuttX has
 * taken over interrupts.  This file owns only the post-enumeration CMD17 DMA
 * transaction and gives every wait a finite outcome.
 */

#include "sf2000_sdio.h"

#include <errno.h>
#include <stdint.h>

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
          up_invalidate_dcache(start, start + SF2000_SDIO_SECTOR_SIZE);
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
