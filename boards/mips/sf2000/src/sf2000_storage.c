/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_storage.h"
#include "sf2000_sdio.h"

#include <nuttx/cache.h>
#include <stdint.h>
#include <string.h>

#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

#include "sf2000_watchdog.h"

#define SF2000_STORAGE_SECTOR 512u
#define SF2000_STORAGE_FILE_CHUNK_SECTORS 16u
#define SF2000_FAT_ATTR_DIRECTORY 0x10u
#define SF2000_FAT_ATTR_LFN 0x0fu
#define SF2000_FAT_ATTR_VOLUME 0x08u
#define SF2000_STORAGE_LFN_MAX 255u
#define SF2000_STORAGE_DIRECTORY_SCAN_SECTORS 2048u
#define SF2000_STORAGE_SECTOR_CACHE_COUNT 128u
#define SF2000_VENDOR_DISK_WRITE_ADDR 0x81020020u
#define SF2000_STORAGE_ROOT "/media/mmcblk0/"
#define SF2000_STORAGE_ROOT_P1 "/media/mmcblk0p1/"
#define SF2000_STORAGE_ROOT_P2 "/media/mmcblk0p2/"
#define SF2000_STORAGE_ROOT_MNT "/mnt/sd/"
#define SF2000_VENDOR_FATFS_ADDR 0xa7f02000u

typedef unsigned char sf2000_u8;
typedef unsigned short sf2000_u16;
typedef unsigned int sf2000_u32;
typedef unsigned long long sf2000_u64;

typedef int (*sf2000_vendor_disk_write_fn)(sf2000_u8 drive,
                                           const sf2000_u8 *buffer,
                                           sf2000_u32 sector,
                                           sf2000_u32 count);

/* These are the vendor FatFs objects used by the bootloader.  They are an
 * ABI, not a HCRTOS dependency; keeping the definition local makes the rest
 * of NuttX independent of the stock firmware implementation. */
struct sf2000_fatfs
{
  sf2000_u8 fs_type;
  sf2000_u8 pdrv;
  sf2000_u8 n_fats;
  sf2000_u8 wflag;
  sf2000_u8 fsi_flag;
  sf2000_u8 reserved0;
  sf2000_u16 id;
  sf2000_u16 n_rootdir;
  sf2000_u16 csize;
  void *lfnbuf;
  sf2000_u8 *dirbuf;
  sf2000_u32 last_clst;
  sf2000_u32 free_clst;
  sf2000_u32 cdir;
  sf2000_u32 cdc_scl;
  sf2000_u32 cdc_size;
  sf2000_u32 cdc_ofs;
  sf2000_u32 n_fatent;
  sf2000_u32 fsize;
  sf2000_u32 volbase;
  sf2000_u32 fatbase;
  sf2000_u32 dirbase;
  sf2000_u32 database;
  sf2000_u32 bitbase;
  sf2000_u32 winsect;
  sf2000_u8 win[SF2000_STORAGE_SECTOR];
};

/* The size is taken from the MIPS32r1 stage-1 object, not from a host FatFs
 * build.  The mounted object lives in retained high RAM for the whole
 * NuttX session. */
_Static_assert(sizeof(struct sf2000_fatfs) == 588,
               "stock FatFs filesystem ABI changed");

#ifndef SF2000_NUTTX_QEMU
struct sf2000_sector_cache_entry
{
  sf2000_u32 sector;
  sf2000_u32 age;
  sf2000_u16 id;
  sf2000_u8 pdrv;
  sf2000_u8 valid;
};

/* The cache is shared by the read-only explorer path and the stock-ASD
 * installer.  It must live at file scope so a successful media write can
 * update an already cached FAT or directory sector.  Keeping stale copies
 * here makes the allocator repeatedly observe a cluster as free after it has
 * already been linked, which corrupts large ASD installations. */
static struct sf2000_sector_cache_entry
  g_storage_sector_cache[SF2000_STORAGE_SECTOR_CACHE_COUNT];
static sf2000_u8 g_storage_cache_data[SF2000_STORAGE_SECTOR_CACHE_COUNT]
  [SF2000_STORAGE_SECTOR] __attribute__((aligned(SF2000_STORAGE_SECTOR)));
static sf2000_u32 g_storage_cache_age;

_Static_assert(__alignof__(g_storage_cache_data) >= SF2000_STORAGE_SECTOR,
               "vendor disk_read cache is not sector aligned");

static void sf2000_storage_cache_writeback(
  const struct sf2000_fatfs *fs, sf2000_u32 sector,
  const sf2000_u8 *buffer)
{
  unsigned int i;

  for (i = 0; i < SF2000_STORAGE_SECTOR_CACHE_COUNT; i++)
    {
      struct sf2000_sector_cache_entry *entry =
        &g_storage_sector_cache[i];

      if (entry->valid && entry->sector == sector &&
          entry->id == fs->id && entry->pdrv == fs->pdrv)
        {
          memcpy(g_storage_cache_data[i], buffer, SF2000_STORAGE_SECTOR);
          entry->age = ++g_storage_cache_age;
        }
    }
}

static sf2000_u32 sf2000_path_hash(const char *path)
{
  sf2000_u32 hash = 2166136261u;

  while (*path != '\0')
    {
      hash ^= (sf2000_u8)*path++;
      hash *= 16777619u;
    }
  return hash;
}

static char sf2000_hex_digit(unsigned int value)
{
  value &= 0xfu;
  return value < 10u ? (char)('0' + value) : (char)('a' + value - 10u);
}

/* Retained entries have a numeric value but no separate text payload.  Store
 * the exact path in short name chunks so a power-cycle log can distinguish a
 * path-normalization error from a missing card file.  The two-character tag
 * is "in" for the frontend path, "fp" for the vendor FatFs path, "os" for
 * the documented OS-facing mount root, "lf" for a directory-resolved LFN
 * alias, and "sa" for a generated short-name fallback candidate. */
static void sf2000_mark_path(const char tag[2], const char *path)
{
  char name[SF2000_RETAINED_NAME_LEN];
  size_t offset = 0;
  unsigned int chunk = 0;

  while (path[offset] != '\0' || (offset == 0 && chunk == 0))
    {
      static const char prefix[] = "nuttx-path-";
      size_t i;

      memcpy(name, prefix, sizeof(prefix) - 1u);
      name[11] = tag[0];
      name[12] = tag[1];
      name[13] = '-';
      name[14] = sf2000_hex_digit(chunk >> 4);
      name[15] = sf2000_hex_digit(chunk);
      name[16] = ':';
      for (i = 0; i < 14u && path[offset] != '\0'; i++, offset++)
        {
          name[17u + i] = path[offset];
        }
      name[17u + i] = '\0';
      sf2000_retained_mark(name, SF2000_RETAINED_KIND_BOOT, chunk);
      chunk++;
    }
}

static unsigned char sf2000_short_upper(unsigned char value)
{
  if (value >= 'a' && value <= 'z')
    {
      value = (unsigned char)(value - 'a' + 'A');
    }
  return value;
}

struct sf2000_lfn_state
{
  sf2000_u16 characters[SF2000_STORAGE_LFN_MAX + 1u];
  sf2000_u8 checksum;
  sf2000_u8 valid;
  sf2000_u8 expected;
};

static sf2000_u16 sf2000_storage_le16(const sf2000_u8 *data)
{
  return (sf2000_u16)data[0] | (sf2000_u16)data[1] << 8;
}

static sf2000_u32 sf2000_storage_le32(const sf2000_u8 *data)
{
  return (sf2000_u32)data[0] | (sf2000_u32)data[1] << 8 |
         (sf2000_u32)data[2] << 16 | (sf2000_u32)data[3] << 24;
}

static void sf2000_lfn_reset(struct sf2000_lfn_state *state)
{
  memset(state, 0, sizeof(*state));
  memset(state->characters, 0xff, sizeof(state->characters));
}

