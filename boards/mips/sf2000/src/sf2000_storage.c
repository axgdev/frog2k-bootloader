/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_storage.h"
#include "sf2000_sdio.h"

#include <stdint.h>
#include <string.h>

#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

#include "sf2000_watchdog.h"

#define SF2000_STORAGE_SECTOR 512u
/* The shipping cards use 16-sector FAT clusters, so one 16-sector CMD18 +
 * CMD12 per cluster matches the card's cluster geometry exactly and is the
 * proven run-302 read shape.  The native driver supports up to 128 sectors
 * per CMD18 (SF2000_SDIO_NATIVE_MAX_BLOCKS), which is faster on cards with
 * larger clusters, but the wider chunk was part of the 6b805a2 change set
 * whose build regressed UniFrog boot on runs 305/307/309; keep the proven
 * chunk and re-test the ceiling only after the next silicon cycle. */
#define SF2000_STORAGE_FILE_CHUNK_SECTORS 16u
#define SF2000_FAT_ATTR_DIRECTORY 0x10u
#define SF2000_FAT_ATTR_LFN 0x0fu
#define SF2000_FAT_ATTR_VOLUME 0x08u
#define SF2000_STORAGE_LFN_MAX 255u
#define SF2000_STORAGE_DIRECTORY_SCAN_SECTORS 2048u
#define SF2000_STORAGE_SECTOR_CACHE_COUNT 128u
#define SF2000_STORAGE_ROOT "/media/mmcblk0/"
#define SF2000_STORAGE_ROOT_P1 "/media/mmcblk0p1/"
#define SF2000_STORAGE_ROOT_P2 "/media/mmcblk0p2/"
#define SF2000_STORAGE_ROOT_MNT "/mnt/sd/"
#define SF2000_VENDOR_FATFS_ADDR 0xa7f02000u

typedef unsigned char sf2000_u8;
typedef unsigned short sf2000_u16;
typedef unsigned int sf2000_u32;
typedef unsigned long long sf2000_u64;

sf2000_u32 sf2000_storage_path_hash(const char *path)
{
  sf2000_u32 hash = 2166136261u;

  while (*path != '\0')
    {
      hash ^= (sf2000_u8)*path++;
      hash *= 16777619u;
    }
  return hash;
}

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

/* The cache is shared by the read-only explorer path and must live at file
 * scope so repeated directory and file reads use one coherent media view. */
static struct sf2000_sector_cache_entry
  g_storage_sector_cache[SF2000_STORAGE_SECTOR_CACHE_COUNT];
static sf2000_u8 g_storage_cache_data[SF2000_STORAGE_SECTOR_CACHE_COUNT]
  [SF2000_STORAGE_SECTOR] __attribute__((aligned(SF2000_STORAGE_SECTOR)));
static sf2000_u32 g_storage_cache_age;

/* FAT32 keeps two copies of the allocation table on the cards used by the
 * stock firmware.  Keep a second sector buffer available so a failed or
 * visibly invalid entry in copy one can be checked against copy two without
 * using the caller's stack.  This is also used for the one FAT16 entry that
 * can straddle a sector boundary. */
static sf2000_u8 g_storage_fat_retry_sector[SF2000_STORAGE_SECTOR]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));

/* The stock FatFs object lives in the same high-RAM window used by fastboot
 * for large staged images.  Keep a private metadata snapshot in NuttX RAM so
 * the image destination can never turn a later FAT lookup into a lookup
 * through partially overwritten vendor state.  The manual reader does not
 * use the vendor work-buffer pointers, so those are deliberately cleared in
 * the snapshot. */
static struct sf2000_fatfs g_storage_fs_snapshot;
static sf2000_u8 g_storage_fs_snapshot_valid;
#ifdef SF2000_NUTTX_STORAGE_NATIVE
static sf2000_u8 g_storage_native_sector[SF2000_STORAGE_SECTOR]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));
static sf2000_u32 g_storage_native_mount_failure;
static uint32_t g_storage_mount_elapsed_ms;
#endif
#ifdef SF2000_NUTTX_STORAGE_COMPARE
static sf2000_u8 g_storage_compare_sector[SF2000_STORAGE_SECTOR]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));
static unsigned int g_storage_compare_count;

extern int sf2000_stock_disk_read(uint8_t drive, void *buffer,
                                  uint32_t sector, uint32_t count);
#endif

_Static_assert(__alignof__(g_storage_cache_data) >= SF2000_STORAGE_SECTOR,
               "vendor disk_read cache is not sector aligned");

static void sf2000_storage_cache_reset(void)
{
  unsigned int i;

  for (i = 0; i < SF2000_STORAGE_SECTOR_CACHE_COUNT; i++)
    {
      g_storage_sector_cache[i].valid = 0u;
      g_storage_sector_cache[i].age = 0u;
    }
  g_storage_cache_age = 0u;
}

static sf2000_u16 sf2000_storage_le16(const sf2000_u8 *data);
static sf2000_u32 sf2000_storage_le32(const sf2000_u8 *data);

#ifdef SF2000_NUTTX_STORAGE_COMPARE
static void sf2000_storage_compare_sector(sf2000_u32 sector,
                                           const sf2000_u8 *native);
#endif

#ifdef SF2000_NUTTX_STORAGE_NATIVE

static int sf2000_storage_native_read_sector(sf2000_u32 sector)
{
  int result;

  sf2000_retained_mark("nuttx-native-sector", SF2000_RETAINED_KIND_BOOT,
                       sector);
  sf2000_watchdog_storage_begin(sector);
  result = sf2000_sdio_read(0u, g_storage_native_sector, sector, 1u);
  sf2000_watchdog_storage_end(sector, result);
  if (result != 0)
    {
      sf2000_retained_mark("nuttx-native-read-fail",
                           SF2000_RETAINED_KIND_BOOT, sector);
    }
#ifdef SF2000_NUTTX_STORAGE_COMPARE
  else
    {
      sf2000_storage_compare_sector(sector, g_storage_native_sector);
    }
#endif
  return result;
}

static int sf2000_storage_native_partition_type(sf2000_u8 type)
{
  switch (type)
    {
      case 0x01u: /* FAT12; rejected after BPB inspection. */
      case 0x04u:
      case 0x06u:
      case 0x0bu:
      case 0x0cu:
      case 0x0eu:
      case 0x1bu:
      case 0x1cu:
        return 1;
      default:
        return 0;
    }
}

static int sf2000_storage_native_bpb(const sf2000_u8 *sector)
{
  sf2000_u16 bytes;
  sf2000_u8 csize;
  sf2000_u16 reserved;
  sf2000_u8 fats;
  sf2000_u32 total;
  sf2000_u32 fsize;

  if (sector[510] != 0x55u || sector[511] != 0xaau)
    return 0;
  bytes = sf2000_storage_le16(sector + 11u);
  csize = sector[13];
  reserved = sf2000_storage_le16(sector + 14u);
  fats = sector[16];
  total = sf2000_storage_le16(sector + 19u);
  if (total == 0u)
    total = sf2000_storage_le32(sector + 32u);
  fsize = sf2000_storage_le16(sector + 22u);
  if (fsize == 0u)
    fsize = sf2000_storage_le32(sector + 36u);
  return bytes == SF2000_STORAGE_SECTOR && csize != 0u &&
         (csize & (csize - 1u)) == 0u && csize <= 128u &&
         reserved != 0u && fats != 0u && total != 0u && fsize != 0u;
}

