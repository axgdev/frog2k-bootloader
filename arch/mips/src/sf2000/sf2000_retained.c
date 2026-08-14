/* SPDX-License-Identifier: Apache-2.0 */

#include <stdint.h>
#include <stddef.h>

#include <arch/chip/retained.h>

static volatile struct sf2000_retained_log * const g_retained =
  (volatile struct sf2000_retained_log *)SF2000_RETAINED_ADDR;

static uint32_t g_image_diag_base;
static uint32_t g_image_diag_attempt;
static int g_image_diag_active;

static volatile uint32_t *sf2000_raw_diag(void)
{
  return (volatile uint32_t *)SF2000_RETAINED_RAW_ADDR;
}

static void sf2000_copy_name(volatile char *destination,
                             const char *source)
{
  unsigned int i;

  for (i = 0; i + 1u < SF2000_RETAINED_NAME_LEN && source[i] != '\0'; i++)
    {
      destination[i] = source[i];
    }

  for (; i < SF2000_RETAINED_NAME_LEN; i++)
    {
      destination[i] = '\0';
    }
}

void sf2000_retained_init(void)
{
  volatile uint32_t *raw =
    (volatile uint32_t *)SF2000_RETAINED_RAW_ADDR;
  volatile uint32_t *handoff =
    (volatile uint32_t *)SF2000_RETAINED_HANDOFF_ADDR;
  unsigned int i;

  if (g_retained->magic != SF2000_RETAINED_MAGIC ||
      g_retained->version != SF2000_RETAINED_VERSION ||
      g_retained->write_index > SF2000_RETAINED_ENTRIES ||
      g_retained->wrapped > 1u)
    {
      g_retained->magic = SF2000_RETAINED_MAGIC;
      g_retained->version = SF2000_RETAINED_VERSION;
      g_retained->seq = 0;
      g_retained->write_index = 0;
      g_retained->wrapped = 0;
      g_retained->reserved[0] = 0;
      g_retained->reserved[1] = 0;
      g_retained->reserved[2] = 0;
    }

  raw[0] = SF2000_RETAINED_MAGIC;
  raw[1] = SF2000_RETAINED_VERSION;
  raw[2] = 0x4e555458u; /* NUTX */

  /* A previous direct handoff can leave BTHD/RFLU in this small diagnostic
   * block.  Clear it only after the early loader has had a chance to copy it
   * into log.txt, so the QEMU oracle and the next failure cannot mistake an
   * old successful jump for the current one. */
  for (i = 0; i < 32u; i++)
    {
      handoff[i] = 0u;
    }
}

void sf2000_retained_mark(const char *name, uint32_t kind, uint32_t value)
{
  volatile struct sf2000_retained_entry *entry;
  uint32_t index;
  uint32_t sequence;

  if (name == NULL || g_retained->magic != SF2000_RETAINED_MAGIC ||
      g_retained->version != SF2000_RETAINED_VERSION)
    {
      return;
    }

  index = g_retained->write_index;
  if (index >= SF2000_RETAINED_ENTRIES)
    {
      index = 0;
    }

  sequence = g_retained->seq + 1u;
  entry = &g_retained->entries[index];
  entry->kind = kind;
  entry->value = value;
  entry->name_ptr = 0;
  sf2000_copy_name(entry->name, name);

  /* Publish the entry payload before advancing the ring header. */
  __asm__ volatile ("" : : : "memory");
  entry->seq = sequence;

  index++;
  if (index >= SF2000_RETAINED_ENTRIES)
    {
      index = 0;
      g_retained->wrapped = 1;
    }

  g_retained->write_index = index;
  g_retained->seq = sequence;
}

void sf2000_retained_raw_mark(uint32_t stage, uint32_t value)
{
  volatile uint32_t *raw = sf2000_raw_diag();

  raw[3] = stage;
  raw[4] = value;
  raw[5] = g_retained->seq;
  raw[6] = g_retained->write_index;
}

void sf2000_retained_image_begin(uint32_t path_hash, uint32_t mode,
                                 uint32_t capacity, uint32_t vendor_gp)
{
  volatile uint32_t *raw = sf2000_raw_diag();
  uint32_t previous = 0u;
  uint32_t attempt;
  uint32_t base = SF2000_RETAINED_IMAGE_DIAG_LAST_ATTEMPT;

  if (raw[SF2000_RETAINED_IMAGE_DIAG_LAST_FAILURE] ==
      SF2000_RETAINED_IMAGE_DIAG_MAGIC)
    {
      previous = raw[SF2000_RETAINED_IMAGE_DIAG_LAST_FAILURE + 1u];
    }
  if (raw[SF2000_RETAINED_IMAGE_DIAG_LAST_ATTEMPT] ==
      SF2000_RETAINED_IMAGE_DIAG_MAGIC &&
      raw[SF2000_RETAINED_IMAGE_DIAG_LAST_ATTEMPT + 1u] > previous)
    {
      previous = raw[SF2000_RETAINED_IMAGE_DIAG_LAST_ATTEMPT + 1u];
    }

  attempt = previous + 1u;
  g_image_diag_base = base;
  g_image_diag_attempt = attempt;
  g_image_diag_active = 1;

  /* Invalidate the slot before publishing its new header.  A power loss in
   * the middle of this update leaves the previous slot usable. */
  raw[base] = 0u;
  raw[base + 1u] = attempt;
  raw[base + 2u] = path_hash;
  raw[base + 3u] = mode;
  raw[base + 4u] = SF2000_RETAINED_IMAGE_PHASE_BEGIN;
  raw[base + 5u] = 0u;
  raw[base + 6u] = 0u;
  raw[base + 7u] = 0u;
  raw[base + 8u] = 0u;
  raw[base + 9u] = 0u;
  raw[base + 10u] = 0u;
  raw[base + 11u] = vendor_gp;
  __asm__ volatile("" : : : "memory");
  raw[base] = SF2000_RETAINED_IMAGE_DIAG_MAGIC;
}