static void sf2000_lfn_add(struct sf2000_lfn_state *state,
                           const sf2000_u8 *entry)
{
  static const sf2000_u8 offsets[] =
    { 1u, 3u, 5u, 7u, 9u, 14u, 16u, 18u, 20u, 22u, 24u, 28u, 30u };
  unsigned int order = entry[0] & 0x1fu;
  unsigned int i;
  unsigned int base;
  unsigned int count;

  if ((entry[0] & 0x40u) != 0u)
    {
      sf2000_lfn_reset(state);
      state->valid = 1u;
      state->checksum = entry[13];
      state->expected = (sf2000_u8)order;
    }
  if (!state->valid || order == 0u || order != state->expected ||
      entry[13] != state->checksum)
    {
      state->valid = 0u;
      return;
    }
  base = (order - 1u) * 13u;
  if (base >= SF2000_STORAGE_LFN_MAX + 1u)
    {
      state->valid = 0u;
      return;
    }
  count = sizeof(offsets) / sizeof(offsets[0]);
  if (count > SF2000_STORAGE_LFN_MAX + 1u - base)
    {
      count = SF2000_STORAGE_LFN_MAX + 1u - base;
    }
  for (i = 0; i < count; i++)
    {
      state->characters[base + i] = sf2000_storage_le16(entry + offsets[i]);
    }
  state->expected--;
}

static sf2000_u8 sf2000_short_name_checksum(const sf2000_u8 *entry)
{
  sf2000_u8 checksum = 0;
  unsigned int i;

  for (i = 0; i < 11u; i++)
    {
      checksum = (sf2000_u8)(((checksum & 1u) != 0u ? 0x80u : 0u) +
                             (checksum >> 1) + entry[i]);
    }
  return checksum;
}

static int sf2000_ascii_equal(unsigned char left, unsigned char right)
{
  if (left >= 'A' && left <= 'Z')
    {
      left = (unsigned char)(left + ('a' - 'A'));
    }
  if (right >= 'A' && right <= 'Z')
    {
      right = (unsigned char)(right + ('a' - 'A'));
    }
  return left == right;
}

static size_t sf2000_lfn_length(const struct sf2000_lfn_state *state)
{
  size_t length = 0;

  while (length < SF2000_STORAGE_LFN_MAX &&
         state->characters[length] != 0u &&
         state->characters[length] != 0xffffu)
    {
      length++;
    }
  return length;
}

static int sf2000_lfn_matches(const struct sf2000_lfn_state *state,
                              const char *component, size_t length)
{
  size_t i;

  if (!state->valid || state->expected != 0u ||
      sf2000_lfn_length(state) != length)
    {
      return 0;
    }
  for (i = 0; i < length; i++)
    {
      sf2000_u16 character = state->characters[i];

      if (character > 0x7fu ||
          !sf2000_ascii_equal((unsigned char)component[i],
                              (unsigned char)character))
        {
          return 0;
        }
    }
  return 1;
}

static int sf2000_short_name(const sf2000_u8 *entry, char *output,
                             size_t capacity)
{
  size_t output_length = 0;
  size_t i;

  if (capacity < 13u)
    {
      return -1;
    }
  for (i = 0; i < 8u && entry[i] != ' '; i++)
    {
      sf2000_u8 character = entry[i] == 0x05u ? 0xe5u : entry[i];

      output[output_length++] = (char)sf2000_short_upper(character);
    }
  if (entry[8] != ' ')
    {
      output[output_length++] = '.';
      for (i = 8u; i < 11u && entry[i] != ' '; i++)
        {
          output[output_length++] =
            (char)sf2000_short_upper(entry[i]);
        }
    }
  output[output_length] = '\0';
  return (int)output_length;
}

static int sf2000_short_name_matches(const sf2000_u8 *entry,
                                     const char *component, size_t length)
{
  char short_name[13];
  size_t short_length;
  size_t i;

  if (sf2000_short_name(entry, short_name, sizeof(short_name)) < 0)
    {
      return 0;
    }
  short_length = strlen(short_name);
  if (short_length != length)
    {
      return 0;
    }
  for (i = 0; i < length; i++)
    {
      if (!sf2000_ascii_equal((unsigned char)component[i],
                              (unsigned char)short_name[i]))
        {
          return 0;
        }
    }
  return 1;
}

static int sf2000_storage_read_sector(const struct sf2000_fatfs *fs,
                                      sf2000_u32 sector,
                                      sf2000_u8 *buffer)
{
  /* The stock SD bridge is a DMA-backed disk_read implementation.  Do not
   * derive its destination from the metadata structure: that used to place
   * the sector at offset 12 and made every cache miss use an address with no
   * sector/DMA alignment guarantee.  A dedicated 512-byte-aligned backing
   * store matches the buffers used by the bootloader and FatFs. */
  struct sf2000_sector_cache_entry *slot = NULL;
  sf2000_u32 oldest = 0xffffffffu;
  unsigned int slot_index;
  unsigned int i;
  int result;

  for (i = 0; i < SF2000_STORAGE_SECTOR_CACHE_COUNT; i++)
    {
      if (g_storage_sector_cache[i].valid &&
          g_storage_sector_cache[i].sector == sector &&
          g_storage_sector_cache[i].id == fs->id &&
          g_storage_sector_cache[i].pdrv == fs->pdrv)
        {
          g_storage_sector_cache[i].age = ++g_storage_cache_age;
          memcpy(buffer, g_storage_cache_data[i], SF2000_STORAGE_SECTOR);
          return 0;
        }
      if (!g_storage_sector_cache[i].valid ||
          g_storage_sector_cache[i].age < oldest)
        {
          oldest = g_storage_sector_cache[i].age;
          slot = &g_storage_sector_cache[i];
        }
    }

  slot_index = (unsigned int)(slot - g_storage_sector_cache);
  /* Keep FAT and directory sectors cached, but make every cache miss a
   * bounded source-owned controller transaction. */
  slot->valid = 0;
  sf2000_retained_mark("nuttx-storage-sector-buffer",
                       SF2000_RETAINED_KIND_BOOT,
                       (sf2000_u32)(uintptr_t)g_storage_cache_data[slot_index]);
  sf2000_watchdog_storage_begin(sector);
  result = sf2000_sdio_read(fs->pdrv, g_storage_cache_data[slot_index],
                            sector, 1u);
  sf2000_watchdog_storage_end(sector, result);
  if (result != 0)
    {
      return result;
    }

  slot->sector = sector;
  slot->id = fs->id;
  slot->pdrv = fs->pdrv;
  slot->age = ++g_storage_cache_age;
  slot->valid = 1;
  memcpy(buffer, g_storage_cache_data[slot_index], SF2000_STORAGE_SECTOR);
  return result;
}

static int sf2000_storage_fat_next(const struct sf2000_fatfs *fs,
                                   sf2000_u32 cluster, sf2000_u32 *next,
                                   sf2000_u8 *fat_sector)
{
  sf2000_u32 offset;
  sf2000_u32 sector;
  sf2000_u32 entry_offset;
  sf2000_u32 value;

  if (cluster < 2u || cluster >= fs->n_fatent || fs->fs_type < 2u ||
      fs->fs_type > 3u)
    {
      return -1;
    }
  offset = cluster * (fs->fs_type == 3u ? 4u : 2u);
  sector = fs->fatbase + offset / SF2000_STORAGE_SECTOR;
  entry_offset = offset % SF2000_STORAGE_SECTOR;
  if (entry_offset + (fs->fs_type == 3u ? 4u : 2u) >
      SF2000_STORAGE_SECTOR ||
      sf2000_storage_read_sector(fs, sector, fat_sector) != 0)
    {
      return -1;
    }
  value = fs->fs_type == 3u ?
    sf2000_storage_le32(fat_sector + entry_offset) & 0x0fffffffu :
    sf2000_storage_le16(fat_sector + entry_offset);
  if (value >= (fs->fs_type == 3u ? 0x0ffffff8u : 0xfff8u))
    {
      return 1;
    }
  if (value < 2u || value >= fs->n_fatent)
    {
      return -1;
    }
  *next = value;
  return 0;
}