static int sf2000_storage_native_mount(
  const struct sf2000_fatfs **snapshot)
{
  struct sf2000_fatfs mounted;
  sf2000_u32 volume_base = 0u;
  sf2000_u32 volume_total;
  sf2000_u32 reserved;
  sf2000_u32 fats;
  sf2000_u32 fat_size;
  sf2000_u32 root_entries;
  sf2000_u32 root_sectors;
  sf2000_u32 overhead;
  sf2000_u32 data_sectors;
  sf2000_u32 cluster_count;
  sf2000_u32 database;
  sf2000_u32 root_cluster;
  sf2000_u32 serial;
  sf2000_u8 partition_type = 0u;
  sf2000_u8 fs_type;
  sf2000_u16 bytes_per_sector;
  sf2000_u8 sectors_per_cluster;
  sf2000_u64 end;
  sf2000_u64 fat_end;
  sf2000_u64 data_end;
  sf2000_u32 i;
  sf2000_u32 failure = 0u;
  int identity_changed;
  int found = 0;
  uint32_t mount_start;

  g_storage_native_mount_failure = 0u;
  mount_start = SF2000_REG32(SF2000_TIMER5);
  if (snapshot == NULL)
    return -1;
  if (g_storage_fs_snapshot_valid)
    {
      *snapshot = &g_storage_fs_snapshot;
      sf2000_retained_mark("nuttx-storage-native-reuse",
                           SF2000_RETAINED_KIND_BOOT,
                           g_storage_fs_snapshot.id);
      return 0;
    }

  memset(&mounted, 0, sizeof(mounted));
  if (sf2000_storage_native_read_sector(0u) != 0)
    {
      failure = 1u;
      goto fail;
    }

  /* Support both a superfloppy BPB and the partitioned media used by the
   * stock firmware.  The helper first checks sector zero as a BPB because a
   * superfloppy has no MBR partition table at all. */
  if (sf2000_storage_native_bpb(g_storage_native_sector))
    {
      found = 1;
      sf2000_retained_mark("nuttx-native-partition",
                           SF2000_RETAINED_KIND_BOOT, 0u);
    }
  else if (g_storage_native_sector[510] == 0x55u &&
           g_storage_native_sector[511] == 0xaau)
    {
      for (i = 0u; i < 4u; i++)
        {
          const sf2000_u8 *entry = g_storage_native_sector + 446u + i * 16u;
          sf2000_u8 type = entry[4];
          sf2000_u32 start = sf2000_storage_le32(entry + 8u);

          if (!sf2000_storage_native_partition_type(type) || start == 0u)
            continue;
          if (sf2000_storage_native_read_sector(start) != 0)
            continue;
          if (!sf2000_storage_native_bpb(g_storage_native_sector))
            continue;
          volume_base = start;
          partition_type = type;
          found = 1;
          sf2000_retained_mark("nuttx-native-partition",
                               SF2000_RETAINED_KIND_BOOT,
                               (sf2000_u32)type | (start << 8));
          break;
        }
    }
  if (!found)
    {
      failure = 2u;
      goto fail;
    }

  if (volume_base == 0u)
    {
      /* Sector zero is still in the backing buffer for a superfloppy. */
      volume_base = 0u;
    }
  bytes_per_sector = sf2000_storage_le16(g_storage_native_sector + 11u);
  sectors_per_cluster = g_storage_native_sector[13];
  reserved = sf2000_storage_le16(g_storage_native_sector + 14u);
  fats = g_storage_native_sector[16];
  root_entries = sf2000_storage_le16(g_storage_native_sector + 17u);
  volume_total = sf2000_storage_le16(g_storage_native_sector + 19u);
  if (volume_total == 0u)
    volume_total = sf2000_storage_le32(g_storage_native_sector + 32u);
  fat_size = sf2000_storage_le16(g_storage_native_sector + 22u);
  if (fat_size == 0u)
    fat_size = sf2000_storage_le32(g_storage_native_sector + 36u);
  root_sectors = (root_entries * 32u + SF2000_STORAGE_SECTOR - 1u) /
                 SF2000_STORAGE_SECTOR;
  overhead = reserved + root_sectors;
  if (fats != 0u && fat_size > (0xffffffffu - overhead) / fats)
    {
      failure = 3u;
      goto fail;
    }
  overhead += fats * fat_size;
  if (volume_total <= overhead)
    {
      failure = 4u;
      goto fail;
    }
  data_sectors = volume_total - overhead;
  cluster_count = data_sectors / sectors_per_cluster;
  if (cluster_count < 4085u || cluster_count > 0x0ffffffdu)
    {
      failure = 5u;
      goto fail;
    }
  fs_type = cluster_count < 65525u ? 2u : 3u;
  if (fs_type == 3u && root_entries != 0u)
    {
      failure = 6u;
      goto fail;
    }
  root_cluster = fs_type == 3u ?
    sf2000_storage_le32(g_storage_native_sector + 44u) : 0u;
  if (fs_type == 3u && (root_cluster < 2u || root_cluster >= cluster_count + 2u))
    {
      failure = 7u;
      goto fail;
    }

  end = (sf2000_u64)volume_base + volume_total;
  fat_end = (sf2000_u64)volume_base + reserved +
            (sf2000_u64)fats * fat_size;
  database = (sf2000_u32)fat_end + root_sectors;
  data_end = (sf2000_u64)database +
             (sf2000_u64)cluster_count * sectors_per_cluster;
  if (end > 0x100000000ull || fat_end > end || data_end > end ||
      database < volume_base)
    {
      failure = 8u;
      goto fail;
    }

  if (fs_type == 3u)
    {
      sf2000_u64 root_sector = (sf2000_u64)database +
        (sf2000_u64)(root_cluster - 2u) * sectors_per_cluster;

      if (root_sector + sectors_per_cluster > end)
        {
          failure = 9u;
          goto fail;
        }
    }
  serial = fs_type == 3u ? sf2000_storage_le32(g_storage_native_sector + 67u) :
    sf2000_storage_le32(g_storage_native_sector + 39u);
  mounted.fs_type = fs_type;
  mounted.pdrv = 0u;
  mounted.n_fats = (sf2000_u8)fats;
  mounted.id = (sf2000_u16)(serial ^ volume_base ^
                            ((sf2000_u32)fs_type << 8) ^ sectors_per_cluster);
  if (mounted.id == 0u)
    mounted.id = 1u;
  mounted.n_rootdir = (sf2000_u16)(fs_type == 2u ? root_entries : 0u);
  mounted.csize = (sf2000_u16)sectors_per_cluster;
  mounted.n_fatent = cluster_count + 2u;
  mounted.fsize = fat_size;
  mounted.volbase = volume_base;
  mounted.fatbase = volume_base + reserved;
  /* The manual resolver uses dirbase as a fixed root-directory sector for
   * FAT16, but as the root cluster number for FAT32, matching the stock
   * FatFs object (where FAT32 dirbase is normally 2). */
  mounted.dirbase = fs_type == 2u ?
    mounted.fatbase + fats * fat_size : root_cluster;
  mounted.database = database;
  mounted.winsect = 0xffffffffu;

  identity_changed = !g_storage_fs_snapshot_valid ||
    memcmp(&g_storage_fs_snapshot, &mounted, sizeof(mounted)) != 0;
  if (identity_changed)
    sf2000_storage_cache_reset();
  memcpy(&g_storage_fs_snapshot, &mounted, sizeof(mounted));
  g_storage_fs_snapshot_valid = 1u;
  sf2000_retained_mark("nuttx-native-bpb",
                       SF2000_RETAINED_KIND_BOOT,
                       (sf2000_u32)fs_type | ((sf2000_u32)bytes_per_sector << 8) |
                       ((sf2000_u32)sectors_per_cluster << 24));
  sf2000_retained_mark("nuttx-native-volbase",
                       SF2000_RETAINED_KIND_BOOT, volume_base);
  sf2000_retained_mark("nuttx-native-total",
                       SF2000_RETAINED_KIND_BOOT, volume_total);
  sf2000_retained_mark("nuttx-native-fatsz",
                       SF2000_RETAINED_KIND_BOOT, fat_size);
  sf2000_retained_mark("nuttx-native-database",
                       SF2000_RETAINED_KIND_BOOT, database);
  sf2000_retained_mark("nuttx-native-nent",
                       SF2000_RETAINED_KIND_BOOT, mounted.n_fatent);
  sf2000_retained_mark("nuttx-storage-native-mount",
                       SF2000_RETAINED_KIND_BOOT,
                       mounted.fs_type | ((sf2000_u32)partition_type << 8));
  sf2000_retained_mark("nuttx-storage-backend",
                       SF2000_RETAINED_KIND_BOOT, 1u);
  g_storage_mount_elapsed_ms +=
    (SF2000_REG32(SF2000_TIMER5) - mount_start) / 1000u;
  *snapshot = &g_storage_fs_snapshot;
  return 0;

fail:
  g_storage_mount_elapsed_ms +=
    (SF2000_REG32(SF2000_TIMER5) - mount_start) / 1000u;
  g_storage_native_mount_failure = failure;
  g_storage_fs_snapshot_valid = 0u;
  sf2000_storage_cache_reset();
  sf2000_retained_mark("nuttx-native-mount-stage",
                       SF2000_RETAINED_KIND_BOOT, failure);
  sf2000_retained_mark("nuttx-native-mount-fail",
                       SF2000_RETAINED_KIND_BOOT,
                       (failure << 24) | (volume_base & 0x00ffffffu));
  return -1;
}

