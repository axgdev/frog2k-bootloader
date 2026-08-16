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

/* The normal retained journal is intentionally high-volume and can wrap
 * while a large ASD is being read.  Keep a durable last-failure record and a
 * last-attempt record in the raw diagnostic block.  The failure record is not
 * overwritten by successful retries, which is important when a failed Linux
 * image is followed by several stock-OS attempts.  Each record contains 12
 * words. */
#define SF2000_RETAINED_IMAGE_DIAG_MAGIC 0x494d4744u
#define SF2000_RETAINED_IMAGE_DIAG_LAST_FAILURE 8u
#define SF2000_RETAINED_IMAGE_DIAG_LAST_ATTEMPT 20u
#define SF2000_RETAINED_IMAGE_DIAG_SLOT_WORDS 12u

/* Durable OS-image classification record.  The ring journal wraps under a
 * large image read or a Linux marker flood, but the classifier decision that
 * gates the boot confirmation must stay visible across sessions: write it to
 * a fixed slot in the raw diagnostic block (words 32..43, free) with its own
 * magic.  Layout: [0] magic, [1] seq, [2] path hash, [3] result
 * (1=OS, 0=non-OS, 2=stub allow; on physical hardware a probe read
 * failure is a non-OS decision with flag bit1 set, so result 2 only
 * appears on the QEMU storage stub), [4] flags (bit0 is_asd,
 * bit1 read failure), [5..11] spare. */
#define SF2000_RETAINED_PROBE_DIAG_MAGIC 0x50424744u
#define SF2000_RETAINED_PROBE_DIAG_SLOT 32u
#define SF2000_RETAINED_PROBE_RESULT_OS 1u
#define SF2000_RETAINED_PROBE_RESULT_NON_OS 0u
#define SF2000_RETAINED_PROBE_RESULT_ALLOW 2u

/* Durable boot-phase timing record.  The nuttx-boot-ms-* and loader CP0
 * markers live in the wrapping ring journal and are lost when a storage
 * flood or a Linux marker burst wraps it, or when the loader dumps the
 * ring before this boot's own markers are appended.  The cold/warm boot
 * split must stay visible across sessions, so mirror the probe record in
 * a fixed raw diagnostic slot (words 44..55, free).  Layout: [0] magic,
 * [1] seq, [2] loader entry CP0 count, [3] loader handoff CP0 count,
 * [4] NuttX config-load elapsed ms (per-boot delta, baseline-subtracted),
 * [5] menu-ready elapsed ms, [6] flags (bit0 had config, bit1 default
 * refused), [7] storage mount elapsed ms, [8] TIMER5 free-run count at
 * NuttX tick start (tick0; nonzero after a warm reboot because the
 * previous OS session keeps TIMER5 running), [9] explorer directory-list
 * elapsed ms (baseline-subtracted), [10] explorer first-frame draw
 * elapsed ms, [11] spare.  The list/draw split lives here too because
 * the bootloader-menu-list-ms / bootloader-menu-draw-ms ring markers are
 * evicted whenever a large image staging read floods the journal (every
 * UniFrog/Linux boot), which made the menu phase un-attributable in
 * runs 324/325. */
#define SF2000_RETAINED_BOOT_DIAG_MAGIC 0x42544744u
#define SF2000_RETAINED_BOOT_DIAG_SLOT 44u
#define SF2000_RETAINED_BOOT_DIAG_FLAG_CONFIG 1u
#define SF2000_RETAINED_BOOT_DIAG_FLAG_REFUSED 2u

/* Loader CP0 Count snapshots for the boot-phase record.  The loader writes
 * its entry and handoff Count values into raw words 56/57 (free, after the
 * boot diag record's 44..55) at every boot; the NuttX bootloader reads them
 * back when publishing the durable boot diag record.  The 0x06820000
 * handoff diag region is rewritten by the NuttX handoff context, so the
 * raw-block copy is what survives into the record. */
#define SF2000_RETAINED_LOADER_CP0_SLOT 56u