static int sf2000_storage_scan_directory_sector(
  const struct sf2000_fatfs *fs, sf2000_u32 sector, const char *component,
  size_t component_length, struct sf2000_lfn_state *lfn, char *short_name,
  size_t short_name_capacity, sf2000_u32 *child_cluster,
  sf2000_u8 *attribute, sf2000_u32 *child_size,
  sf2000_u8 *directory_sector, sf2000_u32 *found_sector,
  sf2000_u32 *found_offset)
{
  unsigned int offset;

  if (sf2000_storage_read_sector(fs, sector, directory_sector) != 0)
    {
      return -1;
    }
  for (offset = 0; offset < SF2000_STORAGE_SECTOR; offset += 32u)
    {
      const sf2000_u8 *entry = directory_sector + offset;
      sf2000_u8 attributes = entry[11];
      int match = 0;

      if (entry[0] == 0u)
        {
          return 1;
        }
      if (entry[0] == 0xe5u)
        {
          sf2000_lfn_reset(lfn);
          continue;
        }
      if (attributes == SF2000_FAT_ATTR_LFN)
        {
          sf2000_lfn_add(lfn, entry);
          continue;
        }
      /* A volume label occupies the same 32-byte directory-entry space as a
       * file or directory, but it is never a path component.  Do this check
       * before both the LFN and short-name comparisons: a label such as
       * "sf2000" otherwise wins the lookup with cluster zero and makes the
       * real directory look unavailable. */
      if ((attributes & SF2000_FAT_ATTR_VOLUME) != 0u)
        {
          sf2000_lfn_reset(lfn);
          continue;
        }
      if ((attributes & SF2000_FAT_ATTR_VOLUME) == 0u &&
          sf2000_short_name_checksum(entry) == lfn->checksum &&
          sf2000_lfn_matches(lfn, component, component_length))
        {
          match = 1;
        }
      if (!match && sf2000_short_name_matches(entry, component,
                                               component_length))
        {
          match = 1;
        }
      if (match)
        {
          if (sf2000_short_name(entry, short_name, short_name_capacity) < 0)
            {
              return -1;
            }
          *attribute = attributes;
          *child_cluster = (sf2000_u32)sf2000_storage_le16(entry + 20u) << 16 |
                           sf2000_storage_le16(entry + 26u);
          *child_size = sf2000_storage_le32(entry + 28u);
          if (found_sector != NULL)
            *found_sector = sector;
          if (found_offset != NULL)
            *found_offset = offset;
          return 0;
        }
      sf2000_lfn_reset(lfn);
    }
  return 2;
}

static int sf2000_storage_find_component(const struct sf2000_fatfs *fs,
                                         sf2000_u32 directory,
                                         int root_directory,
                                         const char *component,
                                         size_t component_length,
                                         char *short_name,
                                         size_t short_name_capacity,
                                         sf2000_u32 *child_cluster,
                                         sf2000_u8 *attribute,
                                         sf2000_u32 *child_size,
                                         sf2000_u32 *found_sector,
                                         sf2000_u32 *found_offset)
{
  static sf2000_u8 directory_sector[SF2000_STORAGE_SECTOR];
  static sf2000_u8 fat_sector[SF2000_STORAGE_SECTOR];
  static struct sf2000_lfn_state lfn;
  sf2000_u32 scanned = 0;

  sf2000_retained_mark("nuttx-storage-find-begin",
                       SF2000_RETAINED_KIND_BOOT,
                       ((sf2000_u32)component_length << 24) |
                       (directory & 0x00ffffffu));

  sf2000_lfn_reset(&lfn);
  if (root_directory && fs->fs_type == 2u)
    {
      sf2000_u32 sectors =
        ((sf2000_u32)fs->n_rootdir * 32u + SF2000_STORAGE_SECTOR - 1u) /
        SF2000_STORAGE_SECTOR;
      sf2000_u32 sector;

      for (sector = 0; sector < sectors; sector++)
        {
          int result = sf2000_storage_scan_directory_sector(
            fs, fs->dirbase + sector, component, component_length, &lfn,
            short_name, short_name_capacity, child_cluster, attribute,
            child_size, directory_sector, found_sector, found_offset);

          if (result != 2)
            {
              sf2000_retained_mark("nuttx-storage-find-result",
                                   SF2000_RETAINED_KIND_BOOT,
                                   (result == 0 ? 0x80000000u : 0u) |
                                   (scanned & 0x00ffffffu));
              if (result == 0)
                {
                  sf2000_retained_mark("nuttx-storage-find-entry",
                                       SF2000_RETAINED_KIND_BOOT,
                                       (*child_cluster & 0x00ffffffu) |
                                       ((sf2000_u32)*attribute << 24));
                }
              return result == 0 ? 0 : -1;
            }
        }
      return -1;
    }

  if (directory < 2u || fs->csize == 0u)
    {
      return -1;
    }
  while (directory >= 2u && directory < fs->n_fatent &&
         scanned < SF2000_STORAGE_DIRECTORY_SCAN_SECTORS)
    {
      sf2000_u32 sector_in_cluster;
      sf2000_u32 next;
      int next_result;

      for (sector_in_cluster = 0; sector_in_cluster < fs->csize;
           sector_in_cluster++)
        {
          sf2000_u32 sector = fs->database +
            (directory - 2u) * fs->csize + sector_in_cluster;
          int result;

          scanned++;
          result = sf2000_storage_scan_directory_sector(
            fs, sector, component, component_length, &lfn, short_name,
            short_name_capacity, child_cluster, attribute, child_size,
            directory_sector, found_sector, found_offset);
          if (result != 2)
            {
              sf2000_retained_mark("nuttx-storage-find-result",
                                   SF2000_RETAINED_KIND_BOOT,
                                   (result == 0 ? 0x80000000u : 0u) |
                                   (scanned & 0x00ffffffu));
              if (result == 0)
                {
                  sf2000_retained_mark("nuttx-storage-find-entry",
                                       SF2000_RETAINED_KIND_BOOT,
                                       (*child_cluster & 0x00ffffffu) |
                                       ((sf2000_u32)*attribute << 24));
                }
              return result == 0 ? 0 : -1;
            }
          if (scanned >= SF2000_STORAGE_DIRECTORY_SCAN_SECTORS)
            {
              return -1;
            }
        }
      next_result = sf2000_storage_fat_next(fs, directory, &next,
                                             fat_sector);
      if (next_result != 0)
        {
          return -1;
        }
      if (next == directory)
        {
          /* A self-referential FAT chain is corrupt.  Do not rescan the same
           * directory sector forever while resolving one path component. */
          return -1;
        }
      directory = next;
    }
  return -1;
}

static const char *sf2000_storage_fat_path(const char *path);