uint32_t sf2000_storage_mount_ms(void)
{
  return g_storage_mount_elapsed_ms;
}

#endif

#ifdef SF2000_NUTTX_STORAGE_COMPARE

static void sf2000_storage_compare_sector(sf2000_u32 sector,
                                           const sf2000_u8 *native)
{
  int stock_result;

  if (g_storage_compare_count >= 8u || native == NULL)
    return;
  sf2000_retained_mark("nuttx-storage-compare-begin",
                       SF2000_RETAINED_KIND_BOOT, sector);
  sf2000_watchdog_storage_begin(sector);
  stock_result = sf2000_stock_disk_read(0u, g_storage_compare_sector,
                                        sector, 1u);
  sf2000_watchdog_storage_end(sector, stock_result);
  sf2000_retained_mark("nuttx-storage-stock-result",
                       SF2000_RETAINED_KIND_BOOT,
                       (sf2000_u32)stock_result);
  if (stock_result == 0)
    {
      sf2000_u32 native_word = sf2000_storage_le32(native);
      sf2000_u32 stock_word = sf2000_storage_le32(g_storage_compare_sector);

      sf2000_retained_mark("nuttx-storage-native-word",
                           SF2000_RETAINED_KIND_BOOT, native_word);
      sf2000_retained_mark("nuttx-storage-stock-word",
                           SF2000_RETAINED_KIND_BOOT, stock_word);
      sf2000_retained_mark("nuttx-storage-compare",
                           SF2000_RETAINED_KIND_BOOT,
                           memcmp(native, g_storage_compare_sector,
                                  SF2000_STORAGE_SECTOR) == 0 ? 1u : 2u);
    }
  else
    {
      sf2000_retained_mark("nuttx-storage-compare",
                           SF2000_RETAINED_KIND_BOOT, 0u);
    }
  g_storage_compare_count++;
  sf2000_retained_mark("nuttx-storage-compare-count",
                       SF2000_RETAINED_KIND_BOOT, g_storage_compare_count);
}

#endif

static int sf2000_storage_snapshot_fs(
  const struct sf2000_fatfs **snapshot)
{
#ifdef SF2000_NUTTX_STORAGE_NATIVE
  int result = sf2000_storage_native_mount(snapshot);

  /* Run 229 exposed a controller state in which CMD17 and DMA both reported
   * completion while LBA0's destination retained unrelated old bytes.  An
   * invalid boot sector after a successful read (mount stage 2) is the only
   * generic evidence available to a filesystem-independent loader.  Restart
   * host and card identification once, then parse a newly sourced sector.
   * Do not weaken BPB validation or retry later structural failures. */
  if (result != 0 && g_storage_native_mount_failure == 2u)
    {
      sf2000_retained_mark("nuttx-native-mount-retry",
                           SF2000_RETAINED_KIND_BOOT,
                           g_storage_native_mount_failure);
      sf2000_storage_cache_reset();
      if (sf2000_sdio_reinitialize() == 0)
        result = sf2000_storage_native_mount(snapshot);
      sf2000_retained_mark("nuttx-native-mount-retry-result",
                           SF2000_RETAINED_KIND_BOOT,
                           result == 0 ? 0u : g_storage_native_mount_failure);
    }
  return result;
#else
  const struct sf2000_fatfs *vendor =
    (const struct sf2000_fatfs *)(uintptr_t)SF2000_VENDOR_FATFS_ADDR;
  int identity_changed;
  sf2000_u32 invalid = 0u;

  if (snapshot == NULL)
    {
      invalid = 1u;
    }
  else if (vendor->fs_type < 2u || vendor->fs_type > 3u)
    {
      invalid = 2u;
    }
  else if (vendor->csize == 0u)
    {
      invalid = 3u;
    }
  else if (vendor->n_fatent < 3u)
    {
      invalid = 4u;
    }
  else if (vendor->database == 0u || vendor->fatbase == 0u)
    {
      invalid = 5u;
    }
  if (invalid != 0u)
    {
      g_storage_fs_snapshot_valid = 0u;
      sf2000_storage_cache_reset();
      sf2000_retained_mark("nuttx-storage-legacy-invalid",
                           SF2000_RETAINED_KIND_BOOT, invalid);
      return -1;
    }

  identity_changed = !g_storage_fs_snapshot_valid ||
    g_storage_fs_snapshot.fs_type != vendor->fs_type ||
    g_storage_fs_snapshot.pdrv != vendor->pdrv ||
    g_storage_fs_snapshot.id != vendor->id ||
    g_storage_fs_snapshot.csize != vendor->csize ||
    g_storage_fs_snapshot.n_fatent != vendor->n_fatent ||
    g_storage_fs_snapshot.volbase != vendor->volbase ||
    g_storage_fs_snapshot.fatbase != vendor->fatbase ||
    g_storage_fs_snapshot.dirbase != vendor->dirbase ||
    g_storage_fs_snapshot.database != vendor->database;
  if (identity_changed)
    {
      sf2000_storage_cache_reset();
    }

  memcpy(&g_storage_fs_snapshot, vendor, sizeof(g_storage_fs_snapshot));
  g_storage_fs_snapshot.lfnbuf = NULL;
  g_storage_fs_snapshot.dirbuf = NULL;
  g_storage_fs_snapshot.winsect = 0xffffffffu;
  memset(g_storage_fs_snapshot.win, 0, sizeof(g_storage_fs_snapshot.win));
  g_storage_fs_snapshot_valid = 1u;
  *snapshot = &g_storage_fs_snapshot;
  sf2000_retained_mark("nuttx-storage-fatfs-snapshot",
                       SF2000_RETAINED_KIND_BOOT,
                       (sf2000_u32)(uintptr_t)&g_storage_fs_snapshot);
  sf2000_retained_mark("nuttx-storage-backend",
                       SF2000_RETAINED_KIND_BOOT, 0u);
  return 0;
#endif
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
      /* The controller recovery path may have changed the card/volume view.
       * Never let a subsequent directory traversal reuse sectors fetched
       * before the failed transaction. */
      sf2000_storage_cache_reset();
      return result;
    }

#ifdef SF2000_NUTTX_STORAGE_COMPARE
  sf2000_storage_compare_sector(sector, g_storage_cache_data[slot_index]);
