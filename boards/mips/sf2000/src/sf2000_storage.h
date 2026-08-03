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

/* Read a regular file from the card through the stable stock-FatFs bridge.
 * The bridge is deliberately kept behind this small interface so a future
 * native NuttX SD/MMC driver can replace it without changing libretro code. */
int sf2000_storage_read_file(const char *path, void *destination,
                             size_t capacity, size_t *size);

/* Replace the stock loader's fixed BIOS/bisrv.asd file with a validated ASD
 * image.  The caller owns the image buffer and must reset through the stock
 * loader after this returns successfully. */
int sf2000_storage_install_stock_asd(const void *image, size_t size);

/* Enumerate a directory using the volume's VFAT entries.  Names are returned
 * in their long-name form when present; the short entry is only used for a
 * genuinely short-name-only file.  The path must use the OS-facing mount
 * root, for example /media/mmcblk0/ROMS. */
int sf2000_storage_list_directory(const char *path,
                                  struct sf2000_storage_entry *entries,
                                  size_t capacity, size_t *count);

#endif