static int sf2000_lfn_to_utf8(const struct sf2000_lfn_state *state,
                              char *output, size_t capacity)
{
  size_t length = sf2000_lfn_length(state);
  size_t input;
  size_t output_length = 0;

  if (!state->valid || state->expected != 0u || capacity == 0u)
    {
      return -1;
    }
  for (input = 0; input < length; input++)
    {
      sf2000_u32 codepoint = state->characters[input];
      size_t bytes;

      if (codepoint >= 0xd800u && codepoint <= 0xdbffu &&
          input + 1u < length && state->characters[input + 1u] >= 0xdc00u &&
          state->characters[input + 1u] <= 0xdfffu)
        {
          codepoint = 0x10000u + ((codepoint - 0xd800u) << 10) +
            (state->characters[++input] - 0xdc00u);
        }
      else if (codepoint >= 0xd800u && codepoint <= 0xdfffu)
        {
          codepoint = '?';
        }

      if (codepoint <= 0x7fu)
        {
          bytes = 1u;
        }
      else if (codepoint <= 0x7ffu)
        {
          bytes = 2u;
        }
      else if (codepoint <= 0xffffu)
        {
          bytes = 3u;
        }
      else
        {
          bytes = 4u;
        }
      if (output_length + bytes + 1u > capacity)
        {
          break;
        }
      if (bytes == 1u)
        {
          output[output_length++] = (char)codepoint;
        }
      else if (bytes == 2u)
        {
          output[output_length++] = (char)(0xc0u | (codepoint >> 6));
          output[output_length++] = (char)(0x80u | (codepoint & 0x3fu));
        }
      else if (bytes == 3u)
        {
          output[output_length++] = (char)(0xe0u | (codepoint >> 12));
          output[output_length++] =
            (char)(0x80u | ((codepoint >> 6) & 0x3fu));
          output[output_length++] = (char)(0x80u | (codepoint & 0x3fu));
        }
      else
        {
          output[output_length++] = (char)(0xf0u | (codepoint >> 18));
          output[output_length++] =
            (char)(0x80u | ((codepoint >> 12) & 0x3fu));
          output[output_length++] =
            (char)(0x80u | ((codepoint >> 6) & 0x3fu));
          output[output_length++] = (char)(0x80u | (codepoint & 0x3fu));
        }
    }
  if (output_length == 0u)
    {
      return -1;
    }
  output[output_length] = '\0';
  return input == length ? 0 : 1;
}

static int sf2000_storage_directory_path(const char *path,
                                          const char **fat_path)
{
  static const char root_without_slash[] = "/media/mmcblk0";

  if (path == NULL || fat_path == NULL)
    {
      return -1;
    }
  if (strcmp(path, root_without_slash) == 0)
    {
      *fat_path = "";
      return 0;
    }
  *fat_path = sf2000_storage_fat_path(path);
  while (**fat_path == '/')
    {
      (*fat_path)++;
    }
  return 0;
}

static int sf2000_storage_resolve_directory(const struct sf2000_fatfs *fs,
                                            const char *path,
                                            sf2000_u32 *directory,
                                            int *root_directory)
{
  const char *source;
  sf2000_u32 current = fs->fs_type == 3u ? fs->dirbase : 0u;
  int root = fs->fs_type == 2u;

  if (sf2000_storage_directory_path(path, &source) != 0)
    {
      return -1;
    }
  sf2000_mark_path("di", path);
  sf2000_retained_mark("nuttx-storage-dir-hash",
                       SF2000_RETAINED_KIND_BOOT,
                       sf2000_path_hash(source));
  while (*source != '\0')
    {
      const char *component = source;
      size_t component_length;
      char short_name[13];
      sf2000_u32 child_cluster;
      sf2000_u32 child_size;
      sf2000_u8 attribute;

      while (*source != '\0' && *source != '/')
        {
          source++;
        }
      component_length = (size_t)(source - component);
      sf2000_retained_mark("nuttx-storage-dir-component",
                           SF2000_RETAINED_KIND_BOOT,
                           ((sf2000_u32)component_length << 24) |
                           (sf2000_path_hash(component) & 0x00ffffffu));
      if (component_length == 0u ||
          sf2000_storage_find_component(fs, current, root, component,
                                        component_length, short_name,
                                        sizeof(short_name), &child_cluster,
                                        &attribute, &child_size, NULL,
                                        NULL) != 0 ||
          (attribute & SF2000_FAT_ATTR_DIRECTORY) == 0u)
        {
          sf2000_retained_mark("nuttx-storage-dir-fail",
                               SF2000_RETAINED_KIND_BOOT,
                               ((sf2000_u32)component_length << 24) |
                               (current & 0x00ffffffu));
          return -1;
        }
      sf2000_retained_mark("nuttx-storage-dir-child",
                           SF2000_RETAINED_KIND_BOOT,
                           (child_cluster & 0x00ffffffu) |
                           ((sf2000_u32)attribute << 24));
      current = child_cluster;
      root = 0;
      if (*source == '/')
        {
          source++;
        }
    }
  *directory = current;
  *root_directory = root;
  return 0;
}

static int sf2000_storage_copy_directory_entry(
  const sf2000_u8 *entry, const struct sf2000_lfn_state *lfn,
  struct sf2000_storage_entry *output)
{
  int result = -1;

  if (lfn->valid && lfn->expected == 0u &&
      sf2000_short_name_checksum(entry) == lfn->checksum)
    {
      result = sf2000_lfn_to_utf8(lfn, output->name,
                                  sizeof(output->name));
    }
  if (result < 0)
    {
      result = sf2000_short_name(entry, output->name, sizeof(output->name));
    }
  if (result < 0)
    {
      return -1;
    }
  output->directory =
    (entry[11] & SF2000_FAT_ATTR_DIRECTORY) != 0u;
  output->size = sf2000_storage_le32(entry + 28u);
  return 0;
}

static int sf2000_storage_is_dot_entry(const char *name)
{
  return (name[0] == '.' && name[1] == '\0') ||
         (name[0] == '.' && name[1] == '.' && name[2] == '\0');
}

static int sf2000_storage_list_directory_sector(
  const struct sf2000_fatfs *fs, sf2000_u32 sector,
  struct sf2000_lfn_state *lfn, struct sf2000_storage_entry *entries,
  size_t capacity, size_t *count, sf2000_u8 *directory_sector)
{
  unsigned int offset;

  if (sf2000_storage_read_sector(fs, sector, directory_sector) != 0)
    {
      return -1;
    }
  for (offset = 0; offset < SF2000_STORAGE_SECTOR; offset += 32u)
    {
      const sf2000_u8 *entry = directory_sector + offset;
      sf2000_u8 attributes = entry[11];

      if (entry[0] == 0u)
        {
          return 1;
        }
      if (entry[0] == 0xe5u)
        {
          sf2000_lfn_reset(lfn);
          continue;
        }
      if (attributes == SF2000_FAT_ATTR_LFN)
        {
          sf2000_lfn_add(lfn, entry);
          continue;
        }
      if ((attributes & SF2000_FAT_ATTR_VOLUME) == 0u && *count < capacity)
        {
          if (sf2000_storage_copy_directory_entry(entry, lfn,
                                                  &entries[*count]) != 0)
            {
              return -1;
            }
          /* FAT stores these navigation entries in every non-root
           * directory.  They are filesystem bookkeeping, not children the
           * explorer can open: exposing them makes A append "." or ".." to
           * the displayed path and bypasses the browser's B/parent logic. */
          if (!sf2000_storage_is_dot_entry(entries[*count].name))
            {
              sf2000_mark_path("ex", entries[*count].name);
              (*count)++;
              if (*count == capacity)
                {
                  /* The explorer has no place to display more entries.
                   * Treat the capacity limit like an end marker so a huge
                   * or damaged directory cannot monopolize the UI task. */
                  return 1;
                }
            }
        }
      sf2000_lfn_reset(lfn);
    }
  return 0;
}

static int sf2000_storage_list_directory_entries(
  const struct sf2000_fatfs *fs, sf2000_u32 directory, int root_directory,
  struct sf2000_storage_entry *entries, size_t capacity, size_t *count)
{
  static sf2000_u8 directory_sector[SF2000_STORAGE_SECTOR];
  static sf2000_u8 fat_sector[SF2000_STORAGE_SECTOR];
  static struct sf2000_lfn_state lfn;
  sf2000_u32 scanned = 0;

  sf2000_lfn_reset(&lfn);
  if (root_directory && fs->fs_type == 2u)
    {
      sf2000_u32 sectors =
        ((sf2000_u32)fs->n_rootdir * 32u + SF2000_STORAGE_SECTOR - 1u) /
        SF2000_STORAGE_SECTOR;
      sf2000_u32 sector;

      for (sector = 0; sector < sectors; sector++)
        {
          int result = sf2000_storage_list_directory_sector(
            fs, fs->dirbase + sector, &lfn, entries, capacity, count,
            directory_sector);

          if (result < 0 || result == 1)
            {
              return result < 0 ? -1 : 0;
            }
        }
      return 0;
    }

