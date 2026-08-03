/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __ARCH_MIPS_SRC_SF2000_INCLUDE_RETAINED_H
#define __ARCH_MIPS_SRC_SF2000_INCLUDE_RETAINED_H

#include <stdint.h>
#include <stddef.h>

#include "chip.h"

/* This layout is consumed by the existing SF2000 bootloader.  Keep it in
 * lockstep with sf2000_linux/include/hc15xx_retained.h. */

#define SF2000_RETAINED_PHYS       0x07a00000u
#define SF2000_RETAINED_ADDR       SF2000_KSEG1(SF2000_RETAINED_PHYS)
#define SF2000_RETAINED_RAW_PHYS   0x07a10000u
#define SF2000_RETAINED_RAW_ADDR   SF2000_KSEG1(SF2000_RETAINED_RAW_PHYS)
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
