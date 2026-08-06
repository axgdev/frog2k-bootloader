/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_watchdog.h"

#include <stdint.h>

#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

/*
 * This watchdog is deliberately owned by the NuttX application after board
 * initialization.  The stock FatFs bridge calls polling ROM code with CPU
 * interrupts masked, so a NuttX timer watchdog cannot recover a stuck disk
 * operation.  WDT0 is independent of the CPU and remains effective in that
 * case.  A quick watchdog reset is recoverable by the stock loader, which
 * copies the retained journal to log.txt on the next boot.
 */
static int g_watchdog_active;

static void sf2000_watchdog_load(uint32_t count)
{
  SF2000_REG8(SF2000_WDT_CONF) = 0u;
  SF2000_REG32(SF2000_WDT_COUNT) = count;
  SF2000_REG8(SF2000_WDT_CONF) = SF2000_WDT_CONF_ENABLE;
}

static void sf2000_watchdog_disable(void)
{
  SF2000_REG8(SF2000_WDT_CONF) = 0u;
}

void sf2000_watchdog_initialize(void)
{
  sf2000_watchdog_disable();
  sf2000_watchdog_load(SF2000_WDT_RUNTIME_COUNT);
  g_watchdog_active = 1;
  sf2000_retained_mark("nuttx-watchdog-armed",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_WDT_RUNTIME_COUNT);
}

void sf2000_watchdog_pet(void)
{
  static uint32_t pet_count;

  if (!g_watchdog_active)
    {
      return;
    }

  SF2000_REG32(SF2000_WDT_COUNT) = SF2000_WDT_RUNTIME_COUNT;
  pet_count++;
  if (pet_count == 1u || (pet_count & (pet_count - 1u)) == 0u)
    {
      sf2000_retained_mark("nuttx-watchdog-pet",
                           SF2000_RETAINED_KIND_BOOT, pet_count);
    }
}

void sf2000_watchdog_stop(void)
{
  g_watchdog_active = 0;
  sf2000_watchdog_disable();
}

void sf2000_watchdog_handoff_arm(int arm)
{
  /* The ROM (and the vendor ASD-boot contract) leave WDT0 owned by the
   * incoming payload.  Most payloads feed WDT0 themselves (stock firmware,
   * unifrog), so arming it here turns a permanent stall into a recoverable
   * reset: the retained journal survives the reset and is copied to log.txt
   * on the next boot.  The linux-loader is the exception: it does not feed
   * WDT0, so it is handed off with the watchdog disabled and the kernel
   * disarms it after early boot instead. */
  g_watchdog_active = 0;
  if (arm)
    {
      sf2000_watchdog_load(SF2000_WDT_HANDOFF_COUNT);
      sf2000_retained_mark("nuttx-handoff-watchdog-armed",
                           SF2000_RETAINED_KIND_BOOT,
                           (uint32_t)SF2000_WDT_HANDOFF_COUNT);
    }
  else
    {
      sf2000_watchdog_disable();
      sf2000_retained_mark("nuttx-handoff-watchdog-disabled",
                           SF2000_RETAINED_KIND_BOOT, 0u);
    }
}

void sf2000_watchdog_storage_begin(uint32_t sector)
{
  /* Keep the application watchdog armed even if this is called before the
   * normal board heartbeat has started. */
  if (!g_watchdog_active)
    {
      sf2000_watchdog_initialize();
    }

  /* Record the boundary before arming the shorter operation watchdog.  If
   * the vendor disk_read never returns, the retained log ends here. */
  sf2000_retained_mark("nuttx-storage-sector-begin",
                       SF2000_RETAINED_KIND_BOOT, sector);
  sf2000_watchdog_load(SF2000_WDT_STORAGE_COUNT);
  sf2000_retained_mark("nuttx-storage-wdt-armed",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_WDT_STORAGE_COUNT);
}

void sf2000_watchdog_storage_end(uint32_t sector, int result)
{
  uint32_t value = sector & 0x7fffffffu;

  if (result != 0)
    {
      value |= 0x80000000u;
    }
  sf2000_watchdog_load(SF2000_WDT_RUNTIME_COUNT);
  sf2000_retained_mark("nuttx-storage-sector-done",
                       SF2000_RETAINED_KIND_BOOT, value);
}