  if (directory < 2u || fs->csize == 0u)
    {
      return -1;
    }
  while (directory >= 2u && directory < fs->n_fatent &&
         scanned < SF2000_STORAGE_DIRECTORY_SCAN_SECTORS)
    {
      sf2000_u32 sector_in_cluster;
      sf2000_u32 next;
      int next_result;

      for (sector_in_cluster = 0; sector_in_cluster < fs->csize;
           sector_in_cluster++)
        {
          sf2000_u32 sector = fs->database +
            (directory - 2u) * fs->csize + sector_in_cluster;
          int result;

          scanned++;
          result = sf2000_storage_list_directory_sector(
            fs, sector, &lfn, entries, capacity, count, directory_sector);
          if (result < 0 || result == 1)
            {
              return result < 0 ? -1 : 0;
            }
          if (scanned >= SF2000_STORAGE_DIRECTORY_SCAN_SECTORS)
            {
              return -1;
            }
        }
      next_result = sf2000_storage_fat_next(fs, directory, &next,
                                             fat_sector);
      if (next_result == 1)
        {
          return 0;
        }
      if (next_result != 0)
        {
          return -1;
        }
      if (next == directory)
        {
          /* A self-referential FAT chain is corrupt.  Without this guard the
           * bounded scan still revisits the same sectors thousands of times
           * and appears as a frozen browser. */
          return -1;
        }
      directory = next;
    }
  return -1;
}

static const char *sf2000_storage_fat_path(const char *path)
{
  static const char *const roots[] =
    {
      SF2000_STORAGE_ROOT,
      SF2000_STORAGE_ROOT_P1,
      SF2000_STORAGE_ROOT_P2,
      SF2000_STORAGE_ROOT_MNT
    };
  unsigned int i;

  /* The frontend exposes the stable OS-facing mount path, while the stock
   * FatFs ABI is called after mounting its default volume and expects a
   * volume-relative name.  The Linux family builds may expose p1/p2 or
   * /mnt/sd, so accept those aliases as well. */
  for (i = 0; i < sizeof(roots) / sizeof(roots[0]); i++)
    {
      size_t root_length = strlen(roots[i]);

      if (strncmp(path, roots[i], root_length) == 0)
        {
          return path + root_length;
        }
    }
  if (path[0] == '/')
    {
      return path + 1u;
    }
  return path;
}

static int sf2000_storage_resolve_file(const struct sf2000_fatfs *fs,
                                        const char *path,
                                        sf2000_u32 *cluster,
                                        sf2000_u32 *size,
                                        sf2000_u8 *attribute,
                                        sf2000_u32 *entry_sector,
                                        sf2000_u32 *entry_offset)
{
  const char *source = path;
  sf2000_u32 directory = fs->fs_type == 3u ? fs->dirbase : 0u;
  int root_directory = fs->fs_type == 2u;

  if (source == NULL || *source == '\0' || cluster == NULL ||
      size == NULL || attribute == NULL)
    {
      return -1;
    }
  while (*source != '\0')
    {
      const char *component = source;
      size_t component_length;
      char short_name[13];
      sf2000_u32 child_cluster;
      sf2000_u32 child_size;
      sf2000_u8 child_attribute;

      while (*source != '\0' && *source != '/')
        {
          source++;
        }
      component_length = (size_t)(source - component);
      if (component_length == 0u ||
          sf2000_storage_find_component(
            fs, directory, root_directory, component, component_length,
            short_name, sizeof(short_name), &child_cluster,
            &child_attribute, &child_size, entry_sector, entry_offset) != 0)
        {
          return -1;
        }
      if (*source == '/')
        {
          if ((child_attribute & SF2000_FAT_ATTR_DIRECTORY) == 0u)
            {
              return -1;
            }
          directory = child_cluster;
          root_directory = 0;
          source++;
          if (*source == '\0')
            {
              return -1;
            }
        }
      else
        {
          *cluster = child_cluster;
          *size = child_size;
          *attribute = child_attribute;
          return 0;
        }
    }
  return -1;
}

static sf2000_u8 sf2000_storage_file_buffer[
  SF2000_STORAGE_FILE_CHUNK_SECTORS * SF2000_STORAGE_SECTOR]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));

_Static_assert(__alignof__(sf2000_storage_file_buffer) >=
               SF2000_STORAGE_SECTOR,
               "vendor disk_read file buffer is not sector aligned");

static int sf2000_storage_read_file_sectors(const struct sf2000_fatfs *fs,
                                             sf2000_u32 sector,
                                             sf2000_u32 count)
{
  int result;

  if (count == 0u || count > SF2000_STORAGE_FILE_CHUNK_SECTORS)
    {
      return -1;
    }
  sf2000_retained_mark("nuttx-storage-file-buffer",
                       SF2000_RETAINED_KIND_BOOT,
                       (sf2000_u32)(uintptr_t)sf2000_storage_file_buffer);
  sf2000_retained_mark("nuttx-storage-file-read",
                       SF2000_RETAINED_KIND_BOOT,
                       (sector & 0x00ffffffu) | (count << 24));
  sf2000_watchdog_storage_begin(sector);
  result = sf2000_sdio_read(fs->pdrv, sf2000_storage_file_buffer,
                            sector, count);
  sf2000_watchdog_storage_end(sector, result);
  return result;
}

static int sf2000_storage_write_sector(const struct sf2000_fatfs *fs,
                                       sf2000_u32 sector,
                                       const sf2000_u8 *buffer)
{
  sf2000_vendor_disk_write_fn disk_write =
    (sf2000_vendor_disk_write_fn)SF2000_VENDOR_DISK_WRITE_ADDR;
  int result;

  if (fs == NULL || buffer == NULL ||
      ((uintptr_t)buffer & (SF2000_STORAGE_SECTOR - 1u)) != 0u)
    return -1;
  up_flush_dcache((uintptr_t)buffer,
                  (uintptr_t)buffer + SF2000_STORAGE_SECTOR);
  sf2000_retained_mark("nuttx-storage-write-sector",
                       SF2000_RETAINED_KIND_BOOT, sector);
  sf2000_watchdog_storage_begin(sector);
  result = disk_write(fs->pdrv, buffer, sector, 1u);
  sf2000_watchdog_storage_end(sector, result);
  if (result == 0)
    {
      sf2000_storage_cache_writeback(fs, sector, buffer);
    }
  return result;
}

static int sf2000_storage_fat_read_entry(const struct sf2000_fatfs *fs,
                                         sf2000_u32 cluster,
                                         sf2000_u32 *value,
                                         sf2000_u8 *fat_sector)
{
  sf2000_u32 entry_bytes;
  sf2000_u32 sector;
  sf2000_u32 offset;

  if (fs == NULL || value == NULL || fat_sector == NULL || cluster < 2u ||
      cluster >= fs->n_fatent || (fs->fs_type != 2u && fs->fs_type != 3u))
    return -1;
  entry_bytes = fs->fs_type == 3u ? 4u : 2u;
  offset = cluster * entry_bytes;
  sector = fs->fatbase + offset / SF2000_STORAGE_SECTOR;
  offset %= SF2000_STORAGE_SECTOR;
  if (offset + entry_bytes > SF2000_STORAGE_SECTOR ||
      sf2000_storage_read_sector(fs, sector, fat_sector) != 0)
    return -1;
  *value = fs->fs_type == 3u ?
    sf2000_storage_le32(fat_sector + offset) & 0x0fffffffu :
    sf2000_storage_le16(fat_sector + offset);
  return 0;
}

