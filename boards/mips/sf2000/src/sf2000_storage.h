/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_STORAGE_H
#define __BOARDS_MIPS_SF2000_SRC_STORAGE_H

#include <stddef.h>
#include <stdint.h>

#define SF2000_STORAGE_NAME_MAX 255u

struct sf2000_storage_entry
{
  char name[SF2000_STORAGE_NAME_MAX + 1u];
  uint32_t size;
  uint8_t directory;
};

/* Read a regular file through the selected read-only card backend.  The
 * default backend owns the HC15xx card state and parses MBR/FAT16/FAT32
 * directly; SF2000_NUTTX_STORAGE_NATIVE=0 selects the legacy path which
 * reuses the stock loader's FatFs metadata and card state. */
int sf2000_storage_read_file(const char *path, void *destination,
                             size_t capacity, size_t *size);

/* Read only the first `capacity` bytes of a regular file.  Unlike
 * sf2000_storage_read_file, a file larger than the buffer is not an error:
 * the prefix is read and *size reports how many bytes were delivered.  Used
 * by the boot image classifier to probe a small window of arbitrary-size
 * files (logs, ROMs, media) without staging them. */
int sf2000_storage_read_prefix(const char *path, void *destination,
                               size_t capacity, size_t *size);

/* Rewrite an existing regular file in place (same size or smaller) through
 * the native memory-to-card DMA engine.  Growing the cluster chain is not
 * supported (-2) because it would require FAT allocation.  Data sectors are
 * written before the directory-entry size field, so an interrupted write
 * leaves the old size rather than a corrupt filesystem. */
int sf2000_storage_write_file(const char *path, const void *data,
                              size_t size);

/* Create a single-level directory through the native FAT writer (parent
 * must exist).  Returns 0 when the directory already exists or was created,
 * -1 on error, -2 when a regular file occupies the name, and -3 when the
 * parent directory is missing. */
int sf2000_storage_mkdir(const char *path);

/* Flush the card so it can be removed safely: resets the metadata cache and
 * forces a final write + verify of the FAT32 FSINFO sector.  Returns 0 when
 * the card is in a known-good, flushed state.  The bootloader's "power off"
 * menu entry calls this before telling the user the card can be removed. */
int sf2000_storage_sync(void);

unsigned int sf2000_storage_path_hash(const char *path);

/* Total wall-clock time spent inside the native mount path (including any
 * mount retries) since the bootloader's storage layer started, in
 * milliseconds.  Published into the durable boot diag record so a slow boot
 * can be split into SD identify/mount vs config load. */
uint32_t sf2000_storage_mount_ms(void);

/* Enumerate a directory using the volume's VFAT entries.  Names are returned
 * in their long-name form when present; the short entry is only used for a
 * genuinely short-name-only file.  The path must use the OS-facing mount
 * root, for example /media/mmcblk0/ROMS. */
int sf2000_storage_list_directory(const char *path,
                                  struct sf2000_storage_entry *entries,
                                  size_t capacity, size_t *count);

#endif