#endif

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
  sf2000_u32 entry_bytes;
  sf2000_u32 value = 0u;
  sf2000_u32 alternate_sector;
  int primary_result;
  int alternate_result;
  int primary_eoc = 0;
  int fresh_result;
  int fresh_eoc;

  /* Return codes are intentionally kept non-zero for the existing callers,
   * but retain their class in the journal: 1 is an ordinary FAT end marker,
   * -1 is an invalid entry, -2 is an unrepresentable entry boundary, and -3
   * is a sector transaction failure. */

  if (cluster < 2u || cluster >= fs->n_fatent || fs->fs_type < 2u ||
      fs->fs_type > 3u)
    {
      sf2000_retained_mark("nuttx-fat-invalid",
                           SF2000_RETAINED_KIND_BOOT, cluster);
      sf2000_retained_mark("nuttx-fat-nent",
                           SF2000_RETAINED_KIND_BOOT, fs->n_fatent);
      sf2000_retained_mark("nuttx-fat-next-error",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      return -1;
    }
  entry_bytes = fs->fs_type == 3u ? 4u : 2u;
  offset = cluster * entry_bytes;
  sector = fs->fatbase + offset / SF2000_STORAGE_SECTOR;
  entry_offset = offset % SF2000_STORAGE_SECTOR;

  /* FAT32 entries are naturally aligned and cannot straddle a 512-byte
   * sector.  FAT16 entries can straddle at offset 511; handle that legal
   * layout instead of rejecting an otherwise valid card. */
  if (entry_offset + entry_bytes <= SF2000_STORAGE_SECTOR)
    {
      primary_result = sf2000_storage_read_sector(fs, sector, fat_sector);
      if (primary_result == 0)
        {
          value = fs->fs_type == 3u ?
            sf2000_storage_le32(fat_sector + entry_offset) & 0x0fffffffu :
            sf2000_storage_le16(fat_sector + entry_offset);
        }
    }
  else if (entry_bytes == 2u && entry_offset == SF2000_STORAGE_SECTOR - 1u)
    {
      primary_result = sf2000_storage_read_sector(fs, sector, fat_sector);
      if (primary_result == 0)
        {
          primary_result = sf2000_storage_read_sector(
            fs, sector + 1u, g_storage_fat_retry_sector);
          if (primary_result == 0)
            {
              value = (sf2000_u32)fat_sector[SF2000_STORAGE_SECTOR - 1u] |
                ((sf2000_u32)g_storage_fat_retry_sector[0] << 8);
            }
        }
    }
  else
    {
      primary_result = -2;
    }

  if (primary_result == 0)
    {
      sf2000_retained_mark("nuttx-fat-cluster",
                           SF2000_RETAINED_KIND_BOOT, cluster);
      sf2000_retained_mark("nuttx-fat-sector",
                           SF2000_RETAINED_KIND_BOOT, sector);
      sf2000_retained_mark("nuttx-fat-raw",
                           SF2000_RETAINED_KIND_BOOT, value);
    }

  if (primary_result == 0 &&
      value >= (fs->fs_type == 3u ? 0x0ffffff8u : 0xfff8u))
    {
      /* An EOC before the file-size-derived cluster count is complete is a
       * short chain, but check the mirrored FAT first: a transient read of
       * an all-ones word must not turn a valid image into a false failure. */
      primary_eoc = 1;
      sf2000_retained_mark("nuttx-fat-primary-eoc",
                           SF2000_RETAINED_KIND_BOOT, value);
    }

  if (primary_result == 0 && !primary_eoc && value >= 2u &&
      value < fs->n_fatent)
    {
      *next = value;
      return 0;
    }

  /* A single bad FAT sector must not make every bootable image look
   * unreadable.  Read the corresponding sector from the second FAT copy
   * whenever the first read failed or decoded to an impossible cluster.
   * This also catches a transient DMA/cache corruption that QEMU's ideal
   * memory model cannot expose. */
  alternate_sector = sector;
  if (fs->n_fats > 1u && fs->fsize != 0u &&
      alternate_sector <= 0xffffffffu - fs->fsize)
    {
      alternate_sector += fs->fsize;
      alternate_result = sf2000_storage_read_sector(
        fs, alternate_sector, g_storage_fat_retry_sector);
      if (alternate_result == 0 && entry_offset + entry_bytes >
          SF2000_STORAGE_SECTOR && entry_bytes == 2u &&
          entry_offset == SF2000_STORAGE_SECTOR - 1u)
        {
          /* Reuse the caller's primary buffer for the following sector; the
           * alternate current sector remains in g_storage_fat_retry_sector. */
          alternate_result = sf2000_storage_read_sector(
            fs, alternate_sector + 1u, fat_sector);
          if (alternate_result == 0)
            {
              value =
                (sf2000_u32)g_storage_fat_retry_sector[
                  SF2000_STORAGE_SECTOR - 1u] |
                ((sf2000_u32)fat_sector[0] << 8);
            }
        }
      else if (alternate_result == 0 && entry_offset + entry_bytes <=
               SF2000_STORAGE_SECTOR)
        {
          value = fs->fs_type == 3u ?
            sf2000_storage_le32(g_storage_fat_retry_sector + entry_offset) &
              0x0fffffffu :
            sf2000_storage_le16(g_storage_fat_retry_sector + entry_offset);
        }
      if (alternate_result == 0)
        {
          sf2000_retained_mark("nuttx-fat-alt-raw",
                               SF2000_RETAINED_KIND_BOOT, value);
          if (value >= (fs->fs_type == 3u ? 0x0ffffff8u : 0xfff8u))
            return 1;
          if (value >= 2u && value < fs->n_fatent)
            {
              *next = value;
              sf2000_retained_mark("nuttx-fat-alt-used",
                                   SF2000_RETAINED_KIND_BOOT,
                                   alternate_sector);
              return 0;
            }
        }
      sf2000_retained_mark("nuttx-fat-alt-read",
                           SF2000_RETAINED_KIND_BOOT,
                           alternate_result == 0 ? value : alternate_sector);
    }

  /* A controller/card transient can leave an impossible FAT value in both
   * the primary and mirrored reads.  Discard every cached sector and make
   * one fresh source-owned transaction before declaring the chain broken.
   * Normal traversal remains one read; a genuinely corrupt card still fails
   * promptly, while a stale DMA line cannot poison this sector until reboot. */
  if (primary_result != -2)
    {
      sf2000_storage_cache_reset();
      sf2000_retained_mark("nuttx-fat-fresh-retry",
                           SF2000_RETAINED_KIND_BOOT, cluster);
      sf2000_retained_mark("nuttx-fat-fresh-sector",
                           SF2000_RETAINED_KIND_BOOT, sector);
      primary_eoc = 0;
      fresh_result = -2;
      fresh_eoc = 0;

      if (entry_offset + entry_bytes <= SF2000_STORAGE_SECTOR)
        {
          fresh_result = sf2000_storage_read_sector(fs, sector, fat_sector);
          if (fresh_result == 0)
            {
              value = fs->fs_type == 3u ?
                sf2000_storage_le32(fat_sector + entry_offset) &
                  0x0fffffffu :
                sf2000_storage_le16(fat_sector + entry_offset);
            }
        }
      else if (entry_bytes == 2u &&
               entry_offset == SF2000_STORAGE_SECTOR - 1u)
        {
          fresh_result = sf2000_storage_read_sector(
            fs, sector, fat_sector);
          if (fresh_result == 0)
            {
              fresh_result = sf2000_storage_read_sector(
                fs, sector + 1u, g_storage_fat_retry_sector);
              if (fresh_result == 0)
                {
                  value = (sf2000_u32)
                    fat_sector[SF2000_STORAGE_SECTOR - 1u] |
                    ((sf2000_u32)g_storage_fat_retry_sector[0] << 8);
                }
            }
        }

      if (fresh_result == 0)
        {
          sf2000_retained_mark("nuttx-fat-fresh-primary",
                               SF2000_RETAINED_KIND_BOOT, value);
          if (value >= (fs->fs_type == 3u ? 0x0ffffff8u : 0xfff8u))
            {
              fresh_eoc = 1;
              sf2000_retained_mark("nuttx-fat-fresh-eoc",
                                   SF2000_RETAINED_KIND_BOOT, value);
            }
          else if (value >= 2u && value < fs->n_fatent)
            {
              *next = value;
              sf2000_retained_mark("nuttx-fat-fresh-used",
                                   SF2000_RETAINED_KIND_BOOT, value);
              return 0;
            }
        }
      else
        {
          sf2000_retained_mark("nuttx-fat-fresh-primary",
                               SF2000_RETAINED_KIND_BOOT, 0xffffffffu);
        }

      if (fresh_eoc != 0)
        {
          sf2000_retained_mark("nuttx-fat-fresh-eoc-used",
                               SF2000_RETAINED_KIND_BOOT, value);
          return 1;
        }
      sf2000_retained_mark("nuttx-fat-fresh-invalid",
                           SF2000_RETAINED_KIND_BOOT,
                           fresh_result == 0 ? value : 0xffffffffu);
      primary_result = fresh_result;
    }

  if (primary_eoc)
    {
      sf2000_retained_mark("nuttx-fat-next-cluster",
                           SF2000_RETAINED_KIND_BOOT, cluster);
      sf2000_retained_mark("nuttx-fat-next-sector",
                           SF2000_RETAINED_KIND_BOOT, sector);
      sf2000_retained_mark("nuttx-fat-next-offset",
                           SF2000_RETAINED_KIND_BOOT, entry_offset);
      sf2000_retained_mark("nuttx-fat-next-raw",
                           SF2000_RETAINED_KIND_BOOT, value);
      sf2000_retained_mark("nuttx-fat-next-error",
                           SF2000_RETAINED_KIND_BOOT, 5u);
      return 1;
    }

  sf2000_retained_mark("nuttx-fat-next-cluster",
                       SF2000_RETAINED_KIND_BOOT, cluster);
  sf2000_retained_mark("nuttx-fat-next-sector",
                       SF2000_RETAINED_KIND_BOOT, sector);
  sf2000_retained_mark("nuttx-fat-next-offset",
                       SF2000_RETAINED_KIND_BOOT, entry_offset);
  sf2000_retained_mark("nuttx-fat-next-raw",
                       SF2000_RETAINED_KIND_BOOT,
                       primary_result == 0 ? value : 0xffffffffu);
  sf2000_retained_mark("nuttx-fat-next-error",
                       SF2000_RETAINED_KIND_BOOT,
                       primary_result != 0 && primary_result != -2 ? 3u :
                       primary_result == -2 ? 2u : 4u);
  if (primary_result != 0)
    {
      sf2000_retained_mark("nuttx-fat-read-fail",
                           SF2000_RETAINED_KIND_BOOT, sector);
    }
  else
    {
      sf2000_retained_mark("nuttx-fat-invalid-raw",
                           SF2000_RETAINED_KIND_BOOT, value);
      sf2000_retained_mark("nuttx-fat-nent",
                           SF2000_RETAINED_KIND_BOOT, fs->n_fatent);
    }
  return primary_result == -2 ? -2 : primary_result == 0 ? -1 : -3;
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
                       sf2000_storage_path_hash(source));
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
                           (sf2000_storage_path_hash(component) & 0x00ffffffu));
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
  if (result != 0)
    {
      sf2000_storage_cache_reset();
    }
  return result;
}