static int sf2000_storage_fat_write_entry(const struct sf2000_fatfs *fs,
                                          sf2000_u32 cluster,
                                          sf2000_u32 value,
                                          sf2000_u8 *fat_sector)
{
  sf2000_u32 entry_bytes;
  sf2000_u32 fat;
  sf2000_u32 sector;
  sf2000_u32 offset;
  sf2000_u32 old_value;

  if (fs == NULL || fat_sector == NULL || cluster < 2u ||
      cluster >= fs->n_fatent || (fs->fs_type != 2u && fs->fs_type != 3u))
    return -1;
  entry_bytes = fs->fs_type == 3u ? 4u : 2u;
  offset = cluster * entry_bytes;
  sector = offset / SF2000_STORAGE_SECTOR;
  offset %= SF2000_STORAGE_SECTOR;
  if (offset + entry_bytes > SF2000_STORAGE_SECTOR)
    return -1;

  for (fat = 0u; fat < fs->n_fats; fat++)
    {
      sf2000_u32 fat_sector_lba = fs->fatbase + fat * fs->fsize + sector;

      if (sf2000_storage_read_sector(fs, fat_sector_lba, fat_sector) != 0)
        return -1;
      old_value = fs->fs_type == 3u ?
        sf2000_storage_le32(fat_sector + offset) :
        sf2000_storage_le16(fat_sector + offset);
      if (fs->fs_type == 3u)
        {
          sf2000_u32 next = (old_value & 0xf0000000u) |
                            (value & 0x0fffffffu);
          fat_sector[offset] = (sf2000_u8)next;
          fat_sector[offset + 1u] = (sf2000_u8)(next >> 8);
          fat_sector[offset + 2u] = (sf2000_u8)(next >> 16);
          fat_sector[offset + 3u] = (sf2000_u8)(next >> 24);
        }
      else
        {
          fat_sector[offset] = (sf2000_u8)value;
          fat_sector[offset + 1u] = (sf2000_u8)(value >> 8);
        }
      if (sf2000_storage_write_sector(fs, fat_sector_lba, fat_sector) != 0)
        return -1;
    }
  return 0;
}

static int sf2000_storage_find_free_cluster(const struct sf2000_fatfs *fs,
                                             sf2000_u32 *cluster,
                                             sf2000_u8 *fat_sector,
                                             sf2000_u32 *search_start)
{
  sf2000_u32 candidate;
  sf2000_u32 first;
  sf2000_u32 scanned = 0u;

  if (fs == NULL || cluster == NULL || fat_sector == NULL ||
      search_start == NULL || fs->n_fatent <= 2u)
    return -1;

  first = *search_start;
  if (first < 2u || first >= fs->n_fatent)
    first = 2u;
  candidate = first;

  while (scanned < fs->n_fatent - 2u)
    {
      sf2000_u32 value;

      if (sf2000_storage_fat_read_entry(fs, candidate, &value,
                                        fat_sector) != 0)
        return -1;
      if (value == 0u)
        {
          *cluster = candidate;
          candidate++;
          *search_start = candidate < fs->n_fatent ? candidate : 2u;
          return 0;
        }
      candidate++;
      if (candidate >= fs->n_fatent)
        candidate = 2u;
      scanned++;
    }
  return -1;
}

static int sf2000_storage_install_stock_asd_physical(const void *image,
                                                     size_t size)
{
  const struct sf2000_fatfs *fs =
    (const struct sf2000_fatfs *)(uintptr_t)SF2000_VENDOR_FATFS_ADDR;
  static sf2000_u8 fat_sector[SF2000_STORAGE_SECTOR]
    __attribute__((aligned(SF2000_STORAGE_SECTOR)));
  static sf2000_u8 directory_sector[SF2000_STORAGE_SECTOR]
    __attribute__((aligned(SF2000_STORAGE_SECTOR)));
  static sf2000_u8 write_sector[SF2000_STORAGE_SECTOR]
    __attribute__((aligned(SF2000_STORAGE_SECTOR)));
  sf2000_u32 cluster;
  sf2000_u32 old_size;
  sf2000_u8 attribute;
  sf2000_u32 entry_sector;
  sf2000_u32 entry_offset;
  sf2000_u32 bytes_per_cluster;
  sf2000_u32 required_clusters;
  sf2000_u32 cluster_index;
  sf2000_u32 remaining;
  sf2000_u32 current_cluster;
  sf2000_u32 search_start = 2u;
  const sf2000_u8 *source = (const sf2000_u8 *)image;

  if (image == NULL || size == 0u || size > 0xffffffffu ||
      fs->fs_type < 2u || fs->fs_type > 3u || fs->csize == 0u)
    return -1;
  /* The normal retained ring is intentionally verbose and can wrap while a
   * multi-megabyte image is being read.  Keep the installer state in the
   * compact raw diagnostic words as well, so a quick power-cycle still shows
   * whether failure happened during lookup, allocation, or media write. */
  sf2000_retained_raw_mark(0x70u, (sf2000_u32)size);
  if (sf2000_storage_resolve_file(
        fs, "bios/bisrv.asd", &cluster, &old_size, &attribute,
        &entry_sector, &entry_offset) != 0 ||
      (attribute & SF2000_FAT_ATTR_DIRECTORY) != 0u)
    {
      sf2000_retained_mark("bootloader-stock-asd-missing",
                           SF2000_RETAINED_KIND_BOOT, 0u);
      sf2000_retained_raw_mark(0x71u, 0u);
      return -1;
    }
  sf2000_retained_raw_mark(0x72u, cluster);

  bytes_per_cluster = (sf2000_u32)fs->csize * SF2000_STORAGE_SECTOR;
  required_clusters = (sf2000_u32)(((sf2000_u64)size + bytes_per_cluster -
                                    1u) / bytes_per_cluster);
  sf2000_retained_mark("bootloader-stock-asd-size",
                       SF2000_RETAINED_KIND_BOOT, (sf2000_u32)size);
  sf2000_retained_mark("bootloader-stock-asd-clusters",
                       SF2000_RETAINED_KIND_BOOT, required_clusters);
  sf2000_retained_raw_mark(0x73u, required_clusters);
  if (required_clusters == 0u || cluster < 2u ||
      cluster >= fs->n_fatent)
    return -1;
  current_cluster = cluster;
  remaining = (sf2000_u32)size;
  for (cluster_index = 0u; cluster_index < required_clusters;
       cluster_index++)
    {
      sf2000_u32 sector_index;

      if (current_cluster < 2u || current_cluster >= fs->n_fatent)
        return -1;
      for (sector_index = 0u; sector_index < fs->csize; sector_index++)
        {
          sf2000_u32 lba = fs->database +
            (current_cluster - 2u) * fs->csize + sector_index;
          sf2000_u32 bytes = remaining > SF2000_STORAGE_SECTOR ?
                             SF2000_STORAGE_SECTOR : remaining;

          memset(write_sector, 0, sizeof(write_sector));
          if (bytes != 0u)
            memcpy(write_sector,
                   source + (size - remaining), bytes);
          if (sf2000_storage_write_sector(fs, lba, write_sector) != 0)
            {
              sf2000_retained_mark("bootloader-stock-asd-write-fail",
                                   SF2000_RETAINED_KIND_BOOT, lba);
              sf2000_retained_raw_mark(0x74u, lba);
              return -1;
            }
          if (remaining > bytes)
            remaining -= bytes;
          else
            remaining = 0u;
          if (remaining == 0u)
            break;
        }

      if (cluster_index + 1u < required_clusters)
        {
          sf2000_u32 next;
          int next_result = sf2000_storage_fat_next(
            fs, current_cluster, &next, fat_sector);

          if (next_result == 1)
            {
              if (sf2000_storage_find_free_cluster(fs, &next,
                                                   fat_sector,
                                                   &search_start) != 0 ||
                  sf2000_storage_fat_write_entry(
                    fs, current_cluster, next, fat_sector) != 0 ||
                  sf2000_storage_fat_write_entry(
                    fs, next, fs->fs_type == 3u ? 0x0fffffffu : 0xffffu,
                    fat_sector) != 0)
                return -1;
            }
          else if (next_result != 0)
            {
              return -1;
            }
          current_cluster = next;
        }
    }
  if (remaining != 0u)
    return -1;

  if (sf2000_storage_read_sector(fs, entry_sector, directory_sector) != 0)
    return -1;
  directory_sector[entry_offset + 28u] = (sf2000_u8)size;
  directory_sector[entry_offset + 29u] = (sf2000_u8)(size >> 8);
  directory_sector[entry_offset + 30u] = (sf2000_u8)(size >> 16);
  directory_sector[entry_offset + 31u] = (sf2000_u8)(size >> 24);
  if (sf2000_storage_write_sector(fs, entry_sector, directory_sector) != 0)
    return -1;
  sf2000_retained_mark("bootloader-stock-asd-installed",
                       SF2000_RETAINED_KIND_BOOT, (sf2000_u32)size);
  sf2000_retained_raw_mark(0x75u, (sf2000_u32)size);
  return 0;
}
#endif