/* TIMER5 free-run baseline for the boot diag record.  up_timer_initialize()
 * stores the current 1 MHz TIMER5 count here at NuttX tick start; the
 * bootloader subtracts it from later TIMER5 reads so config_ms/menu_ms are
 * true per-boot deltas.  TIMER5 is never zeroed on warm reboots - the
 * previous OS session (Linux/UniFrog) keeps it running - so an absolute
 * read after a Linux session reports the whole prior uptime as "config ms"
 * (observed as ~10-19 s in runs 317/320/321 vs 43 ms on cold boots).
 * Word 58 is free (loader CP0 uses 56/57). */
#define SF2000_RETAINED_TIMER5_BASE_SLOT 58u

/* Flat-BIN (UniFrog) pre-main hang auto-retry latch.  Before a UniFrog
 * handoff the bootloader zeroes UniFrog's boot-trace magic and stores the
 * handoff path (byte buffer at 0x06810300) plus a retry counter here
 * (words 59/60/61 are free: loader CP0 uses 56/57, TIMER5 baseline 58).
 * The 20 s recovery watchdog reset preserves this raw block, so on the
 * next boot the bootloader can tell whether UniFrog's stub ever ran (trace
 * magic written) and auto-boot the recorded path once more instead of
 * dropping to the menu after a hang.  0 = idle, 1/2 = consecutive
 * attempts. */
#define SF2000_RETAINED_UNIFROG_RETRY_SLOT 59u

/* Linux "started" magic slot (word at 0x068100f0): the screen service
 * writes SF2000_LINUX_STARTED_MAGIC after its first successful present.
 * The recovery-retry flow reads it on the next boot to tell a linux that
 * reached userland (warm reboot / post-start reset take the normal flow)
 * from a pre-takeover hang (bounded auto-retry, then the menu). */
#define SF2000_RETAINED_LINUX_STARTED_SLOT 60u
#define SF2000_LINUX_STARTED_MAGIC 0x4c535441u

#define SF2000_RETAINED_IMAGE_PHASE_BEGIN          1u
#define SF2000_RETAINED_IMAGE_PHASE_STORAGE_START  2u
#define SF2000_RETAINED_IMAGE_PHASE_MOUNT          3u
#define SF2000_RETAINED_IMAGE_PHASE_RESOLVE        4u
#define SF2000_RETAINED_IMAGE_PHASE_SIZE           5u
#define SF2000_RETAINED_IMAGE_PHASE_READ_BEGIN     6u
#define SF2000_RETAINED_IMAGE_PHASE_READ_DONE      7u
#define SF2000_RETAINED_IMAGE_PHASE_FAT_NEXT       8u
#define SF2000_RETAINED_IMAGE_PHASE_READ_FAIL      9u
#define SF2000_RETAINED_IMAGE_PHASE_ERROR         10u
#define SF2000_RETAINED_IMAGE_PHASE_READ_OK        11u
#define SF2000_RETAINED_IMAGE_PHASE_HANDOFF_READY 12u
#define SF2000_RETAINED_IMAGE_PHASE_VENDOR_GP     13u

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
void sf2000_retained_image_begin(uint32_t path_hash, uint32_t mode,
                                 uint32_t capacity, uint32_t vendor_gp);
void sf2000_retained_image_event(uint32_t phase, uint32_t value,
                                 uint32_t detail);
void sf2000_retained_image_file(uint32_t file_size, uint32_t prefix,
                                uint32_t payload_size, uint32_t destination);
void sf2000_retained_image_end(void);
void sf2000_retained_probe_event(uint32_t path_hash, uint32_t result,
                                 uint32_t flags);

void sf2000_retained_boot_event(uint32_t loader_entry_cp0,
                                uint32_t loader_handoff_cp0,
                                uint32_t config_ms, uint32_t menu_ms,
                                uint32_t mount_ms, uint32_t tick0,
                                uint32_t flags, uint32_t menu_list_ms,
                                uint32_t menu_draw_ms);

#endif