#endif

static int sf2000_storage_read_file_manual(const char *path,
                                            void *destination,
                                            size_t capacity, size_t *size,
                                            int prefix)
{
#ifdef SF2000_NUTTX_QEMU
  (void)path;
  (void)destination;
  (void)capacity;
  (void)prefix;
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
      sf2000_retained_mark("nuttx-storage-manual-error-stage",
                           SF2000_RETAINED_KIND_BOOT, 1u);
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
                       sf2000_storage_path_hash(fat_path));
  sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_STORAGE_START,
                              sf2000_storage_path_hash(fat_path),
                              (sf2000_u32)strlen(fat_path));
  sf2000_retained_mark("nuttx-storage-fatfs",
                       SF2000_RETAINED_KIND_BOOT, SF2000_VENDOR_FATFS_ADDR);
  if (sf2000_storage_snapshot_fs(&fs) != 0)
    {
      sf2000_retained_mark("nuttx-storage-fatfs-invalid",
                           SF2000_RETAINED_KIND_BOOT, 0u);
      sf2000_retained_mark("nuttx-storage-manual-error-stage",
                           SF2000_RETAINED_KIND_BOOT, 2u);
      sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                  0u, 2u);
      return -1;
    }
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
  sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_MOUNT,
                              ((sf2000_u32)fs->fs_type << 24) | fs->pdrv,
                              ((sf2000_u32)fs->id << 16) | fs->csize);
  result = sf2000_storage_resolve_file(fs, fat_path, &cluster, &file_size,
                                       &attribute, NULL, NULL);
  sf2000_retained_mark("nuttx-storage-manual-entry",
                       SF2000_RETAINED_KIND_BOOT,
                       (cluster & 0x00ffffffu) |
                       ((sf2000_u32)attribute << 24));
  sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_RESOLVE,
                              cluster, (sf2000_u32)result);
  if (result != 0 || (attribute & SF2000_FAT_ATTR_DIRECTORY) != 0u)
    {
      sf2000_retained_mark("nuttx-storage-open",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      sf2000_retained_mark("nuttx-storage-manual-error-stage",
                           SF2000_RETAINED_KIND_BOOT, 3u);
      sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                  cluster, 3u);
      return -1;
    }
  sf2000_retained_mark("nuttx-storage-manual-size",
                       SF2000_RETAINED_KIND_BOOT, file_size);
  sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_SIZE,
                              file_size, cluster);
  /* Record the resolved cluster and the first data sector into the fixed
   * handoff diagnostic block so a wrapped journal cannot hide them.  The
   * physical logs show linux.asd resolves with the right size but the staged
   * bytes belong to a different file, so the resolved cluster chain must be
   * compared against the sectors actually read. */
  {
    volatile uint32_t *diag = (volatile uint32_t *)0xa6820000u;
    sf2000_u32 first_sector = fs->database +
      (cluster - 2u) * fs->csize;

    diag[0x1b0u / sizeof(uint32_t)] = cluster;
    diag[0x1b4u / sizeof(uint32_t)] = first_sector;
    diag[0x1b8u / sizeof(uint32_t)] = fs->database;
    diag[0x1bcu / sizeof(uint32_t)] = fs->csize;
  }
  if ((size_t)file_size > capacity)
    {
      if (prefix)
        {
          /* Probe reads: deliver only the first `capacity` bytes.  The
           * cluster loop below stops when remaining reaches zero, so
           * clamping file_size here reads exactly the prefix and reports
           * it in *size without staging the whole file. */
          file_size = (sf2000_u32)capacity;
        }
      else
        {
          sf2000_retained_mark("nuttx-storage-too-large",
                               SF2000_RETAINED_KIND_BOOT, file_size);
          sf2000_retained_mark("nuttx-storage-manual-error-stage",
                               SF2000_RETAINED_KIND_BOOT, 4u);
          sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                      file_size, 4u);
          return -1;
        }
    }
  if (file_size == 0u)
    {
      sf2000_retained_mark("nuttx-storage-manual-ok",
                           SF2000_RETAINED_KIND_BOOT, 0u);
      sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_READ_OK,
                                  0u, 0u);
      return 0;
    }
  if (cluster < 2u || cluster >= fs->n_fatent || fs->csize == 0u)
    {
      sf2000_retained_mark("nuttx-storage-manual-chain",
                           SF2000_RETAINED_KIND_BOOT, cluster);
      sf2000_retained_mark("nuttx-storage-manual-error-stage",
                           SF2000_RETAINED_KIND_BOOT, 5u);
      sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                  cluster, 5u);
      return -1;
    }

  bytes_per_cluster = (sf2000_u32)fs->csize * SF2000_STORAGE_SECTOR;
  if (bytes_per_cluster == 0u)
    {
      sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                  0u, 6u);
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
          sf2000_retained_mark("nuttx-storage-manual-error-stage",
                               SF2000_RETAINED_KIND_BOOT, 5u);
          sf2000_retained_mark("nuttx-storage-manual-error-detail",
                               SF2000_RETAINED_KIND_BOOT, cluster);
          sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                      cluster, 5u);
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

          sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_READ_BEGIN,
                                      sector > 0xffffffffu ? 0xffffffffu :
                                      (sf2000_u32)sector,
                                      (sector_count << 24) | bytes);

          if (sector > 0xffffffffu ||
              sf2000_storage_read_file_sectors(fs, (sf2000_u32)sector,
                                               sector_count) != 0)
            {
              sf2000_retained_mark("nuttx-storage-manual-read",
                                   SF2000_RETAINED_KIND_BOOT,
                                   (sf2000_u32)sector);
              sf2000_retained_mark("nuttx-storage-manual-error-stage",
                                   SF2000_RETAINED_KIND_BOOT, 6u);
              sf2000_retained_mark("nuttx-storage-manual-error-detail",
                                   SF2000_RETAINED_KIND_BOOT,
                                   (sf2000_u32)sector);
              sf2000_retained_image_event(
                SF2000_RETAINED_IMAGE_PHASE_READ_FAIL,
                sector > 0xffffffffu ? 0xffffffffu : (sf2000_u32)sector,
                7u);
              return -1;
            }
          if (bytes > remaining)
            {
              bytes = remaining;
            }
          /* Record the DMA'd file-buffer words on the first chunk so the
           * next log shows whether the SD read returned the true file bytes
           * or a different file's content. */
          if (total == 0u && bytes >= 16u)
            {
              volatile uint32_t *diag = (volatile uint32_t *)0xa6820000u;
              const sf2000_u8 *buf = sf2000_storage_file_buffer;

              diag[0x1c0u / sizeof(uint32_t)] =
                sf2000_storage_le32(buf);
              diag[0x1c4u / sizeof(uint32_t)] =
                sf2000_storage_le32(buf + 4u);
              diag[0x1c8u / sizeof(uint32_t)] =
                sf2000_storage_le32(buf + 8u);
              diag[0x1ccu / sizeof(uint32_t)] =
                sf2000_storage_le32(buf + 12u);
            }
          /* Write the staged bytes through the uncached KSEG1 alias.  The
           * physical HC15xx does not reliably write back dirty KSEG0 lines to
           * RAM (up_flush_dcache is a no-op without CONFIG_ARCH_DCACHE), so a
           * cached write leaves the file only in the D-cache; the handoff and
           * the incoming image then read stale or zero RAM.  An uncached
           * write reaches RAM directly and is what the fastboot chain relies
           * on for the staged file. */
          memcpy((sf2000_u8 *)((uintptr_t)destination + 0x20000000u) + total,
                 sf2000_storage_file_buffer, bytes);
          sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_READ_DONE,
                                      (sf2000_u32)sector, bytes);
          total += bytes;
          remaining -= bytes;
          sector_offset += sector_count;
          sectors_remaining -= sector_count;
        }
      if (remaining == 0u)
        {
          break;
        }
      /* Keep the final chain position durable.  The old first-32-only trace
       * was invariably evicted by a large ASD read, leaving only the vague
       * "Image read failed" message after a power-cycle. */
      sf2000_retained_mark("nuttx-storage-manual-index",
                           SF2000_RETAINED_KIND_BOOT, cluster_index);
      sf2000_retained_mark("nuttx-storage-manual-cluster",
                           SF2000_RETAINED_KIND_BOOT, cluster);
      sf2000_retained_mark("nuttx-storage-manual-remaining",
                           SF2000_RETAINED_KIND_BOOT, remaining);
      sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_FAT_NEXT,
                                  cluster, remaining);
      result = sf2000_storage_fat_next(fs, cluster, &cluster, fat_sector);
      if (result != 0)
        {
          sf2000_retained_mark("nuttx-storage-manual-cluster",
                               SF2000_RETAINED_KIND_BOOT, cluster);
          sf2000_retained_mark("nuttx-storage-manual-next",
                               SF2000_RETAINED_KIND_BOOT,
                               (sf2000_u32)result);
          sf2000_retained_mark("nuttx-storage-manual-error-stage",
                               SF2000_RETAINED_KIND_BOOT,
                               result == 1 ? 8u : 7u);
          sf2000_retained_mark("nuttx-storage-manual-error-detail",
                               SF2000_RETAINED_KIND_BOOT, cluster);
          sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                      cluster, (sf2000_u32)result);
          return -1;
        }
    }
  if (remaining != 0u)
    {
      sf2000_retained_mark("nuttx-storage-manual-short",
                           SF2000_RETAINED_KIND_BOOT, remaining);
      sf2000_retained_mark("nuttx-storage-manual-error-stage",
                           SF2000_RETAINED_KIND_BOOT, 8u);
      sf2000_retained_mark("nuttx-storage-manual-error-detail",
                           SF2000_RETAINED_KIND_BOOT, remaining);
      sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                  remaining, 8u);
      return -1;
    }
  if (size != NULL)
    {
      *size = total;
    }
  sf2000_retained_mark("nuttx-storage-manual-ok",
                       SF2000_RETAINED_KIND_BOOT, (uint32_t)total);
  sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_READ_OK,
                              (sf2000_u32)total, 0u);
  return 0;