static int sf2000_storage_read_file_manual(const char *path,
                                            void *destination,
                                            size_t capacity, size_t *size)
{
#ifdef SF2000_NUTTX_QEMU
  (void)path;
  (void)destination;
  (void)capacity;
  if (size != NULL)
    {
      *size = 0u;
    }
  sf2000_retained_mark("nuttx-storage-qemu", SF2000_RETAINED_KIND_BOOT,
                       0u);
  return -1;
#else
  const char *fat_path;
  const struct sf2000_fatfs *fs;
  sf2000_u32 cluster = 0u;
  sf2000_u32 file_size = 0u;
  sf2000_u8 attribute = 0u;
  sf2000_u32 bytes_per_cluster;
  sf2000_u32 cluster_count;
  sf2000_u32 cluster_index;
  sf2000_u32 remaining;
  size_t total = 0u;
  static sf2000_u8 fat_sector[SF2000_STORAGE_SECTOR]
    __attribute__((aligned(SF2000_STORAGE_SECTOR)));
  int result;

  if (size != NULL)
    {
      *size = 0u;
    }
  if (path == NULL || destination == NULL || capacity == 0u)
    {
      sf2000_retained_mark("nuttx-storage-invalid",
                           SF2000_RETAINED_KIND_BOOT, 0u);
      return -1;
    }

  fat_path = sf2000_storage_fat_path(path);
  sf2000_mark_path("in", path);
  sf2000_mark_path("fp", fat_path);
  sf2000_mark_path("os", SF2000_STORAGE_ROOT);
  sf2000_retained_mark("nuttx-storage-enter", SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)strlen(fat_path));
  sf2000_retained_mark("nuttx-storage-path-hash",
                       SF2000_RETAINED_KIND_BOOT,
                       sf2000_path_hash(fat_path));
  sf2000_retained_mark("nuttx-storage-fatfs",
                       SF2000_RETAINED_KIND_BOOT, SF2000_VENDOR_FATFS_ADDR);
  fs = (const struct sf2000_fatfs *)(uintptr_t)SF2000_VENDOR_FATFS_ADDR;
  sf2000_retained_mark("nuttx-storage-mount-type",
                       SF2000_RETAINED_KIND_BOOT, fs->fs_type);
  sf2000_retained_mark("nuttx-storage-mount-pdrv",
                       SF2000_RETAINED_KIND_BOOT, fs->pdrv);
  sf2000_retained_mark("nuttx-storage-mount-lfnbuf",
                       SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)(uintptr_t)fs->lfnbuf);
  sf2000_retained_mark("nuttx-storage-mount-dirbuf",
                       SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)(uintptr_t)fs->dirbuf);
  sf2000_retained_mark("nuttx-storage-mount-id",
                       SF2000_RETAINED_KIND_BOOT, fs->id);
  sf2000_retained_mark("nuttx-storage-mount-csize",
                       SF2000_RETAINED_KIND_BOOT, fs->csize);
  sf2000_retained_mark("nuttx-storage-mount-volbase",
                       SF2000_RETAINED_KIND_BOOT, fs->volbase);
  sf2000_retained_mark("nuttx-storage-mount-fatbase",
                       SF2000_RETAINED_KIND_BOOT, fs->fatbase);
  sf2000_retained_mark("nuttx-storage-mount-dirbase",
                       SF2000_RETAINED_KIND_BOOT, fs->dirbase);
  sf2000_retained_mark("nuttx-storage-mount-database",
                       SF2000_RETAINED_KIND_BOOT, fs->database);
  sf2000_retained_mark("nuttx-storage-mount-reuse",
                       SF2000_RETAINED_KIND_BOOT, 1u);
  sf2000_retained_mark("nuttx-storage-manual-open",
                       SF2000_RETAINED_KIND_BOOT, 1u);
  result = sf2000_storage_resolve_file(fs, fat_path, &cluster, &file_size,
                                       &attribute, NULL, NULL);
  sf2000_retained_mark("nuttx-storage-manual-entry",
                       SF2000_RETAINED_KIND_BOOT,
                       (cluster & 0x00ffffffu) |
                       ((sf2000_u32)attribute << 24));
  if (result != 0 || (attribute & SF2000_FAT_ATTR_DIRECTORY) != 0u)
    {
      sf2000_retained_mark("nuttx-storage-open",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      return -1;
    }
  sf2000_retained_mark("nuttx-storage-manual-size",
                       SF2000_RETAINED_KIND_BOOT, file_size);
  if ((size_t)file_size > capacity)
    {
      sf2000_retained_mark("nuttx-storage-too-large",
                           SF2000_RETAINED_KIND_BOOT, file_size);
      return -1;
    }
  if (file_size == 0u)
    {
      sf2000_retained_mark("nuttx-storage-manual-ok",
                           SF2000_RETAINED_KIND_BOOT, 0u);
      return 0;
    }
  if (cluster < 2u || cluster >= fs->n_fatent || fs->csize == 0u)
    {
      sf2000_retained_mark("nuttx-storage-manual-chain",
                           SF2000_RETAINED_KIND_BOOT, cluster);
      return -1;
    }

  bytes_per_cluster = (sf2000_u32)fs->csize * SF2000_STORAGE_SECTOR;
  if (bytes_per_cluster == 0u)
    {
      return -1;
    }
  cluster_count = (sf2000_u32)(((sf2000_u64)file_size +
                                bytes_per_cluster - 1u) /
                               bytes_per_cluster);
  remaining = file_size;
  for (cluster_index = 0u; cluster_index < cluster_count;
       cluster_index++)
    {
      sf2000_u32 sector_offset;
      sf2000_u32 cluster_bytes = remaining < bytes_per_cluster ?
                                 remaining : bytes_per_cluster;
      sf2000_u32 sectors_remaining =
        (cluster_bytes + SF2000_STORAGE_SECTOR - 1u) /
        SF2000_STORAGE_SECTOR;

      if (cluster < 2u || cluster >= fs->n_fatent)
        {
          return -1;
        }
      for (sector_offset = 0u; sectors_remaining != 0u; )
        {
          sf2000_u32 sector_count = sectors_remaining <
            SF2000_STORAGE_FILE_CHUNK_SECTORS ? sectors_remaining :
            SF2000_STORAGE_FILE_CHUNK_SECTORS;
          sf2000_u64 sector = (sf2000_u64)fs->database +
            (sf2000_u64)(cluster - 2u) * fs->csize + sector_offset;
          sf2000_u32 bytes = sector_count * SF2000_STORAGE_SECTOR;

          if (sector > 0xffffffffu ||
              sf2000_storage_read_file_sectors(fs, (sf2000_u32)sector,
                                               sector_count) != 0)
            {
              sf2000_retained_mark("nuttx-storage-manual-read",
                                   SF2000_RETAINED_KIND_BOOT,
                                   (sf2000_u32)sector);
              return -1;
            }
          if (bytes > remaining)
            {
              bytes = remaining;
            }
          memcpy((sf2000_u8 *)destination + total,
                 sf2000_storage_file_buffer, bytes);
          total += bytes;
          remaining -= bytes;
          sector_offset += sector_count;
          sectors_remaining -= sector_count;
        }
      if (remaining == 0u)
        {
          break;
        }
      result = sf2000_storage_fat_next(fs, cluster, &cluster, fat_sector);
      if (result != 0)
        {
          sf2000_retained_mark("nuttx-storage-manual-next",
                               SF2000_RETAINED_KIND_BOOT,
                               (sf2000_u32)result);
          return -1;
        }
    }
  if (remaining != 0u)
    {
      sf2000_retained_mark("nuttx-storage-manual-short",
                           SF2000_RETAINED_KIND_BOOT, remaining);
      return -1;
    }
  if (size != NULL)
    {
      *size = total;
    }
  sf2000_retained_mark("nuttx-storage-manual-ok",
                       SF2000_RETAINED_KIND_BOOT, (uint32_t)total);
  return 0;
#endif
}