void sf2000_retained_image_event(uint32_t phase, uint32_t value,
                                 uint32_t detail)
{
  volatile uint32_t *raw;
  uint32_t failure;
  uint32_t i;

  if (!g_image_diag_active)
    {
      return;
    }

  raw = sf2000_raw_diag();
  raw[g_image_diag_base + 4u] = phase;
  raw[g_image_diag_base + 5u] = value;
  raw[g_image_diag_base + 6u] = detail;
  raw[g_image_diag_base + 1u] = g_image_diag_attempt;

  /* Preserve the complete current record at the first error boundary.  The
   * normal journal can wrap during a multi-megabyte read and later attempts
   * must not destroy the evidence needed to explain that read failure. */
  if (phase == SF2000_RETAINED_IMAGE_PHASE_READ_FAIL ||
      phase == SF2000_RETAINED_IMAGE_PHASE_ERROR)
    {
      failure = SF2000_RETAINED_IMAGE_DIAG_LAST_FAILURE;
      raw[failure] = 0u;
      for (i = 1u; i < SF2000_RETAINED_IMAGE_DIAG_SLOT_WORDS; i++)
        {
          raw[failure + i] = raw[g_image_diag_base + i];
        }
      __asm__ volatile ("" : : : "memory");
      raw[failure] = SF2000_RETAINED_IMAGE_DIAG_MAGIC;
    }
}

void sf2000_retained_image_file(uint32_t file_size, uint32_t prefix,
                                uint32_t payload_size, uint32_t destination)
{
  volatile uint32_t *raw;

  if (!g_image_diag_active)
    {
      return;
    }

  raw = sf2000_raw_diag();
  raw[g_image_diag_base + 7u] = file_size;
  raw[g_image_diag_base + 8u] = prefix;
  raw[g_image_diag_base + 9u] = payload_size;
  raw[g_image_diag_base + 10u] = destination;
}

void sf2000_retained_image_end(void)
{
  g_image_diag_active = 0;
}

void sf2000_retained_probe_event(uint32_t path_hash, uint32_t result,
                                 uint32_t flags)
{
  volatile uint32_t *raw = sf2000_raw_diag();
  uint32_t base = SF2000_RETAINED_PROBE_DIAG_SLOT;
  uint32_t sequence;

  sequence = g_retained->seq;
  raw[base] = 0u;
  raw[base + 1u] = sequence;
  raw[base + 2u] = path_hash;
  raw[base + 3u] = result;
  raw[base + 4u] = flags;
  raw[base + 5u] = 0u;
  raw[base + 6u] = 0u;
  raw[base + 7u] = 0u;
  raw[base + 8u] = 0u;
  raw[base + 9u] = 0u;
  raw[base + 10u] = 0u;
  raw[base + 11u] = 0u;
  __asm__ volatile ("" : : : "memory");
  raw[base] = SF2000_RETAINED_PROBE_DIAG_MAGIC;
}

void sf2000_retained_boot_event(uint32_t loader_entry_cp0,
                                uint32_t loader_handoff_cp0,
                                uint32_t config_ms, uint32_t menu_ms,
                                uint32_t mount_ms, uint32_t tick0,
                                uint32_t flags, uint32_t menu_list_ms,
                                uint32_t menu_draw_ms)
{
  volatile uint32_t *raw = sf2000_raw_diag();
  uint32_t base = SF2000_RETAINED_BOOT_DIAG_SLOT;
  uint32_t sequence;

  sequence = g_retained->seq;
  raw[base] = 0u;
  raw[base + 1u] = sequence;
  raw[base + 2u] = loader_entry_cp0;
  raw[base + 3u] = loader_handoff_cp0;
  raw[base + 4u] = config_ms;
  raw[base + 5u] = menu_ms;
  raw[base + 6u] = flags;
  raw[base + 7u] = mount_ms;
  raw[base + 8u] = tick0;
  raw[base + 9u] = menu_list_ms;
  raw[base + 10u] = menu_draw_ms;
  raw[base + 11u] = 0u;
  __asm__ volatile ("" : : : "memory");
  raw[base] = SF2000_RETAINED_BOOT_DIAG_MAGIC;
}