#endif
}

int sf2000_storage_read_file(const char *path, void *destination,
                             size_t capacity, size_t *size)
{
  return sf2000_storage_read_file_manual(path, destination, capacity, size,
                                         0);
}

int sf2000_storage_read_prefix(const char *path, void *destination,
                               size_t capacity, size_t *size)
{
  return sf2000_storage_read_file_manual(path, destination, capacity, size,
                                         1);
}

#ifdef SF2000_NUTTX_STORAGE_NATIVE
static sf2000_u8 g_storage_write_sector[SF2000_STORAGE_SECTOR]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));
static sf2000_u8 g_storage_write_dir_sector[SF2000_STORAGE_SECTOR]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));
#endif

/* Rewrite an existing regular file in place through the native SDIO write
 * path.  Only same-or-smaller content is supported: growing the cluster
 * chain would require FAT allocation, which the bootloader deliberately
 * never performs (an interrupted allocation can corrupt the card).  boot.cfg
 * is a few hundred bytes on the shipping FAT32 cards (8KB clusters), so the
 * original chain always covers the rewritten file; -2 is returned when it
 * would not.  The data sectors are written first and the directory-entry
 * size field last, so a power loss mid-write leaves the old size (and a
 * partially rewritten file) rather than a corrupt filesystem: no FAT entry
 * and no cluster chain is ever modified, which is what keeps this path safe
 * to run on a card with unsaved game state. */