int sf2000_storage_read_file(const char *path, void *destination,
                             size_t capacity, size_t *size)
{
  return sf2000_storage_read_file_manual(path, destination, capacity, size);
}

int sf2000_storage_install_stock_asd(const void *image, size_t size)
{
#ifdef SF2000_NUTTX_QEMU
  (void)image;
  (void)size;
  sf2000_retained_mark("bootloader-stock-asd-qemu-unsupported",
                       SF2000_RETAINED_KIND_BOOT, 0u);
  return -1;
#else
  return sf2000_storage_install_stock_asd_physical(image, size);
#endif
}

int sf2000_storage_list_directory(const char *path,
                                  struct sf2000_storage_entry *entries,
                                  size_t capacity, size_t *count)
{
  if (count != NULL)
    {
      *count = 0;
    }
  if (path == NULL || entries == NULL || capacity == 0u || count == NULL)
    {
      return -1;
    }
#ifdef SF2000_NUTTX_QEMU
  (void)path;
  (void)entries;
  (void)capacity;
  sf2000_retained_mark("nuttx-explorer-storage", SF2000_RETAINED_KIND_BOOT,
                       0u);
  return -1;
#else
  {
    const struct sf2000_fatfs *fs =
      (const struct sf2000_fatfs *)(uintptr_t)SF2000_VENDOR_FATFS_ADDR;
    sf2000_u32 directory;
    int root_directory;
    int result;

    sf2000_mark_path("ld", path);

    sf2000_retained_mark("nuttx-storage-mount-reuse",
                         SF2000_RETAINED_KIND_BOOT, 1u);
    sf2000_retained_mark("nuttx-storage-mount-type",
                         SF2000_RETAINED_KIND_BOOT, fs->fs_type);
    sf2000_retained_mark("nuttx-storage-mount-pdrv",
                         SF2000_RETAINED_KIND_BOOT, fs->pdrv);
    sf2000_retained_mark("nuttx-storage-mount-id",
                         SF2000_RETAINED_KIND_BOOT, fs->id);
    sf2000_retained_mark("nuttx-storage-mount-csize",
                         SF2000_RETAINED_KIND_BOOT, fs->csize);
    sf2000_retained_mark("nuttx-storage-mount-volbase",
                         SF2000_RETAINED_KIND_BOOT, fs->volbase);
    sf2000_retained_mark("nuttx-storage-mount-fatbase",
                         SF2000_RETAINED_KIND_BOOT, fs->fatbase);
    sf2000_retained_mark("nuttx-storage-mount-dirbase",
                         SF2000_RETAINED_KIND_BOOT, fs->dirbase);
    sf2000_retained_mark("nuttx-storage-mount-database",
                         SF2000_RETAINED_KIND_BOOT, fs->database);
    if (fs->fs_type < 2u || fs->fs_type > 3u ||
        sf2000_storage_resolve_directory(fs, path, &directory,
                                         &root_directory) != 0)
      {
        sf2000_retained_mark("nuttx-storage-dir-failed",
                             SF2000_RETAINED_KIND_BOOT,
                             sf2000_path_hash(path));
        sf2000_retained_mark("nuttx-explorer-directory",
                             SF2000_RETAINED_KIND_BOOT, 0u);
        return -1;
      }
    result = sf2000_storage_list_directory_entries(
      fs, directory, root_directory, entries, capacity, count);
#ifdef SF2000_NUTTX_STORAGE_TEST
    if (result == 0 && strcmp(path, SF2000_STORAGE_ROOT) == 0)
      {
        sf2000_u32 probe_directory = 0u;
        int probe_root = 0;
        int probe_result = sf2000_storage_resolve_directory(
          fs, "/media/mmcblk0/sf2000", &probe_directory, &probe_root);

        sf2000_retained_mark("nuttx-storage-probe",
                             SF2000_RETAINED_KIND_BOOT,
                             probe_result == 0 ? 1u : 0u);
        if (probe_result == 0)
          {
            static uint8_t probe_data[128];
            size_t probe_size = 0u;
            int file_result = sf2000_storage_read_file(
              "/media/mmcblk0/sf2000/NUTTX.CFG", probe_data,
              sizeof(probe_data), &probe_size);

            sf2000_retained_mark("nuttx-storage-probe-cluster",
                                 SF2000_RETAINED_KIND_BOOT,
                                 probe_directory);
            sf2000_retained_mark("nuttx-storage-probe-file",
                                 SF2000_RETAINED_KIND_BOOT,
                                 file_result == 0 ? (uint32_t)probe_size : 0u);
          }

        {
          static struct sf2000_storage_entry stress_entries[64];
          unsigned int stress_passes = 0u;
          unsigned int stress_cycle;

          /* Exercise the same repeated enter/leave traversal which exposed
           * the physical-sector-read stall.  The cache makes this bounded
           * QEMU test representative without changing normal builds. */
          for (stress_cycle = 0u; stress_cycle < 8u; stress_cycle++)
            {
              size_t stress_count = 0u;

              if (sf2000_storage_list_directory(
                    "/media/mmcblk0/sf2000", stress_entries,
                    sizeof(stress_entries) / sizeof(stress_entries[0]),
                    &stress_count) != 0)
                {
                  break;
                }
              stress_passes++;
            }
          sf2000_retained_mark("nuttx-storage-stress",
                               SF2000_RETAINED_KIND_BOOT, stress_passes);
        }

        {
          static sf2000_u8 stress_sector[SF2000_STORAGE_SECTOR]
            __attribute__((aligned(SF2000_STORAGE_SECTOR)));
          unsigned int unique_reads = 0u;

          /* The old smoke revisited one cached directory and could never
           * expose a controller failure after sustained cache misses.  Read
           * twice the metadata-cache capacity from valid partition sectors. */
          while (unique_reads < SF2000_STORAGE_SECTOR_CACHE_COUNT * 2u &&
                 sf2000_storage_read_sector(
                   fs, fs->database + unique_reads, stress_sector) == 0)
            {
              unique_reads++;
            }
          sf2000_retained_mark("nuttx-storage-unique",
                               SF2000_RETAINED_KIND_BOOT, unique_reads);

          /* Keep the long-name assertions useful after the stress pass has
           * filled the retained journal.  Normal builds do not compile this
           * block, and the browser has already decoded these names above. */
          if (result == 0)
            {
              size_t path_index;

              for (path_index = 0u; path_index < *count; path_index++)
                {
                  sf2000_mark_path("ex", entries[path_index].name);
                }
            }
        }
      }
#endif
    sf2000_retained_mark("nuttx-explorer-directory",
                         SF2000_RETAINED_KIND_BOOT,
                         result == 0 ? (uint32_t)*count : 0u);
    return result;
  }
#endif
}
