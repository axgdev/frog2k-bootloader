/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __ARCH_MIPS_SRC_SF2000_INCLUDE_RETAINED_H
#define __ARCH_MIPS_SRC_SF2000_INCLUDE_RETAINED_H

#include <stdint.h>
#include <stddef.h>

#include "chip.h"

/* Keep this journal below the vendor fastboot staging window.  The exact
 * fastboot image range is 0x07000000..0x07fe0000; the previous journal at
 * 0x07a00000 was therefore overwritten by large stock ASD files while they
 * were being read.  This ABI is private to the NuttX bootloader artifact;
 * QEMU still accepts the legacy Linux/NuttX address for older images. */
#define SF2000_RETAINED_PHYS       0x06800000u
#define SF2000_RETAINED_ADDR       SF2000_KSEG1(SF2000_RETAINED_PHYS)
#define SF2000_RETAINED_RAW_PHYS   0x06810000u
#define SF2000_RETAINED_RAW_ADDR   SF2000_KSEG1(SF2000_RETAINED_RAW_PHYS)
#define SF2000_RETAINED_HANDOFF_PHYS 0x06820000u
#define SF2000_RETAINED_HANDOFF_ADDR \
  SF2000_KSEG1(SF2000_RETAINED_HANDOFF_PHYS)
#define SF2000_RETAINED_MAGIC      0x52504653u
#define SF2000_RETAINED_VERSION    1u
#define SF2000_RETAINED_ENTRIES    1024u
#define SF2000_RETAINED_NAME_LEN   32u
#define SF2000_RETAINED_KIND_BOOT  0x4e55u

struct sf2000_retained_entry
{
  uint32_t seq;
  uint32_t kind;
  uint32_t value;
  uint32_t name_ptr;
  char name[SF2000_RETAINED_NAME_LEN];
};

struct sf2000_retained_log
{
  uint32_t magic;
  uint32_t version;
  uint32_t seq;
  uint32_t write_index;
  uint32_t wrapped;
  uint32_t reserved[3];
  struct sf2000_retained_entry entries[SF2000_RETAINED_ENTRIES];
};

_Static_assert(sizeof(struct sf2000_retained_entry) == 48,
               "retained entry ABI changed");
_Static_assert(offsetof(struct sf2000_retained_log, entries) == 32,
               "retained header ABI changed");
_Static_assert(sizeof(struct sf2000_retained_log) == 49184,
               "retained log ABI changed");

void sf2000_retained_init(void);
void sf2000_retained_mark(const char *name, uint32_t kind, uint32_t value);
void sf2000_retained_raw_mark(uint32_t stage, uint32_t value);

#endif