int sf2000_storage_write_file(const char *path, const void *data, size_t size)
{
#if defined(SF2000_NUTTX_QEMU) || !defined(SF2000_NUTTX_STORAGE_NATIVE)
  /* QEMU storage builds compile out the manual FAT parser, and the legacy
   * backend has no proven byte-control write sequence; both fail closed. */
  (void)path;
  (void)data;
  (void)size;
  return -1;
#else
  const char *fat_path;
  const struct sf2000_fatfs *fs;
  sf2000_u32 cluster = 0u;
  sf2000_u32 file_size = 0u;
  sf2000_u8 attribute = 0u;
  sf2000_u32 entry_sector = 0u;
  sf2000_u32 entry_offset = 0u;
  sf2000_u32 bytes_per_cluster;
  sf2000_u32 existing_clusters;
  sf2000_u32 needed_clusters;
  sf2000_u32 cluster_index = 0u;
  size_t written = 0u;
  int result;

  if (path == NULL || data == NULL)
    return -1;
  fat_path = sf2000_storage_fat_path(path);
  if (fat_path[0] == '\0')
    return -1;
  sf2000_mark_path("wr", path);
  if (sf2000_storage_snapshot_fs(&fs) != 0)
    {
      sf2000_retained_mark("nuttx-storage-write-mount",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      return -1;
    }
  if (sf2000_storage_resolve_file(fs, fat_path, &cluster, &file_size,
                                  &attribute, &entry_sector,
                                  &entry_offset) != 0 ||
      entry_sector == 0u)
    {
      sf2000_retained_mark("nuttx-storage-write-missing",
                           SF2000_RETAINED_KIND_BOOT,
                           sf2000_storage_path_hash(fat_path));
      return -3;
    }
  if ((attribute & SF2000_FAT_ATTR_DIRECTORY) != 0u)
    {
      sf2000_retained_mark("nuttx-storage-write-open",
                           SF2000_RETAINED_KIND_BOOT,
                           cluster | ((sf2000_u32)attribute << 24));
      return -1;
    }
  bytes_per_cluster = (sf2000_u32)fs->csize * SF2000_STORAGE_SECTOR;
  existing_clusters = bytes_per_cluster == 0u ? 0u :
    (file_size + bytes_per_cluster - 1u) / bytes_per_cluster;
  needed_clusters = bytes_per_cluster == 0u ? 0u :
    ((sf2000_u32)size + bytes_per_cluster - 1u) / bytes_per_cluster;
  if (needed_clusters > existing_clusters)
    {
      sf2000_retained_mark("nuttx-storage-write-grow",
                           SF2000_RETAINED_KIND_BOOT,
                           (existing_clusters << 16) | needed_clusters);
      return -2;
    }
  sf2000_retained_mark("nuttx-storage-write-begin",
                       SF2000_RETAINED_KIND_BOOT,
                       (entry_sector & 0x00ffffffu) |
                       (entry_offset << 24));
  /* Build each sector through the uncached KSEG1 alias so the DMA engine
   * reads freshly built bytes from RAM even though up_flush_dcache is a
   * no-op on this target.  The final sector is zero-padded so stale bytes
   * beyond the new EOF cannot confuse a prefix probe. */
  while (written < size)
    {
      sf2000_u32 sector_offset;

      if (cluster < 2u || cluster >= fs->n_fatent)
        {
          sf2000_retained_mark("nuttx-storage-write-chain",
                               SF2000_RETAINED_KIND_BOOT, cluster);
          return -1;
        }
      for (sector_offset = 0u;
           sector_offset < fs->csize && written < size; sector_offset++)
        {
          sf2000_u64 sector = (sf2000_u64)fs->database +
            (sf2000_u64)(cluster - 2u) * fs->csize + sector_offset;
          size_t chunk = size - written;
          sf2000_u8 *alias =
            (sf2000_u8 *)((uintptr_t)g_storage_write_sector +
                          0x20000000u);

          if (chunk > SF2000_STORAGE_SECTOR)
            chunk = SF2000_STORAGE_SECTOR;
          memset(alias, 0, SF2000_STORAGE_SECTOR);
          memcpy(alias, (const sf2000_u8 *)data + written, chunk);
          if (sector > 0xffffffffu)
            return -1;
          sf2000_retained_mark("nuttx-storage-write-sector",
                               SF2000_RETAINED_KIND_BOOT,
                               ((sf2000_u32)sector & 0x00ffffffu) |
                               (cluster_index << 24));
          sf2000_watchdog_storage_begin((sf2000_u32)sector);
          result = sf2000_sdio_write(fs->pdrv, g_storage_write_sector,
                                     (sf2000_u32)sector, 1u);
          sf2000_watchdog_storage_end((sf2000_u32)sector, result);
          if (result != 0)
            {
              sf2000_retained_mark("nuttx-storage-write-fail",
                                   SF2000_RETAINED_KIND_BOOT,
                                   (sf2000_u32)sector);
              sf2000_storage_cache_reset();
              return result;
            }
          /* Read the sector back and compare against the payload: a
           * controller that raises DONE without programming the card must
           * not silently persist a bad boot.cfg.  The freshly DMA'd bytes
           * land in g_storage_write_dir_sector (its cached lines are
           * invalidated by the read path); the expected bytes are compared
           * against the caller's payload and the zero padding directly, so
           * no aliased re-read of the write buffer is needed. */
          sf2000_watchdog_storage_begin((sf2000_u32)sector);
          result = sf2000_sdio_read(fs->pdrv, g_storage_write_dir_sector,
                                    (sf2000_u32)sector, 1u);
          sf2000_watchdog_storage_end((sf2000_u32)sector, result);
          if (result == 0 &&
              memcmp(g_storage_write_dir_sector,
                     (const sf2000_u8 *)data + written, chunk) == 0)
            {
              size_t pad;

              /* The padding bytes were zeroed through the uncached alias;
               * compare the read-back tail against zero directly so no
               * aliased cached re-read of the write buffer is needed. */
              for (pad = chunk; pad < SF2000_STORAGE_SECTOR; pad++)
                {
                  if (g_storage_write_dir_sector[pad] != 0u)
                    {
                      result = -4;
                      break;
                    }
                }
            }
          else if (result == 0)
            {
              result = -4;
            }
          if (result != 0)
            {
              sf2000_retained_mark("nuttx-storage-write-verify",
                                   SF2000_RETAINED_KIND_BOOT,
                                   ((sf2000_u32)sector & 0x00ffffffu) |
                                   ((sf2000_u32)result << 24));
              sf2000_storage_cache_reset();
              return -4;
            }
          written += chunk;
          cluster_index++;
        }
      if (written >= size)
        break;
      {
        static sf2000_u8 fat_sector[SF2000_STORAGE_SECTOR]
          __attribute__((aligned(SF2000_STORAGE_SECTOR)));
        sf2000_u32 next;

        result = sf2000_storage_fat_next(fs, cluster, &next, fat_sector);
        if (result != 0)
          {
            sf2000_retained_mark("nuttx-storage-write-fat",
                                 SF2000_RETAINED_KIND_BOOT,
                                 cluster | ((sf2000_u32)result << 24));
            return -1;
          }
        cluster = next;
      }
    }
  /* Update the directory-entry size field only when it changed.  The whole
   * entry sector is re-read and written back through the uncached alias so
   * the DMA engine reads the new size from RAM. */
  if ((sf2000_u32)size != file_size)
    {
      sf2000_u8 *alias =
        (sf2000_u8 *)((uintptr_t)g_storage_write_dir_sector +
                      0x20000000u);
      sf2000_u32 size_word = (sf2000_u32)size;

      if (sf2000_storage_read_sector(fs, entry_sector,
                                     g_storage_write_dir_sector) != 0)
        {
          sf2000_retained_mark("nuttx-storage-write-dir-read",
                               SF2000_RETAINED_KIND_BOOT, entry_sector);
          return -1;
        }
      alias[entry_offset + 28u] = (sf2000_u8)(size_word & 0xffu);
      alias[entry_offset + 29u] = (sf2000_u8)((size_word >> 8) & 0xffu);
      alias[entry_offset + 30u] = (sf2000_u8)((size_word >> 16) & 0xffu);
      alias[entry_offset + 31u] = (sf2000_u8)((size_word >> 24) & 0xffu);
      sf2000_watchdog_storage_begin(entry_sector);
      result = sf2000_sdio_write(fs->pdrv, g_storage_write_dir_sector,
                                 entry_sector, 1u);
      sf2000_watchdog_storage_end(entry_sector, result);
      /* Read the entry sector back and confirm the size field landed; a
       * silent write failure would otherwise leave the old size with the
       * new data, which the config parser could mis-trim. */
      if (result == 0)
        {
          sf2000_watchdog_storage_begin(entry_sector);
          result = sf2000_sdio_read(fs->pdrv, g_storage_write_sector,
                                    entry_sector, 1u);
          sf2000_watchdog_storage_end(entry_sector, result);
          if (result == 0 &&
              (sf2000_storage_le32(g_storage_write_sector +
                                   entry_offset + 28u) != size_word))
            {
              result = -4;
            }
        }
      if (result != 0)
        {
          sf2000_retained_mark("nuttx-storage-write-dir-fail",
                               SF2000_RETAINED_KIND_BOOT,
                               entry_sector | ((sf2000_u32)result << 24));
          sf2000_storage_cache_reset();
          return result == -4 ? -4 : result;
        }
    }
  sf2000_storage_cache_reset();
  sf2000_retained_mark("nuttx-storage-write-ok", SF2000_RETAINED_KIND_BOOT,
                       (sf2000_u32)size);
  return 0;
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
    const struct sf2000_fatfs *fs;
    sf2000_u32 directory;
    int root_directory;
    int result;
#ifdef SF2000_NUTTX_STORAGE_TEST
    sf2000_u32 probe_status = 0u;
    sf2000_u32 write_status = 0u;
    unsigned int stress_passes = 0u;
    unsigned int unique_reads = 0u;
#endif

    sf2000_mark_path("ld", path);

    if (sf2000_storage_snapshot_fs(&fs) != 0)
      {
        sf2000_retained_mark("nuttx-storage-fatfs-invalid",
                             SF2000_RETAINED_KIND_BOOT, 0u);
        sf2000_retained_mark("nuttx-explorer-directory",
                             SF2000_RETAINED_KIND_BOOT, 0u);
        return -1;
      }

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
                             sf2000_storage_path_hash(path));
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
        probe_status = probe_result == 0 ? 1u : 0u;
        if (probe_result == 0)
          {
            static uint8_t probe_data[128];
            size_t probe_size = 0u;
            int file_result = sf2000_storage_read_file(
              "/media/mmcblk0/sf2000/NUTTX.CFG", probe_data,
              sizeof(probe_data), &probe_size);

            if (file_result == 0)
              {
                probe_status |= 2u;
              }

            sf2000_retained_mark("nuttx-storage-probe-cluster",
                                 SF2000_RETAINED_KIND_BOOT,
                                 probe_directory);
            sf2000_retained_mark("nuttx-storage-probe-file",
                                 SF2000_RETAINED_KIND_BOOT,
                                 file_result == 0 ? (uint32_t)probe_size : 0u);
          }

        {
          /* Exercise the FAT entry in the long ASD chain which crosses a
           * metadata-cache line.  QEMU can invalidate the primary and mirror
           * reads once; the bounded fresh retry must then recover the same
           * valid successor.  Keep this behind the storage test flag so the
           * production browser does not perform a synthetic FAT read. */
          static sf2000_u8 fat_probe_sector[SF2000_STORAGE_SECTOR]
            __attribute__((aligned(SF2000_STORAGE_SECTOR)));
          sf2000_u32 fat_probe_cluster = 0x9au;
          sf2000_u32 fat_probe_next = 0u;
          int fat_probe_result = -1;

          if (fat_probe_cluster < fs->n_fatent)
            {
              fat_probe_result = sf2000_storage_fat_next(
                fs, fat_probe_cluster, &fat_probe_next, fat_probe_sector);
            }
          sf2000_retained_mark("nuttx-storage-fresh-fat",
                               SF2000_RETAINED_KIND_BOOT,
                               fat_probe_result == 0 ? fat_probe_next :
                               (sf2000_u32)fat_probe_result);
        }

        {
          static struct sf2000_storage_entry stress_entries[64];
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

        {
          static sf2000_u8 write_probe[128];
          static sf2000_u8 write_original[128];
          size_t original_size = 0u;
          int write_result;

          /* Exercise the native in-place rewrite against the emulated card
           * image: modify sf2000/NUTTX.CFG with a same-length payload, read
           * it back and compare, then restore the original bytes so the
           * smoke's later directory expectations still hold.  QEMU models
           * the memory-to-card DMA engine (0x24/0x2c pair, CMD24), so a
           * success here validates the whole boot.cfg write path that the
           * bootloader uses to persist sorting and the boot order. */
          write_result = sf2000_storage_read_file(
            "/media/mmcblk0/sf2000/NUTTX.CFG", write_original,
            sizeof(write_original), &original_size);
          if (write_result == 0 && original_size >= 4u &&
              original_size <= sizeof(write_original))
            {
              static const char suffix[] = "bootloader-write-test";
              size_t suffix_bytes = sizeof(suffix) - 1u;
              size_t patch_bytes = original_size < suffix_bytes ?
                                   original_size : suffix_bytes;
              size_t write_size = original_size;

              memcpy(write_probe, write_original, original_size);
              memcpy(write_probe, suffix, patch_bytes);
              if (sf2000_storage_write_file(
                    "/media/mmcblk0/sf2000/NUTTX.CFG", write_probe,
                    write_size) == 0)
                {
                  static sf2000_u8 verify[128];
                  size_t verify_size = 0u;

                  if (sf2000_storage_read_file(
                        "/media/mmcblk0/sf2000/NUTTX.CFG", verify,
                        sizeof(verify), &verify_size) == 0 &&
                      verify_size == write_size &&
                      memcmp(verify, write_probe, write_size) == 0)
                    {
                      write_status = 1u;
                    }
                  else
                    {
                      write_status = 2u;
                    }
                }
              else
                {
                  write_status = 3u;
                }
              /* Restore the original payload regardless of the outcome. */
              if (sf2000_storage_write_file(
                    "/media/mmcblk0/sf2000/NUTTX.CFG", write_original,
                    original_size) != 0)
                {
                  write_status |= 0x100u;
                }
            }
          else
            {
              write_status = 4u;
            }
          sf2000_retained_mark("nuttx-storage-test-write",
                               SF2000_RETAINED_KIND_BOOT, write_status);
        }

        /* The detailed markers above are useful during a short run, but the
         * stress pass can wrap the retained journal.  Repeat the essential
         * results after all high-volume reads so QEMU and a quick power-cycle
         * still have a durable summary of the storage contract. */
        sf2000_retained_mark(
          "nuttx-storage-test-mount", SF2000_RETAINED_KIND_BOOT,
          (sf2000_u32)fs->fs_type | ((sf2000_u32)fs->pdrv << 8) |
          ((sf2000_u32)fs->id << 16));
        sf2000_retained_mark("nuttx-storage-test-probe",
                             SF2000_RETAINED_KIND_BOOT, probe_status);
        sf2000_retained_mark("nuttx-storage-test-manual",
                             SF2000_RETAINED_KIND_BOOT,
                             (probe_status & 2u) != 0u ? 1u : 0u);
        /* The stress and sector passes can evict the detailed manual-file
         * markers from the retained ring.  Preserve the two facts asserted
         * by the smoke target in the same durable summary as the aggregate
         * manual result. */
        sf2000_retained_mark("nuttx-storage-manual-open",
                             SF2000_RETAINED_KIND_BOOT,
                             (probe_status & 2u) != 0u ? 1u : 0u);
        sf2000_retained_mark("nuttx-storage-manual-ok",
                             SF2000_RETAINED_KIND_BOOT,
                             (probe_status & 2u) != 0u ? 1u : 0u);
        sf2000_retained_mark("nuttx-storage-test-stress",
                             SF2000_RETAINED_KIND_BOOT, stress_passes);
        sf2000_retained_mark("nuttx-storage-test-unique",
                             SF2000_RETAINED_KIND_BOOT, unique_reads);
#ifdef SF2000_NUTTX_STORAGE_NATIVE
        sf2000_retained_mark("nuttx-storage-backend",
                             SF2000_RETAINED_KIND_BOOT, 1u);
#else
        sf2000_retained_mark("nuttx-storage-backend",
                             SF2000_RETAINED_KIND_BOOT, 0u);
#endif
      }
#endif
#ifdef SF2000_NUTTX_STORAGE_NATIVE
    sf2000_retained_mark("nuttx-storage-backend",
                         SF2000_RETAINED_KIND_BOOT, 1u);
#else
    sf2000_retained_mark("nuttx-storage-backend",
                         SF2000_RETAINED_KIND_BOOT, 0u);
#endif
    sf2000_retained_mark("nuttx-explorer-directory",
                         SF2000_RETAINED_KIND_BOOT,
                         result == 0 ? (uint32_t)*count : 0u);
    return result;
  }
#endif
}
