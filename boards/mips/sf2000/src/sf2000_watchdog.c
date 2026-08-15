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

void sf2000_watchdog_handoff_stop(void)
{
  /* A recovery watchdog is valid only while this loader owns execution.
   * The vendor ASD contract enters payloads with WDT0 disabled; an incoming
   * OS, bootloader, or standalone application owns its own watchdog policy.
   * Carrying our deadline across the irreversible jump can reset a correct
   * payload while it performs a slow second-stage load. */
  g_watchdog_active = 0;
  sf2000_watchdog_disable();
  sf2000_retained_mark("nuttx-handoff-watchdog-disabled",
                       SF2000_RETAINED_KIND_BOOT, 0u);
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

void sf2000_watchdog_storage_tick(void)
{
  /* Reload the storage watchdog for the next sector of a bulk operation
   * without touching the retained journal.  Per-sector begin/end pairs
   * emit three markers each (begin, wdt-armed, done); whole-cluster
   * zero-fills would otherwise flood the ring with csize x 6 markers and
   * wrap it, evicting the early boot markers the smoke targets assert
   * (run 334: nuttx-panel-te-ready lost to a wrapped ring).  One begin/
   * end pair brackets the loop; this call keeps the deadline armed
   * between sectors with no log traffic. */
  sf2000_watchdog_load(SF2000_WDT_STORAGE_COUNT);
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

/* A pre-main hang in a flat-BIN payload (the ROM FatFs re-mount inside the
 * handoff stub, or the payload's own CRT/clock init) would otherwise freeze
 * the display until a manual power-cycle.  Arm WDT0 with a long recovery
 * count right before the irreversible handoff: the family RTOS images manage
 * WDT0 themselves (UniFrog re-arms a short count in software_init_hook and
 * disables it after clock init), so a healthy boot disarms this within
 * milliseconds, while a hang resets the SoC back into the stock loader after
 * the timeout.  The watchdog clock is independent of the CPU PLL (the fixed
 * usec*27/128 tick formula shared with the vendor ROM), so the incoming
 * image's clock init cannot stop the count. */
#define SF2000_WDT_RECOVERY_USEC 20000000u

void sf2000_watchdog_recovery_arm(void)
{
  uint32_t ticks = SF2000_WDT_TICKS(SF2000_WDT_RECOVERY_USEC);

  /* Do not touch g_watchdog_active: no loader code pets WDT0 after this
   * point, and the incoming image takes over the watchdog policy. */
  sf2000_watchdog_load(0u - ticks);
  sf2000_retained_mark("nuttx-watchdog-recovery-armed",
                       SF2000_RETAINED_KIND_BOOT, ticks);
}
