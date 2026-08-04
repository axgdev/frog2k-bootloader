/* SPDX-License-Identifier: Apache-2.0 */

#include <stdint.h>
#include <stddef.h>

#include <arch/chip/retained.h>

static volatile struct sf2000_retained_log * const g_retained =
  (volatile struct sf2000_retained_log *)SF2000_RETAINED_ADDR;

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
  volatile uint32_t *raw =
    (volatile uint32_t *)SF2000_RETAINED_RAW_ADDR;

  raw[3] = stage;
  raw[4] = value;
  raw[5] = g_retained->seq;
  raw[6] = g_retained->write_index;
}
