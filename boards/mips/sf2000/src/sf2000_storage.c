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
/* Multi-sector staging limit for chunked writes (write_file data and mkdir
 * cluster zeroing): one CMD25 transfer plus one read-back covers a whole
 * 32KB FAT cluster, versus ~3.9ms per single-block write+verify sector
 * (run 349: fresh-card mkdir zeroing and the 59KB poweroff log each paid
 * the per-sector cost).  Below the engine's 128-block ceiling on purpose. */
#define SF2000_STORAGE_WRITE_CHUNK_SECTORS 64u
#define SF2000_FAT_ATTR_DIRECTORY 0x10u
#define SF2000_FAT_ATTR_ARCHIVE 0x20u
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
static sf2000_u8 g_storage_native_sector[SF2000_STORAGE_SECTOR]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));
static sf2000_u32 g_storage_native_mount_failure;
static uint32_t g_storage_mount_elapsed_ms;
#ifdef SF2000_NUTTX_STORAGE_COMPARE
static sf2000_u8 g_storage_compare_sector[SF2000_STORAGE_SECTOR]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));
static unsigned int g_storage_compare_count;
static sf2000_u8 g_storage_compare_match;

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
static int sf2000_storage_make_short_name(const char *component,
                                          size_t component_length,
                                          sf2000_u8 name[11]);

#ifdef SF2000_NUTTX_STORAGE_COMPARE
static void sf2000_storage_compare_sector(sf2000_u32 sector,
                                           const sf2000_u8 *native);
#endif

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
      if (memcmp(native, g_storage_compare_sector,
                 SF2000_STORAGE_SECTOR) == 0)
        {
          g_storage_compare_match = 1u;
        }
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

#endif /* SF2000_NUTTX_STORAGE_COMPARE */

static int sf2000_storage_snapshot_fs(
  const struct sf2000_fatfs **snapshot)
{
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

static sf2000_u8 sf2000_short_name_checksum_bytes(const sf2000_u8 name[11])
{
  sf2000_u8 checksum = 0;
  unsigned int i;

  for (i = 0; i < 11u; i++)
    {
      checksum = (sf2000_u8)(((checksum & 1u) != 0u ? 0x80u : 0u) +
                             (checksum >> 1) + name[i]);
    }
  return checksum;
}

static sf2000_u8 sf2000_short_name_checksum(const sf2000_u8 *entry)
{
  return sf2000_short_name_checksum_bytes(entry);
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
  sf2000_u8 want[11];
  size_t i;

  /* Compare the 8.3 form of the component against the entry's name field.
   * The old code required strlen(short_name) == component_length, which can
   * never hold when the component is longer than its 8.3 form ("bootloader"
   * truncates to "BOOTLOAD"): the driver could not find entries it had just
   * created, so mkdir recreated system/bootloader on every boot and
   * write_file reported the parent as missing (run 333). */
  if (sf2000_storage_make_short_name(component, length, want) != 0)
    {
      return 0;
    }
  for (i = 0u; i < 11u; i++)
    {
      sf2000_u8 stored = entry[i] == 0x05u ? (sf2000_u8)0xe5u : entry[i];

      /* 0x05 (kanji lead byte) is stored on disk as 0xE5. */
      if (!sf2000_ascii_equal(stored, want[i]))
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
  /* The file bytes were copied into `destination` through the uncached
   * KSEG1 alias, so the write-back D-cache may still hold stale lines for
   * that range (the previous content of the buffer, which the caller can
   * legitimately reuse, e.g. the file reader showing a second file after
   * a first one).  up_invalidate_dcache is a no-op on this target; sweep
   * the destination's cached lines explicitly so the caller's next cached
   * read sees the fresh card data, mirroring the SDIO read path.  The
   * sweep starts at the line containing `destination` (16-byte lines, up
   * to 15 bytes before an unaligned buffer); over-invalidating that
   * shared line is harmless and matches the SDIO convention. */
  {
    uintptr_t p = (uintptr_t)destination & ~(uintptr_t)15u;
    uintptr_t end = (uintptr_t)destination + total;

    __asm__ volatile(
      "1:\n\t"
      "sltu $8, %0, %1\n\t"
      "beq $8, $zero, 2f\n\t"
      "nop\n\t"
      "cache 0x11, 0(%0)\n\t"
      "addiu %0, %0, 16\n\t"
      "b 1b\n\t"
      "nop\n\t"
      "2:\n\t"
      "sync"
      : "+r"(p)
      : "r"(end)
      : "$8", "memory");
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

static sf2000_u8 g_storage_write_sector[SF2000_STORAGE_SECTOR]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));
static sf2000_u8 g_storage_write_dir_sector[SF2000_STORAGE_SECTOR]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));
/* Chunked-write staging buffer (see SF2000_STORAGE_WRITE_CHUNK_SECTORS):
 * zeroed through the uncached alias, written and read back by
 * sf2000_storage_write_chunk_verify.  The QEMU build keeps the static but
 * compiles out the helper and both native callers, matching the existing
 * single-sector write buffers. */
static sf2000_u8 g_storage_write_chunk[SF2000_STORAGE_SECTOR *
                                       SF2000_STORAGE_WRITE_CHUNK_SECTORS]
  __attribute__((aligned(SF2000_STORAGE_SECTOR)));

/* The write helpers below are used only by sf2000_storage_write_file's
 * manual-FAT implementation, which QEMU builds compile out, and they
 * reference the native-only sector buffers; keep them under the same guard
 * as the native body so a QEMU build never sees them. */
#if !defined(SF2000_NUTTX_QEMU)

/* Persist one sector through the native DMA write path and read it back for
 * a full 512-byte comparison.  The source buffer must already be coherent in
 * RAM (built through the uncached alias, or freshly DMA'd and then patched
 * through the alias); the write transfer additionally writes back any dirty
 * cached lines before starting the engine.  The metadata cache is discarded
 * so a pre-write copy of this sector can never be served stale afterwards. */
static int sf2000_storage_persist_sector(const struct sf2000_fatfs *fs,
                                         sf2000_u32 sector,
                                         const sf2000_u8 *buffer,
                                         sf2000_u8 *verify_buffer)
{
  int result;

  sf2000_watchdog_storage_begin(sector);
  result = sf2000_sdio_write(fs->pdrv, buffer, sector, 1u);
  sf2000_watchdog_storage_end(sector, result);
  if (result == 0)
    {
      sf2000_watchdog_storage_begin(sector);
      result = sf2000_sdio_read(fs->pdrv, verify_buffer, sector, 1u);
      sf2000_watchdog_storage_end(sector, result);
      if (result == 0 &&
          memcmp(verify_buffer, buffer, SF2000_STORAGE_SECTOR) != 0)
        {
          result = -4;
        }
    }
  sf2000_storage_cache_reset();
  return result;
}

/* Stage and verify a multi-sector write through one CMD25 multi-block DMA
 * transfer plus one read-back, used by the write_file data path and by
 * mkdir cluster zeroing.  `payload`/`payload_bytes` hold the expected
 * content (the staging buffer is zero-padded past it); with payload NULL
 * the whole chunk must read back as zero.  The read-back keeps the storage
 * layer's write-verify discipline: a controller that raises DONE without
 * programming the card fails here instead of silently persisting a bad
 * boot.cfg or a directory cluster full of stale bytes. */
static int sf2000_storage_write_chunk_verify(const struct sf2000_fatfs *fs,
                                             sf2000_u32 sector,
                                             sf2000_u32 count,
                                             const sf2000_u8 *payload,
                                             size_t payload_bytes)
{
  sf2000_u8 *alias = (sf2000_u8 *)((uintptr_t)g_storage_write_chunk +
                                   0x20000000u);
  size_t total = (size_t)count * SF2000_STORAGE_SECTOR;
  size_t pad;
  int result;

  if (count == 0u || count > SF2000_STORAGE_WRITE_CHUNK_SECTORS ||
      payload_bytes > total)
    return -1;
  memset(alias, 0, total);
  if (payload != NULL && payload_bytes != 0u)
    memcpy(alias, payload, payload_bytes);
  result = sf2000_sdio_write(fs->pdrv, g_storage_write_chunk, sector, count);
  if (result != 0)
    return result;
  result = sf2000_sdio_read(fs->pdrv, g_storage_write_chunk, sector, count);
  if (result != 0)
    return result;
  /* Compare the read-back against the expected bytes through the cached
   * alias: the read path invalidated the destination lines, so these reads
   * hit the freshly DMA'd RAM (the same contract the single-sector verify
   * buffers rely on). */
  if (payload != NULL && payload_bytes != 0u)
    {
      if (memcmp(g_storage_write_chunk, payload, payload_bytes) != 0)
        return -4;
      pad = payload_bytes;
    }
  else
    {
      pad = 0u;
    }
  for (; pad < total; pad++)
    {
      if (g_storage_write_chunk[pad] != 0u)
        return -4;
    }
  return 0;
}

/* Patch one FAT entry (primary or mirror copy) through the uncached alias
 * and persist the sector.  A FAT16 entry can straddle the 511/0 boundary;
 * that legal layout is patched across both sectors. */
static int sf2000_storage_patch_fat_sector(const struct sf2000_fatfs *fs,
                                           sf2000_u32 sector,
                                           sf2000_u32 entry_offset,
                                           sf2000_u32 entry_bytes,
                                           sf2000_u32 value,
                                           sf2000_u8 *scratch)
{
  sf2000_u8 *alias;
  int result;

  sf2000_watchdog_storage_begin(sector);
  result = sf2000_sdio_read(fs->pdrv, scratch, sector, 1u);
  sf2000_watchdog_storage_end(sector, result);
  if (result != 0)
    {
      return result;
    }
  alias = (sf2000_u8 *)((uintptr_t)scratch + 0x20000000u);
  if (entry_offset + entry_bytes <= SF2000_STORAGE_SECTOR)
    {
      if (entry_bytes == 4u)
        {
          alias[entry_offset + 0u] = (sf2000_u8)(value & 0xffu);
          alias[entry_offset + 1u] = (sf2000_u8)((value >> 8) & 0xffu);
          alias[entry_offset + 2u] = (sf2000_u8)((value >> 16) & 0xffu);
          alias[entry_offset + 3u] = (sf2000_u8)((value >> 24) & 0x0fu);
        }
      else
        {
          alias[entry_offset + 0u] = (sf2000_u8)(value & 0xffu);
          alias[entry_offset + 1u] = (sf2000_u8)((value >> 8) & 0xffu);
        }
      return sf2000_storage_persist_sector(fs, sector, scratch,
                                           g_storage_fat_retry_sector);
    }
  if (entry_bytes == 2u && entry_offset == SF2000_STORAGE_SECTOR - 1u)
    {
      alias[SF2000_STORAGE_SECTOR - 1u] = (sf2000_u8)(value & 0xffu);
      result = sf2000_storage_persist_sector(fs, sector, scratch,
                                             g_storage_fat_retry_sector);
      if (result != 0)
        {
          return result;
        }
      sf2000_watchdog_storage_begin(sector + 1u);
      result = sf2000_sdio_read(fs->pdrv, scratch, sector + 1u, 1u);
      sf2000_watchdog_storage_end(sector + 1u, result);
      if (result != 0)
        {
          return result;
        }
      alias = (sf2000_u8 *)((uintptr_t)scratch + 0x20000000u);
      alias[0u] = (sf2000_u8)((value >> 8) & 0xffu);
      return sf2000_storage_persist_sector(fs, sector + 1u, scratch,
                                           g_storage_fat_retry_sector);
    }
  return -1;
}

/* Write a FAT entry to both FAT copies (create, link, or end-of-chain). */
static int sf2000_storage_fat_write(const struct sf2000_fatfs *fs,
                                    sf2000_u32 cluster, sf2000_u32 value,
                                    sf2000_u8 *scratch)
{
  sf2000_u32 entry_bytes = fs->fs_type == 3u ? 4u : 2u;
  sf2000_u32 offset;
  sf2000_u32 sector;
  sf2000_u32 entry_offset;
  int result;

  if (cluster < 2u || cluster >= fs->n_fatent ||
      fs->fs_type < 2u || fs->fs_type > 3u)
    {
      return -1;
    }
  offset = cluster * entry_bytes;
  sector = fs->fatbase + offset / SF2000_STORAGE_SECTOR;
  entry_offset = offset % SF2000_STORAGE_SECTOR;
  result = sf2000_storage_patch_fat_sector(
    fs, sector, entry_offset, entry_bytes, value, scratch);
  if (result != 0)
    {
      return result;
    }
  if (fs->n_fats > 1u && fs->fsize != 0u)
    {
      result = sf2000_storage_patch_fat_sector(
        fs, sector + fs->fsize, entry_offset, entry_bytes, value, scratch);
    }
  sf2000_storage_cache_reset();
  return result;
}

/* Read the raw FAT entry for a cluster (primary copy; the allocation scan
 * runs before any write in the session, so the mirrored copy is not needed). */
static int sf2000_storage_fat_read_value(const struct sf2000_fatfs *fs,
                                         sf2000_u32 cluster,
                                         sf2000_u32 *value,
                                         sf2000_u8 *scratch)
{
  sf2000_u32 entry_bytes = fs->fs_type == 3u ? 4u : 2u;
  sf2000_u32 offset = cluster * entry_bytes;
  sf2000_u32 sector = fs->fatbase + offset / SF2000_STORAGE_SECTOR;
  sf2000_u32 entry_offset = offset % SF2000_STORAGE_SECTOR;
  int result;

  if (cluster < 2u || cluster >= fs->n_fatent ||
      fs->fs_type < 2u || fs->fs_type > 3u)
    {
      return -1;
    }
  result = sf2000_storage_read_sector(fs, sector, scratch);
  if (result != 0)
    {
      return result;
    }
  if (entry_offset + entry_bytes <= SF2000_STORAGE_SECTOR)
    {
      *value = fs->fs_type == 3u ?
        sf2000_storage_le32(scratch + entry_offset) & 0x0fffffffu :
        sf2000_storage_le16(scratch + entry_offset);
      return 0;
    }
  if (entry_bytes == 2u && entry_offset == SF2000_STORAGE_SECTOR - 1u)
    {
      result = sf2000_storage_read_sector(fs, sector + 1u,
                                          g_storage_fat_retry_sector);
      if (result != 0)
        {
          return result;
        }
      *value = (sf2000_u32)scratch[SF2000_STORAGE_SECTOR - 1u] |
        ((sf2000_u32)g_storage_fat_retry_sector[0] << 8);
      return 0;
    }
  return -2;
}

/* Keep the FAT32 FSINFO free-cluster count accurate after a claim so
 * fsck.fat does not report "Free cluster summary wrong" on every check.
 * The count is advisory, but a stale value is a visible blemish on an
 * otherwise clean filesystem.  Only a structurally valid FSINFO is
 * touched; FAT16 has no FSINFO, and a missing magic is left alone (some
 * cards do not maintain one).  Failures are ignored: the allocation
 * already succeeded and the count is a hint, not a correctness gate. */
static void sf2000_storage_fsinfo_account(const struct sf2000_fatfs *fs,
                                          sf2000_u8 *scratch)
{
  sf2000_u32 fsinfo_sector;
  sf2000_u32 free_count;
  sf2000_u8 *alias;
  int result;

  if (fs->fs_type != 3u || fs->volbase >= fs->fatbase)
    return;
  /* FSINFO lives in reserved sector 1 of the volume (before the FAT). */
  fsinfo_sector = fs->volbase + 1u;
  sf2000_watchdog_storage_begin(fsinfo_sector);
  result = sf2000_sdio_read(fs->pdrv, scratch, fsinfo_sector, 1u);
  sf2000_watchdog_storage_end(fsinfo_sector, result);
  if (result != 0)
    return;
  if (sf2000_storage_le32(scratch) != 0x41615252u ||
      sf2000_storage_le32(scratch + 484u) != 0x61417272u ||
      sf2000_storage_le32(scratch + 508u) != 0xaa550000u)
    return;
  free_count = sf2000_storage_le32(scratch + 488u);
  if (free_count == 0xffffffffu || free_count == 0u)
    return;
  alias = (sf2000_u8 *)((uintptr_t)scratch + 0x20000000u);
  free_count -= 1u;
  alias[488u] = (sf2000_u8)(free_count & 0xffu);
  alias[489u] = (sf2000_u8)((free_count >> 8) & 0xffu);
  alias[490u] = (sf2000_u8)((free_count >> 16) & 0xffu);
  alias[491u] = (sf2000_u8)((free_count >> 24) & 0xffu);
  (void)sf2000_storage_persist_sector(fs, fsinfo_sector, scratch,
                                      g_storage_fat_retry_sector);
}

/* Claim a free cluster (FAT entry 0) starting at `start`, mark it as the
 * end of chain in both FAT copies, and return it; 0 means the volume is
 * full or the FAT is unreadable.  The scan wraps around from n_fatent to
 * cluster 2 so a hint past the last free cluster cannot falsely report a
 * full volume. */
static int sf2000_storage_alloc_cluster(const struct sf2000_fatfs *fs,
                                        sf2000_u32 start,
                                        sf2000_u8 *scratch)
{
  sf2000_u32 eoc = fs->fs_type == 3u ? 0x0fffffffu : 0xffffu;
  sf2000_u32 pass;

  if (start < 2u)
    {
      start = 2u;
    }
  for (pass = 0u; pass < 2u; pass++)
    {
      sf2000_u32 cluster;

      for (cluster = start; cluster < fs->n_fatent; cluster++)
        {
          sf2000_u32 value;

          if (sf2000_storage_fat_read_value(fs, cluster, &value,
                                            scratch) != 0)
            {
              return 0;
            }
          if (value == 0u)
            {
              if (sf2000_storage_fat_write(fs, cluster, eoc, scratch) != 0)
                {
                  return 0;
                }
              sf2000_storage_fsinfo_account(fs, scratch);
              return (int)cluster;
            }
        }
      start = 2u;
    }
  return 0;
}

/* Build an 8.3 short name from a path component (uppercase, truncated,
 * invalid characters mapped to '_').  Returns 0 on success. */
static int sf2000_storage_make_short_name(const char *component,
                                          size_t component_length,
                                          sf2000_u8 name[11])
{
  char base[9];
  char ext[4];
  size_t base_length = 0u;
  size_t ext_length = 0u;
  const char *dot = NULL;
  size_t i;

  for (i = 0u; i < component_length; i++)
    {
      if (component[i] == '.')
        {
          dot = &component[i];
          break;
        }
    }
  if (dot != NULL)
    {
      base_length = (size_t)(dot - component);
      ext_length = component_length - base_length - 1u;
      if (base_length > 8u)
        base_length = 8u;
      if (ext_length > 3u)
        ext_length = 3u;
      memcpy(base, component, base_length);
      memcpy(ext, dot + 1u, ext_length);
    }
  else
    {
      base_length = component_length;
      if (base_length > 8u)
        base_length = 8u;
      memcpy(base, component, base_length);
      ext_length = 0u;
    }
  if (base_length == 0u)
    {
      return -1;
    }
  memset(name, ' ', 11u);
  for (i = 0u; i < base_length; i++)
    {
      char c = base[i];

      if (c >= 'a' && c <= 'z')
        c = (char)(c - ('a' - 'A'));
      if (c == ' ' || c == '/' || c == '\\' || c == ':' || c == '*' ||
          c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
        c = '_';
      name[i] = (sf2000_u8)c;
    }
  for (i = 0u; i < ext_length; i++)
    {
      char c = ext[i];

      if (c >= 'a' && c <= 'z')
        c = (char)(c - ('a' - 'A'));
      if (c == ' ' || c == '/' || c == '\\' || c == ':' || c == '*' ||
          c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
        c = '_';
      name[8u + i] = (sf2000_u8)c;
    }
  return 0;
}

/* Find a free directory slot (first byte 0x00 end marker or 0xe5 deleted)
 * in the given directory.  Returns 1 with the sector/offset, 0 when the
 * directory has no free slot, and negative on error. */
/* Find a run of `slots_needed` consecutive free directory slots (0x00 end
 * marker or 0xe5 deleted).  A run may span sector boundaries within one
 * cluster (those sectors are contiguous in the data area) but never a
 * cluster boundary; when no run fits the caller extends the directory,
 * which hands back a fresh zeroed cluster whose start is a guaranteed run.
 * A named entry reserves one slot per 13 characters of long name plus the
 * 8.3 slot, so the short entry lands at the end of the run directly after
 * its VFAT long-name entries.  Returns 1 with the run's first slot, 0 when
 * the directory has no fitting run (extend it), negative on error. */
static int sf2000_storage_reserve_dir_slots(const struct sf2000_fatfs *fs,
                                            sf2000_u32 directory,
                                            int root_directory,
                                            size_t slots_needed,
                                            sf2000_u32 *slot_sector,
                                            sf2000_u32 *slot_offset,
                                            sf2000_u8 *scratch)
{
  sf2000_u32 scanned = 0u;
  size_t consecutive = 0u;
  sf2000_u32 run_sector = 0u;
  sf2000_u32 run_offset = 0u;

  if (slots_needed == 0u ||
      (sf2000_u64)slots_needed * 32u >
      (sf2000_u64)fs->csize * SF2000_STORAGE_SECTOR)
    {
      return -1;
    }
  if (root_directory && fs->fs_type == 2u)
    {
      sf2000_u32 sectors =
        ((sf2000_u32)fs->n_rootdir * 32u + SF2000_STORAGE_SECTOR - 1u) /
        SF2000_STORAGE_SECTOR;
      sf2000_u32 sector;

      for (sector = 0u; sector < sectors; sector++)
        {
          sf2000_u32 offset;

          if (sf2000_storage_read_sector(fs, fs->dirbase + sector,
                                         scratch) != 0)
            {
              return -1;
            }
          for (offset = 0u; offset < SF2000_STORAGE_SECTOR; offset += 32u)
            {
              if (scratch[offset] == 0x00u || scratch[offset] == 0xe5u)
                {
                  if (consecutive == 0u)
                    {
                      run_sector = fs->dirbase + sector;
                      run_offset = offset;
                    }
                  if (++consecutive >= slots_needed)
                    {
                      *slot_sector = run_sector;
                      *slot_offset = run_offset;
                      return 1;
                    }
                }
              else
                {
                  consecutive = 0u;
                }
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

      /* A run never spans a cluster boundary: the next cluster's sectors are
       * not contiguous with this cluster's, and the caller extends instead. */
      consecutive = 0u;
      for (sector_in_cluster = 0u; sector_in_cluster < fs->csize;
           sector_in_cluster++)
        {
          sf2000_u32 sector = fs->database +
            (directory - 2u) * fs->csize + sector_in_cluster;
          sf2000_u32 offset;

          scanned++;
          if (sf2000_storage_read_sector(fs, sector, scratch) != 0)
            {
              return -1;
            }
          for (offset = 0u; offset < SF2000_STORAGE_SECTOR; offset += 32u)
            {
              if (scratch[offset] == 0x00u || scratch[offset] == 0xe5u)
                {
                  if (consecutive == 0u)
                    {
                      run_sector = sector;
                      run_offset = offset;
                    }
                  if (++consecutive >= slots_needed)
                    {
                      *slot_sector = run_sector;
                      *slot_offset = run_offset;
                      return 1;
                    }
                }
              else
                {
                  consecutive = 0u;
                }
            }
          if (scanned >= SF2000_STORAGE_DIRECTORY_SCAN_SECTORS)
            {
              return -1;
            }
        }
      next_result = sf2000_storage_fat_next(fs, directory, &next,
                                            g_storage_fat_retry_sector);
      if (next_result == 1)
        {
          return 0;
        }
      if (next_result != 0 || next == directory)
        {
          return -1;
        }
      directory = next;
    }
  return -1;
}

/* Grow a directory by one cluster: allocate a fresh cluster, link it to the
 * chain tail, zero its first sector, and hand back slot (first sector, 0). */
static int sf2000_storage_dir_extend(const struct sf2000_fatfs *fs,
                                     sf2000_u32 directory,
                                     sf2000_u32 *slot_sector,
                                     sf2000_u32 *slot_offset,
                                     sf2000_u8 *scratch)
{
  sf2000_u32 tail = directory;
  sf2000_u32 new_cluster;
  sf2000_u32 sector;
  sf2000_u8 *alias;
  int result;

  while (1)
    {
      sf2000_u32 next;

      result = sf2000_storage_fat_next(fs, tail, &next,
                                       g_storage_fat_retry_sector);
      if (result == 1)
        {
          break;
        }
      if (result != 0 || next == tail || next < 2u || next >= fs->n_fatent)
        {
          return -1;
        }
      tail = next;
    }
  new_cluster = (sf2000_u32)sf2000_storage_alloc_cluster(fs, 2u, scratch);
  if (new_cluster == 0u)
    {
      return -1;
    }
  if (sf2000_storage_fat_write(fs, tail, new_cluster, scratch) != 0)
    {
      return -1;
    }
  sector = fs->database + (new_cluster - 2u) * fs->csize;
  {
    sf2000_u32 zero_sector;
    sf2000_u32 target = sector;

    alias = (sf2000_u8 *)((uintptr_t)scratch + 0x20000000u);
    memset(alias, 0, SF2000_STORAGE_SECTOR);
    /* Zero the entire new cluster, not just its first sector: a freed
     * cluster is not zeroed by every tool, and stale bytes in any sector
     * would be reported as bad entries by fsck and could be misread as
     * directory entries once the directory grows past the first sector
     * (the same run-332/333 corruption class mkdir guards against).  One
     * watchdog begin/end pair brackets the loop; per-sector iterations
     * reload the storage deadline without journal traffic so a multi-
     * sector cluster cannot wrap the retained ring. */
    sf2000_watchdog_storage_begin(sector);
    result = 0;
    for (zero_sector = 0u; zero_sector < fs->csize; zero_sector++)
      {
        size_t pad;

        target = sector + zero_sector;
        sf2000_watchdog_storage_tick();
        result = sf2000_sdio_write(fs->pdrv, scratch, target, 1u);
        if (result == 0)
          {
            sf2000_watchdog_storage_tick();
            result = sf2000_sdio_read(fs->pdrv, g_storage_fat_retry_sector,
                                      target, 1u);
            for (pad = 0u; result == 0 && pad < SF2000_STORAGE_SECTOR; pad++)
              {
                if (g_storage_fat_retry_sector[pad] != 0u)
                  {
                    result = -4;
                    break;
                  }
              }
          }
        if (result != 0)
          {
            break;
          }
      }
    sf2000_watchdog_storage_end(target, result);
    if (result != 0)
      {
        return -1;
      }
  }
  *slot_sector = sector;
  *slot_offset = 0u;
  return 1;
}

/* Write a fresh 32-byte directory entry through the uncached alias and
 * persist the sector.  Used only to activate a newly created file; existing
 * files are updated in place by patching their size field. */
static int sf2000_storage_write_dir_entry(const struct sf2000_fatfs *fs,
                                          sf2000_u32 sector,
                                          sf2000_u32 offset,
                                          const sf2000_u8 name[11],
                                          sf2000_u8 attribute,
                                          sf2000_u32 cluster,
                                          sf2000_u32 size,
                                          sf2000_u8 *scratch)
{
  sf2000_u8 *alias;
  sf2000_u16 date = (sf2000_u16)((46u << 9) | (1u << 5) | 1u);
  int result;

  sf2000_watchdog_storage_begin(sector);
  result = sf2000_sdio_read(fs->pdrv, scratch, sector, 1u);
  sf2000_watchdog_storage_end(sector, result);
  if (result != 0)
    {
      return result;
    }
  alias = (sf2000_u8 *)((uintptr_t)scratch + 0x20000000u);
  memset(alias + offset, 0, 32u);
  memcpy(alias + offset, name, 11u);
  alias[offset + 11u] = attribute;
  alias[offset + 14u] = 0u;
  alias[offset + 15u] = 0u;
  alias[offset + 16u] = (sf2000_u8)(date & 0xffu);
  alias[offset + 17u] = (sf2000_u8)(date >> 8);
  alias[offset + 18u] = (sf2000_u8)(date & 0xffu);
  alias[offset + 19u] = (sf2000_u8)(date >> 8);
  if (fs->fs_type == 3u)
    {
      alias[offset + 20u] = (sf2000_u8)((cluster >> 16) & 0xffu);
      alias[offset + 21u] = (sf2000_u8)((cluster >> 24) & 0xffu);
    }
  alias[offset + 22u] = 0u;
  alias[offset + 23u] = 0u;
  alias[offset + 24u] = (sf2000_u8)(date & 0xffu);
  alias[offset + 25u] = (sf2000_u8)(date >> 8);
  alias[offset + 26u] = (sf2000_u8)(cluster & 0xffu);
  alias[offset + 27u] = (sf2000_u8)((cluster >> 8) & 0xffu);
  alias[offset + 28u] = (sf2000_u8)(size & 0xffu);
  alias[offset + 29u] = (sf2000_u8)((size >> 8) & 0xffu);
  alias[offset + 30u] = (sf2000_u8)((size >> 16) & 0xffu);
  alias[offset + 31u] = (sf2000_u8)((size >> 24) & 0xffu);
  return sf2000_storage_persist_sector(fs, sector, scratch,
                                       g_storage_write_sector);
}

/* Whether a component needs VFAT long-name entries: any lowercase letter,
 * a base or extension beyond the 8.3 limits, or a character that is not
 * legal in an 8.3 name.  A clean uppercase 8.3 name (e.g. BIOS) is stored
 * as a plain short entry so the directory layout stays minimal. */
static int sf2000_storage_lfn_needed(const char *name, size_t length)
{
  size_t base = 0u;
  size_t ext = 0u;
  int seen_dot = 0;
  size_t i;

  if (length == 0u)
    {
      return 0;
    }
  for (i = 0u; i < length; i++)
    {
      unsigned char c = (unsigned char)name[i];

      if (c == '.')
        {
          if (seen_dot)
            {
              return 1;
            }
          seen_dot = 1;
          continue;
        }
      if (seen_dot)
        {
          ext++;
        }
      else
        {
          base++;
        }
      if (c >= 'a' && c <= 'z')
        {
          return 1;
        }
      if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '!' || c == '#' || c == '$' || c == '%' || c == '&' ||
            c == '\'' || c == '(' || c == ')' || c == '-' || c == '@' ||
            c == '^' || c == '_' || c == '`' || c == '{' || c == '}' ||
            c == '~'))
        {
          return 1;
        }
    }
  if (base == 0u || base > 8u || ext > 3u)
    {
      return 1;
    }
  return 0;
}

/* Number of VFAT long-name entries a name needs: 13 UTF-16 characters fit
 * per entry (5 + 6 + 2). */
static size_t sf2000_storage_lfn_count(size_t length)
{
  return (length + 12u) / 13u;
}

/* Build one 32-byte VFAT long-name entry.  Directory entries hold the name
 * in reverse chunk order: entry_index 0 is the tail of the name and carries
 * the 0x40 last-entry flag, entry_index (count-1) holds the first 13
 * characters immediately before the short entry.  The byte layout matches
 * the reader in sf2000_lfn_add (character offsets 1/3/5/7/9, 14..24,
 * 28/30), the 8.3 checksum is entry[13], and the name is padded with one
 * 0x0000 terminator then 0xffff fill.  Non-ASCII bytes are stored as '?'
 * so the name never carries invalid UTF-16. */
static void sf2000_storage_build_lfn_entry(sf2000_u8 entry[32],
                                           const char *component,
                                           size_t component_length,
                                           const sf2000_u8 short_name[11],
                                           size_t entry_index,
                                           size_t entry_count)
{
  static const sf2000_u8 offsets[13] =
    { 1u, 3u, 5u, 7u, 9u, 14u, 16u, 18u, 20u, 22u, 24u, 28u, 30u };
  size_t chunk = entry_count - 1u - entry_index;
  size_t base = chunk * 13u;
  size_t i;

  memset(entry, 0, 32u);
  entry[0] = (sf2000_u8)(entry_count - entry_index);
  if (entry_index == 0u)
    {
      entry[0] |= 0x40u;
    }
  entry[11] = SF2000_FAT_ATTR_LFN;
  entry[12] = 0u;
  entry[13] = sf2000_short_name_checksum_bytes(short_name);
  for (i = 0u; i < 13u; i++)
    {
      sf2000_u16 character = 0xffffu;

      if (base + i < component_length)
        {
          unsigned char c = (unsigned char)component[base + i];

          character = c < 0x80u ? (sf2000_u16)c : (sf2000_u16)0x003fu;
        }
      else if (base + i == component_length)
        {
          character = 0u;
        }
      entry[offsets[i]] = (sf2000_u8)(character & 0xffu);
      entry[offsets[i] + 1u] = (sf2000_u8)(character >> 8);
    }
}

/* Build the 32-byte short (8.3) entry for a created file or directory; the
 * layout matches write_dir_entry (creation date/time, FAT32 cluster-high
 * word, size). */
static void sf2000_storage_build_short_entry(sf2000_u8 entry[32],
                                             const sf2000_u8 name[11],
                                             sf2000_u8 attribute,
                                             sf2000_u32 cluster,
                                             sf2000_u32 size,
                                             sf2000_u8 fs_type)
{
  sf2000_u16 date = (sf2000_u16)((46u << 9) | (1u << 5) | 1u);

  memset(entry, 0, 32u);
  memcpy(entry, name, 11u);
  entry[11] = attribute;
  entry[14] = 0u;
  entry[15] = 0u;
  entry[16] = (sf2000_u8)(date & 0xffu);
  entry[17] = (sf2000_u8)(date >> 8);
  entry[18] = (sf2000_u8)(date & 0xffu);
  entry[19] = (sf2000_u8)(date >> 8);
  if (fs_type == 3u)
    {
      entry[20] = (sf2000_u8)((cluster >> 16) & 0xffu);
      entry[21] = (sf2000_u8)((cluster >> 24) & 0xffu);
    }
  entry[22] = 0u;
  entry[23] = 0u;
  entry[24] = (sf2000_u8)(date & 0xffu);
  entry[25] = (sf2000_u8)(date >> 8);
  entry[26] = (sf2000_u8)(cluster & 0xffu);
  entry[27] = (sf2000_u8)((cluster >> 8) & 0xffu);
  entry[28] = (sf2000_u8)(size & 0xffu);
  entry[29] = (sf2000_u8)((size >> 8) & 0xffu);
  entry[30] = (sf2000_u8)((size >> 16) & 0xffu);
  entry[31] = (sf2000_u8)((size >> 24) & 0xffu);
}

/* Activate a newly created file or directory: write its VFAT long-name
 * entries (when the name needs them) followed by the 8.3 entry into the run
 * of slots reserved by sf2000_storage_reserve_dir_slots.  The run may cross
 * a sector boundary within the cluster; each sector is read once, patched
 * through the uncached alias, and persisted with a read-back verify.  Names
 * that need no long name fall through to write_dir_entry unchanged. */
static int sf2000_storage_write_named_entry(
  const struct sf2000_fatfs *fs, sf2000_u32 run_sector, sf2000_u32 run_offset,
  const char *component, size_t component_length, const sf2000_u8 name[11],
  sf2000_u8 attribute, sf2000_u32 cluster, sf2000_u32 size, sf2000_u8 *scratch)
{
  size_t lfn_entries;
  size_t entry_index;
  sf2000_u32 current_sector = 0xffffffffu;
  int have_sector = 0;
  int result;

  if (component == NULL ||
      !sf2000_storage_lfn_needed(component, component_length))
    {
      return sf2000_storage_write_dir_entry(fs, run_sector, run_offset, name,
                                            attribute, cluster, size, scratch);
    }
  lfn_entries = sf2000_storage_lfn_count(component_length);
  for (entry_index = 0u; entry_index <= lfn_entries; entry_index++)
    {
      sf2000_u32 absolute = run_offset + (sf2000_u32)(entry_index * 32u);
      sf2000_u32 target_sector = run_sector +
        absolute / SF2000_STORAGE_SECTOR;
      sf2000_u32 target_offset = absolute % SF2000_STORAGE_SECTOR;
      sf2000_u8 entry[32];

      if (target_sector != current_sector)
        {
          if (have_sector)
            {
              result = sf2000_storage_persist_sector(
                fs, current_sector, scratch, g_storage_write_sector);
              if (result != 0)
                {
                  return result;
                }
            }
          sf2000_watchdog_storage_begin(target_sector);
          result = sf2000_sdio_read(fs->pdrv, scratch, target_sector, 1u);
          sf2000_watchdog_storage_end(target_sector, result);
          if (result != 0)
            {
              return result;
            }
          current_sector = target_sector;
          have_sector = 1;
        }
      if (entry_index < lfn_entries)
        {
          sf2000_storage_build_lfn_entry(entry, component, component_length,
                                         name, entry_index, lfn_entries);
        }
      else
        {
          sf2000_storage_build_short_entry(entry, name, attribute, cluster,
                                           size, fs->fs_type);
        }
      {
        sf2000_u8 *alias = (sf2000_u8 *)((uintptr_t)scratch + 0x20000000u);

        memcpy(alias + target_offset, entry, 32u);
      }
    }
  return sf2000_storage_persist_sector(fs, current_sector, scratch,
                                       g_storage_write_sector);
}

#endif /* !SF2000_NUTTX_QEMU */

/* Flush the card so it can be removed safely.  Every write in this driver
 * already goes through a write + read-back verify (persist_sector), so there
 * is no dirty buffer queue; sync() resets the metadata cache, forces one
 * final write + verify of the FAT32 FSINFO sector (committing any state the
 * card still holds internally and proving the media is still readable), and
 * clears the FAT32 dirty flag in the boot sector so a host fsck finds the
 * card clean after the session.  Returns 0 when the card is in a
 * known-good, flushed state. */
int sf2000_storage_sync(void)
{
#ifndef SF2000_NUTTX_QEMU
  sf2000_storage_cache_reset();
#endif
#if !defined(SF2000_NUTTX_QEMU)
  {
    const struct sf2000_fatfs *fs;
    static sf2000_u8 sync_scratch[SF2000_STORAGE_SECTOR]
      __attribute__((aligned(SF2000_STORAGE_SECTOR)));
    int result;

    if (sf2000_storage_native_mount(&fs) != 0)
      {
        return -1;
      }
    /* Only FAT32 carries a writable FSINFO sector; FAT16 has nothing to
     * force and every write is already verified on the fly. */
    if (fs->fs_type != 3u || fs->volbase >= fs->fatbase)
      {
        return 0;
      }
    sf2000_watchdog_storage_begin(fs->volbase + 1u);
    result = sf2000_sdio_read(fs->pdrv, sync_scratch, fs->volbase + 1u, 1u);
    sf2000_watchdog_storage_end(fs->volbase + 1u, result);
    if (result != 0)
      {
        return -1;
      }
    if (sf2000_storage_le32(sync_scratch) == 0x41615252u)
      {
        result = sf2000_storage_persist_sector(fs, fs->volbase + 1u,
                                               sync_scratch,
                                               g_storage_fat_retry_sector);
        if (result != 0)
          {
            return result;
          }
      }
    /* Clear the FAT dirty flag.  dosfstools' fsck.fat reads bit 0 of
     * boot-sector byte 0x41 (the FAT32 reserved byte) as the "dirty bit",
     * and Linux/vfat and other hosts set it on an unclean RW mount.  The
     * flag is not cleared again until a clean unmount, so a card that was
     * ever yanked out of a PC or an OS reports "Dirty bit is set" to
     * every later fsck, even after this bootloader flushed cleanly.  Clear
     * bits 0 and 7 and write the boot sector back (verified) so a session
     * that ends here leaves the card fsck-clean.  The write is
     * byte-identical when the flag is already clear.  Only the FAT32
     * layout is touched: on FAT12/16 byte 0x41 lives in the boot code and
     * must not be modified. */
    sf2000_watchdog_storage_begin(fs->volbase);
    result = sf2000_sdio_read(fs->pdrv, sync_scratch, fs->volbase, 1u);
    sf2000_watchdog_storage_end(fs->volbase, result);
    if (result != 0)
      {
        return -1;
      }
    if (sf2000_storage_le16(sync_scratch + 510u) != 0xaa55u)
      {
        return 0;
      }
    /* On-device diagnostic: the byte 0x41 value seen here is what a host
     * fsck would report as "dirty" (bit 0).  0x01 means a previous OS or
     * host left the flag set and this flush is about to clear it; 0x00
     * means the card was already clean.  The marker lets a log prove
     * whether the clear ran and what it found. */
    sf2000_retained_mark("nuttx-storage-dirty-byte",
                         SF2000_RETAINED_KIND_BOOT, sync_scratch[65u]);
    if ((sync_scratch[65u] & 0x81u) != 0u)
      {
        sync_scratch[65u] &= (sf2000_u8)~0x81u;
        return sf2000_storage_persist_sector(fs, fs->volbase, sync_scratch,
                                             g_storage_fat_retry_sector);
      }
    return 0;
  }
#else
  return 0;
#endif
}

/* Persist a regular file through the native SDIO write path.  An existing
 * file is rewritten in place and its cluster chain is grown with freshly
 * allocated clusters when the new content no longer fits; a missing file is
 * created in its directory, so the bootloader can persist boot.cfg even on
 * a card that does not ship one.  The ordering keeps an interrupted write
 * safe: data sectors first, FAT links second (create/grow), and the
 * directory entry that activates the file last; a power loss before
 * activation leaks only allocated clusters and never exposes a partial file
 * or a corrupt directory.  Every sector written through the DMA engine is
 * read back and compared, and the metadata cache is discarded afterwards so
 * stale pre-write sectors cannot be served.  Returns 0 on success, -1 on
 * error, -3 when the parent directory is missing, -4 on a read-back
 * mismatch, and -5 when the volume has no free clusters. */
static int sf2000_storage_write_file_common(const char *path,
                                            const void *data, size_t size,
                                            int preallocate)
{
#if defined(SF2000_NUTTX_QEMU)
  /* QEMU storage builds compile out the manual FAT parser; fail closed. */
  (void)path;
  (void)data;
  (void)size;
  return -1;
#else
  static sf2000_u8 write_scratch[SF2000_STORAGE_SECTOR]
    __attribute__((aligned(SF2000_STORAGE_SECTOR)));
  static sf2000_u8 write_fat_scratch[SF2000_STORAGE_SECTOR]
    __attribute__((aligned(SF2000_STORAGE_SECTOR)));
  const char *fat_path;
  const struct sf2000_fatfs *fs;
  sf2000_u32 cluster = 0u;
  sf2000_u32 file_size = 0u;
  sf2000_u8 attribute = 0u;
  sf2000_u32 entry_sector = 0u;
  sf2000_u32 entry_offset = 0u;
  sf2000_u32 first_cluster = 0u;
  sf2000_u32 bytes_per_cluster;
  sf2000_u32 needed_clusters;
  sf2000_u32 cluster_index = 0u;
  char parent[SF2000_STORAGE_LFN_MAX + 1u];
  const char *name = NULL;
  size_t name_length = 0u;
  sf2000_u8 name83[11];
  size_t written = 0u;
  int existing;
  int result;

  if (path == NULL || (data == NULL && !preallocate))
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
  bytes_per_cluster = (sf2000_u32)fs->csize * SF2000_STORAGE_SECTOR;
  needed_clusters = bytes_per_cluster == 0u ? 0u :
    ((sf2000_u32)size + bytes_per_cluster - 1u) / bytes_per_cluster;
  existing = sf2000_storage_resolve_file(fs, fat_path, &cluster, &file_size,
                                         &attribute, &entry_sector,
                                         &entry_offset) == 0 &&
             entry_sector != 0u;
  if (existing)
    {
      if ((attribute & SF2000_FAT_ATTR_DIRECTORY) != 0u)
        {
          sf2000_retained_mark("nuttx-storage-write-open",
                               SF2000_RETAINED_KIND_BOOT,
                               cluster | ((sf2000_u32)attribute << 24));
          return -1;
        }
    }
  else
    {
      /* Create: resolve the parent directory, claim a free directory slot
       * (extending the directory chain when it is full), and allocate the
       * first cluster of the new file.  The chain is extended further on
       * demand by the shared write loop below. */
      const char *slash = NULL;
      size_t i;
      size_t parent_length;
      int dir_root;

      for (i = 0u; fat_path[i] != '\0'; i++)
        {
          if (fat_path[i] == '/')
            slash = &fat_path[i];
        }
      parent_length = slash != NULL ? (size_t)(slash - fat_path) : 0u;
      if (parent_length > SF2000_STORAGE_LFN_MAX)
        return -1;
      memcpy(parent, fat_path, parent_length);
      parent[parent_length] = '\0';
      name = slash != NULL ? slash + 1u : fat_path;
      name_length = strlen(name);
      if (name_length == 0u ||
          sf2000_storage_make_short_name(name, name_length, name83) != 0)
        {
          return -1;
        }
      if (sf2000_storage_resolve_directory(fs, parent, &cluster,
                                           &dir_root) != 0)
        {
          sf2000_retained_mark("nuttx-storage-write-parent",
                               SF2000_RETAINED_KIND_BOOT,
                               sf2000_storage_path_hash(parent));
          return -3;
        }
      result = sf2000_storage_reserve_dir_slots(
        fs, cluster, dir_root,
        1u + (sf2000_storage_lfn_needed(name, name_length) ?
              sf2000_storage_lfn_count(name_length) : 0u),
        &entry_sector, &entry_offset, write_scratch);
      if (result == 0 && !(dir_root && fs->fs_type == 2u))
        {
          result = sf2000_storage_dir_extend(
            fs, cluster, &entry_sector, &entry_offset, write_scratch);
        }
      if (result != 1)
        {
          sf2000_retained_mark("nuttx-storage-write-dirfull",
                               SF2000_RETAINED_KIND_BOOT,
                               ((sf2000_u32)dir_root << 24) | cluster);
          return -1;
        }
      if (size > 0u)
        {
          first_cluster = (sf2000_u32)sf2000_storage_alloc_cluster(
            fs, 2u, write_fat_scratch);
          if (first_cluster == 0u)
            {
              sf2000_retained_mark("nuttx-storage-write-full",
                                   SF2000_RETAINED_KIND_BOOT,
                                   needed_clusters);
              return -5;
            }
          cluster = first_cluster;
        }
      else
        {
          cluster = 0u;
        }
    }
  sf2000_retained_mark("nuttx-storage-write-begin",
                       SF2000_RETAINED_KIND_BOOT,
                       (entry_sector & 0x00ffffffu) |
                       (entry_offset << 24));
  /* Build each sector through the uncached KSEG1 alias so the DMA engine
   * reads freshly built bytes from RAM; the write transfer additionally
   * writes back any dirty cached lines before starting the engine.  The
   * final sector is zero-padded so stale bytes beyond the new EOF cannot
   * confuse a prefix probe.  When the chain ends with data remaining, a
   * fresh cluster is allocated, linked, and written (create and grow). */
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
           sector_offset < fs->csize && written < size; )
        {
          sf2000_u64 sector = (sf2000_u64)fs->database +
            (sf2000_u64)(cluster - 2u) * fs->csize + sector_offset;
          size_t chunk = size - written;
          if (preallocate)
            {
              /* Preallocation (bootlog.txt): the ROM loader rewrites the
               * file from position 0 on the next boot, so the data content
               * does not matter - only the directory-entry size and a fully
               * linked cluster chain.  Advance the counters without touching
               * the card; the shared cluster-advance block below allocates
               * and links each next cluster exactly as a real write would,
               * minus the bulk data sectors and their read-back verify. */
              size_t step = chunk;

              if (step > SF2000_STORAGE_SECTOR)
                step = SF2000_STORAGE_SECTOR;
              written += step;
              cluster_index++;
              sector_offset++;
              continue;
            }
          if (sector > 0xffffffffu)
            return -1;
          /* Batch the data sectors: one multi-block CMD25 write plus one
           * read-back verify covers up to a whole cluster in a single DMA
           * pair, instead of ~3.9ms per sector in single-block write+verify
           * pairs (run 349/350: the 59KB poweroff log and fresh-card mkdir
           * zeroing each paid the per-sector cost).  The chunk is clamped to
           * the current cluster so the shared cluster-advance block below
           * keeps working unchanged, and to the staging buffer size.  The
           * final partial sector is zero-padded like the old path, so stale
           * bytes beyond the new EOF cannot confuse a prefix probe. */
          {
            size_t chunk_bytes = size - written;
            size_t step_bytes;
            sf2000_u32 count = fs->csize - sector_offset;
            size_t step = chunk_bytes / SF2000_STORAGE_SECTOR;

            if (chunk_bytes % SF2000_STORAGE_SECTOR != 0u)
              step++;
            if (step > count)
              step = count;
            if (step > SF2000_STORAGE_WRITE_CHUNK_SECTORS)
              step = SF2000_STORAGE_WRITE_CHUNK_SECTORS;
            /* The chunk is clamped to the cluster remainder and the staging
             * limit, so the payload handed to the helper must not exceed
             * what this chunk actually covers; the rest goes in later
             * iterations. */
            step_bytes = (size_t)step * SF2000_STORAGE_SECTOR;
            if (chunk_bytes > step_bytes)
              chunk_bytes = step_bytes;
            sf2000_retained_mark("nuttx-storage-write-sector",
                                 SF2000_RETAINED_KIND_BOOT,
                                 ((sf2000_u32)sector & 0x00ffffffu) |
                                 (cluster_index << 24));
            sf2000_watchdog_storage_begin((sf2000_u32)sector);
            result = sf2000_storage_write_chunk_verify(
              fs, (sf2000_u32)sector, (sf2000_u32)step,
              (const sf2000_u8 *)data + written, chunk_bytes);
            sf2000_watchdog_storage_end((sf2000_u32)sector, result);
            if (result != 0)
              {
                sf2000_retained_mark(result == -4 ?
                                       "nuttx-storage-write-verify" :
                                       "nuttx-storage-write-fail",
                                     SF2000_RETAINED_KIND_BOOT,
                                     ((sf2000_u32)sector & 0x00ffffffu) |
                                     ((sf2000_u32)result << 24));
                sf2000_storage_cache_reset();
                return result;
              }
            written += chunk_bytes;
            cluster_index += step;
            sector_offset += step;
          }
        }
      if (written >= size)
        break;
      {
        sf2000_u32 next;
        int next_result = sf2000_storage_fat_next(
          fs, cluster, &next, write_fat_scratch);

        if (next_result == 0)
          {
            cluster = next;
            continue;
          }
        if (next_result == 1)
          {
            /* End of chain with data remaining: allocate and link a fresh
             * cluster (used by create and by grow). */
            sf2000_u32 new_cluster = (sf2000_u32)sf2000_storage_alloc_cluster(
              fs, cluster + 1u, write_fat_scratch);

            if (new_cluster == 0u)
              {
                sf2000_retained_mark("nuttx-storage-write-full",
                                     SF2000_RETAINED_KIND_BOOT,
                                     needed_clusters);
                return -5;
              }
            if (sf2000_storage_fat_write(fs, cluster, new_cluster,
                                         write_fat_scratch) != 0)
              {
                sf2000_retained_mark("nuttx-storage-write-link",
                                     SF2000_RETAINED_KIND_BOOT, cluster);
                return -1;
              }
            cluster = new_cluster;
            continue;
          }
        sf2000_retained_mark("nuttx-storage-write-fat",
                             SF2000_RETAINED_KIND_BOOT,
                             cluster | ((sf2000_u32)next_result << 24));
        return -1;
      }
    }

  if (existing)
    {
      /* Update the directory-entry size field only when it changed.  The
       * entry sector is read fresh through the DMA engine so RAM holds the
       * current directory bytes: building it through the cache and patching
       * only the size via the alias fed stale RAM to the write DMA on run
       * 327 and emptied the bios/ directory. */
      if ((sf2000_u32)size != file_size)
        {
          sf2000_u8 *alias =
            (sf2000_u8 *)((uintptr_t)g_storage_write_dir_sector +
                          0x20000000u);
          sf2000_u32 size_word = (sf2000_u32)size;

          sf2000_watchdog_storage_begin(entry_sector);
          result = sf2000_sdio_read(fs->pdrv, g_storage_write_dir_sector,
                                    entry_sector, 1u);
          sf2000_watchdog_storage_end(entry_sector, result);
          if (result != 0)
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
    }
  else
    {
      /* Activate the new file: the directory entry is written last so a
       * crash before this point leaks only allocated clusters and never
       * exposes a partial file. */
      result = sf2000_storage_write_named_entry(
        fs, entry_sector, entry_offset, name, name_length, name83,
        SF2000_FAT_ATTR_ARCHIVE, first_cluster, (sf2000_u32)size,
        g_storage_write_dir_sector);
      if (result != 0)
        {
          sf2000_retained_mark("nuttx-storage-write-entry-fail",
                               SF2000_RETAINED_KIND_BOOT,
                               entry_sector | ((sf2000_u32)result << 24));
          sf2000_storage_cache_reset();
          return result;
        }
      sf2000_retained_mark("nuttx-storage-write-created",
                           SF2000_RETAINED_KIND_BOOT, first_cluster);
    }
  sf2000_storage_cache_reset();
  sf2000_retained_mark("nuttx-storage-write-ok", SF2000_RETAINED_KIND_BOOT,
                       (sf2000_u32)size);
  return 0;
#endif
}

/* Verified single-file write: every data sector is read back and compared
 * against the payload before the file is considered persisted (see
 * sf2000_storage_write_file_common). */
int sf2000_storage_write_file(const char *path, const void *data, size_t size)
{
  return sf2000_storage_write_file_common(path, data, size, 0);
}

/* Preallocate a file of the given size without writing the data sectors:
 * the ROM loader rewrites bootlog.txt from position 0 on the next boot, so
 * only the directory-entry size and a fully linked cluster chain matter.
 * This turns the ~2s 256KB zero-fill into a handful of FAT and directory
 * sector writes. */
int sf2000_storage_preallocate(const char *path, size_t size)
{
  return sf2000_storage_write_file_common(path, NULL, size, 1);
}

/* Create a single-level directory through the native FAT writer, used to
 * own the bootloader's working area (system/bootloader).  The parent
 * directory must already exist.  The ordering keeps an interrupted create
 * safe: the dot entries are persisted first, and the directory entry that
 * activates the new directory is written last.  Returns 0 when the
 * directory already exists or was created, -1 on error, -2 when a regular
 * file occupies the name, and -3 when the parent directory is missing. */
int sf2000_storage_mkdir(const char *path)
{
#if defined(SF2000_NUTTX_QEMU)
  (void)path;
  return -1;
#else
  static sf2000_u8 mkdir_scratch[SF2000_STORAGE_SECTOR]
    __attribute__((aligned(SF2000_STORAGE_SECTOR)));
  const struct sf2000_fatfs *fs;
  const char *fat_path;
  const char *slash = NULL;
  const char *name;
  size_t name_length;
  size_t parent_length;
  size_t i;
  char parent[SF2000_STORAGE_LFN_MAX + 1u];
  sf2000_u8 name83[11];
  char short_name[13];
  sf2000_u32 parent_cluster = 0u;
  sf2000_u32 entry_sector = 0u;
  sf2000_u32 entry_offset = 0u;
  sf2000_u32 child_cluster;
  sf2000_u32 child_size = 0u;
  sf2000_u8 attribute = 0u;
  sf2000_u32 first_sector;
  int dir_root = 0;
  int result;

  if (path == NULL)
    {
      return -1;
    }
  fat_path = sf2000_storage_fat_path(path);
  i = strlen(fat_path);
  while (i != 0u && fat_path[i - 1u] == '/')
    {
      i--;
    }
  if (i == 0u)
    {
      /* The card root already exists. */
      return 0;
    }
  for (i = 0u; fat_path[i] != '\0'; i++)
    {
      if (fat_path[i] == '/')
        {
          slash = &fat_path[i];
        }
    }
  parent_length = slash != NULL ? (size_t)(slash - fat_path) : 0u;
  if (parent_length > SF2000_STORAGE_LFN_MAX)
    {
      return -1;
    }
  memcpy(parent, fat_path, parent_length);
  parent[parent_length] = '\0';
  name = slash != NULL ? slash + 1u : fat_path;
  name_length = strlen(name);
  if (name_length == 0u ||
      sf2000_storage_make_short_name(name, name_length, name83) != 0)
    {
      return -1;
    }
  sf2000_mark_path("md", path);
  if (sf2000_storage_snapshot_fs(&fs) != 0)
    {
      sf2000_retained_mark("nuttx-storage-mkdir-mount",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      return -1;
    }
  if (sf2000_storage_resolve_directory(fs, parent, &parent_cluster,
                                       &dir_root) != 0)
    {
      sf2000_retained_mark("nuttx-storage-mkdir-parent",
                           SF2000_RETAINED_KIND_BOOT,
                           sf2000_storage_path_hash(parent));
      return -3;
    }
  if (sf2000_storage_find_component(
        fs, parent_cluster, dir_root, name, name_length, short_name,
        sizeof(short_name), &child_cluster, &attribute, &child_size, NULL,
        NULL) == 0)
    {
      /* The name is taken: a directory is fine, a regular file is not. */
      if ((attribute & SF2000_FAT_ATTR_DIRECTORY) != 0u)
        {
          return 0;
        }
      sf2000_retained_mark("nuttx-storage-mkdir-conflict",
                           SF2000_RETAINED_KIND_BOOT,
                           sf2000_storage_path_hash(name));
      return -2;
    }
  result = sf2000_storage_reserve_dir_slots(
    fs, parent_cluster, dir_root,
    1u + (sf2000_storage_lfn_needed(name, name_length) ?
          sf2000_storage_lfn_count(name_length) : 0u),
    &entry_sector, &entry_offset, mkdir_scratch);
  if (result == 0 && !(dir_root && fs->fs_type == 2u))
    {
      result = sf2000_storage_dir_extend(
        fs, parent_cluster, &entry_sector, &entry_offset, mkdir_scratch);
    }
  if (result != 1)
    {
      sf2000_retained_mark("nuttx-storage-mkdir-dirfull",
                           SF2000_RETAINED_KIND_BOOT,
                           ((sf2000_u32)dir_root << 24) | parent_cluster);
      return -1;
    }
  child_cluster = (sf2000_u32)sf2000_storage_alloc_cluster(
    fs, 2u, mkdir_scratch);
  if (child_cluster == 0u)
    {
      sf2000_retained_mark("nuttx-storage-mkdir-full",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      return -5;
    }
  /* Data first: zero the entire new cluster, then persist the '.' and '..'
   * dot entries.  A freshly allocated cluster can hold stale card data (a
   * freed cluster is not zeroed by every tool), and leftover bytes are
   * misread as directory entries by fsck (runs 332/333: "Expected a valid
   * '.' entry", "large number of bad entries", stale pgm.zip-style names
   * recovered from a previously used cluster).  Every sector of the new
   * cluster must be cleared, not just the first one: fsck walks the whole
   * cluster chain and reports any non-zero slot, and a directory that grows
   * past the first sector would otherwise inherit the stale bytes.  The
   * parent of the root is the root itself, which resolve_directory already
   * returned (dirbase on FAT32, 0 on FAT16/12). */
  first_sector = (sf2000_u32)((sf2000_u64)fs->database +
                              (sf2000_u64)(child_cluster - 2u) *
                              fs->csize);
  {
    sf2000_u32 zero_sector;
    sf2000_u32 target = first_sector;

    sf2000_watchdog_storage_begin(first_sector);
    result = 0;
    for (zero_sector = 0u; zero_sector < fs->csize; )
      {
        sf2000_u32 chunk = fs->csize - zero_sector;

        if (chunk > SF2000_STORAGE_WRITE_CHUNK_SECTORS)
          chunk = SF2000_STORAGE_WRITE_CHUNK_SECTORS;
        target = first_sector + zero_sector;
        sf2000_watchdog_storage_tick();
        /* Zero the whole chunk with one multi-block write plus one read-back
         * verify: per-sector zeroing cost ~3.9ms/sector, so a 64-sector
         * cluster took ~250ms on a fresh card (run 349). */
        result = sf2000_storage_write_chunk_verify(fs, target, chunk,
                                                   NULL, 0u);
        if (result != 0)
          {
            break;
          }
        zero_sector += chunk;
      }
    /* Report the failing sector (the last one attempted); target persists
     * past the loop, matching dir_extend's end call. */
    sf2000_watchdog_storage_end(target, result);
    if (result != 0)
      {
        /* The cluster is already FAT-allocated here, so failing leaves it
         * marked used with no directory entry (a lost cluster, cosmetic
         * versus the corruption it prevents); unwinding the FAT chain on
         * a card-write failure is not worth the added failure-path code. */
        sf2000_retained_mark("nuttx-storage-mkdir-zero",
                             SF2000_RETAINED_KIND_BOOT, first_sector);
        sf2000_storage_cache_reset();
        return result;
      }
  }
  {
    static const sf2000_u8 dot_name[11] =
      { '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };
    static const sf2000_u8 dotdot_name[11] =
      { '.', '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };

    result = sf2000_storage_write_dir_entry(
      fs, first_sector, 0u, dot_name, SF2000_FAT_ATTR_DIRECTORY,
      child_cluster, 0u, mkdir_scratch);
    if (result != 0)
      {
        sf2000_retained_mark("nuttx-storage-mkdir-dot",
                             SF2000_RETAINED_KIND_BOOT,
                             (sf2000_u32)result);
        return result;
      }
    {
      /* The '..' of a first-level directory points at the root, which is
       * stored as cluster 0 in FAT (not the FAT32 root cluster number 2):
       * fsck.fat rejects a '..' entry that names the root cluster itself
       * ("Invalid '..' entry in the second slot").  Deeper directories
       * point at their parent's cluster as usual. */
      sf2000_u32 dotdot_target =
        dir_root || (fs->fs_type == 3u && parent_cluster == fs->dirbase)
        ? 0u : parent_cluster;

      result = sf2000_storage_write_dir_entry(
        fs, first_sector, 32u, dotdot_name, SF2000_FAT_ATTR_DIRECTORY,
        dotdot_target, 0u, mkdir_scratch);
    }
    if (result != 0)
      {
        sf2000_retained_mark("nuttx-storage-mkdir-dotdot",
                             SF2000_RETAINED_KIND_BOOT,
                             (sf2000_u32)result);
        return result;
      }
  }
  /* Activate the new directory last. */
  result = sf2000_storage_write_named_entry(
    fs, entry_sector, entry_offset, name, name_length, name83,
    SF2000_FAT_ATTR_DIRECTORY, child_cluster, 0u, mkdir_scratch);
  if (result != 0)
    {
      sf2000_retained_mark("nuttx-storage-mkdir-entry",
                           SF2000_RETAINED_KIND_BOOT,
                           entry_sector | ((sf2000_u32)result << 24));
      sf2000_storage_cache_reset();
      return result;
    }
  sf2000_storage_cache_reset();
  sf2000_retained_mark("nuttx-storage-mkdir-ok",
                       SF2000_RETAINED_KIND_BOOT, child_cluster);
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
    if (result == 0 && *count == 0u)
      {
        /* A zero-entry listing of a directory that resolved to a valid
         * cluster is normally a stale controller/sector-cache read (the
         * first directory sector came back as an all-zero end marker) -
         * the same transient class the FAT walk already defends against
         * with a fresh retry.  This shows up on hardware as the explorer
         * flashing "directory empty" once when re-entering a parent
         * directory after visiting a child, then listing correctly on the
         * next attempt.  Drop every cached sector and re-list once from
         * the media; a genuinely empty directory costs one extra bounded
         * scan. */
        sf2000_storage_cache_reset();
        sf2000_retained_mark("nuttx-storage-relist",
                             SF2000_RETAINED_KIND_BOOT, 1u);
        result = sf2000_storage_list_directory_entries(
          fs, directory, root_directory, entries, capacity, count);
      }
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

        {
          /* Exercise file creation and chain growth against the emulated
           * card image: a brand-new file in the sf2000/ directory, and a
           * payload larger than the single-cluster NUTTX.CFG allocation so
           * the writer must allocate and link fresh clusters.  The manual
           * FAT writer runs unmodified under QEMU, so a success here
           * validates the create/grow paths the bootloader uses to persist
           * boot.cfg even when the file is absent or must grow. */
          static const char create_payload[] =
            "bootloader-create-test\n0123456789abcdef\n";
          static sf2000_u8 create_verify[64];
          static sf2000_u8 grow_payload[SF2000_STORAGE_SECTOR * 40u];
          static sf2000_u8 grow_verify[sizeof(grow_payload)];
          static sf2000_u8 grow_original[128];
          size_t create_size = 0u;
          size_t grow_size = 0u;
          size_t grow_original_size = 0u;
          unsigned int grow_index;
          sf2000_u32 create_status = 0u;
          sf2000_u32 grow_status = 0u;

          if (sf2000_storage_write_file(
                "/media/mmcblk0/sf2000/NEWFILE.TXT", create_payload,
                sizeof(create_payload) - 1u) == 0 &&
              sf2000_storage_read_file(
                "/media/mmcblk0/sf2000/NEWFILE.TXT", create_verify,
                sizeof(create_verify), &create_size) == 0 &&
              create_size == sizeof(create_payload) - 1u &&
              memcmp(create_verify, create_payload, create_size) == 0)
            {
              create_status = 1u;
            }
          else
            {
              create_status = 2u;
            }
          if (sf2000_storage_read_file(
                "/media/mmcblk0/sf2000/NUTTX.CFG", grow_original,
                sizeof(grow_original), &grow_original_size) == 0 &&
              grow_original_size >= 4u &&
              grow_original_size <= sizeof(grow_original))
            {
              for (grow_index = 0u; grow_index < sizeof(grow_payload);
                   grow_index++)
                {
                  grow_payload[grow_index] =
                    (sf2000_u8)('a' + (grow_index % 26u));
                }
              if (sf2000_storage_write_file(
                    "/media/mmcblk0/sf2000/NUTTX.CFG", grow_payload,
                    sizeof(grow_payload)) == 0 &&
                  sf2000_storage_read_file(
                    "/media/mmcblk0/sf2000/NUTTX.CFG", grow_verify,
                    sizeof(grow_verify), &grow_size) == 0 &&
                  grow_size == sizeof(grow_payload) &&
                  memcmp(grow_verify, grow_payload, grow_size) == 0)
                {
                  grow_status = 1u;
                }
              else
                {
                  grow_status = 2u;
                }
              /* Restore the original NUTTX.CFG content so the smoke's
               * later directory expectations still hold. */
              if (sf2000_storage_write_file(
                    "/media/mmcblk0/sf2000/NUTTX.CFG", grow_original,
                    grow_original_size) != 0)
                {
                  grow_status |= 0x100u;
                }
            }
          else
            {
              grow_status = 4u;
            }
          sf2000_retained_mark("nuttx-storage-test-create",
                               SF2000_RETAINED_KIND_BOOT, create_status);
          sf2000_retained_mark("nuttx-storage-test-grow",
                               SF2000_RETAINED_KIND_BOOT, grow_status);
        }

        {
          /* preallocate path (run 347): the bootloader creates the 256KB
           * bootlog.txt with sf2000_storage_preallocate so a first boot
           * after a card wipe no longer spends ~2s zero-filling the file.
           * Prealloc must (a) write a directory entry carrying the exact
           * final size and (b) fully link the FAT chain, even though no
           * data sectors are written.  Assert both: read the file back
           * (size must equal the requested size), then overwrite it with
           * a real payload and require a byte-exact round trip, which
           * fails if any cluster in the chain is unlinked. */
          static const size_t prealloc_size =
            (size_t)SF2000_STORAGE_SECTOR * 40u;
          static sf2000_u8 prealloc_read[SF2000_STORAGE_SECTOR * 40u];
          static sf2000_u8 prealloc_payload[SF2000_STORAGE_SECTOR * 40u];
          size_t prealloc_read_size = 0u;
          size_t prealloc_index;
          sf2000_u32 prealloc_status = 0u;

          if (sf2000_storage_preallocate(
                "/media/mmcblk0/sf2000/PREALLOC.TXT",
                prealloc_size) == 0 &&
              sf2000_storage_read_file(
                "/media/mmcblk0/sf2000/PREALLOC.TXT", prealloc_read,
                sizeof(prealloc_read), &prealloc_read_size) == 0 &&
              prealloc_read_size == prealloc_size)
            {
              for (prealloc_index = 0u;
                   prealloc_index < sizeof(prealloc_payload);
                   prealloc_index++)
                {
                  prealloc_payload[prealloc_index] =
                    (sf2000_u8)('p' + (prealloc_index % 26u));
                }
              if (sf2000_storage_write_file(
                    "/media/mmcblk0/sf2000/PREALLOC.TXT",
                    prealloc_payload,
                    sizeof(prealloc_payload)) == 0 &&
                  sf2000_storage_read_file(
                    "/media/mmcblk0/sf2000/PREALLOC.TXT",
                    prealloc_read, sizeof(prealloc_read),
                    &prealloc_read_size) == 0 &&
                  prealloc_read_size == prealloc_size &&
                  memcmp(prealloc_read, prealloc_payload,
                         sizeof(prealloc_payload)) == 0)
                {
                  prealloc_status = 1u;
                }
              else
                {
                  prealloc_status = 2u;
                }
            }
          else
            {
              prealloc_status = 3u;
            }
          sf2000_retained_mark("nuttx-storage-test-prealloc",
                               SF2000_RETAINED_KIND_BOOT, prealloc_status);
        }

        {
          /* mkdir regression (run 332): a freshly allocated directory
           * cluster can contain stale card data, because freed clusters are
           * not zeroed by every tool, and leftover bytes after the dot
           * entries are then misread as directory entries and reported as
           * corrupt files by fsck.  Plant 0xa5 garbage in the first free
           * cluster (the one the next mkdir will claim), create a
           * directory there, and require the created directory to be
           * clean: dot entries present and slot 2 an end marker.  Before
           * the fix, slot 2 retained the planted garbage and the check
           * failed. */
          static uint8_t mkdir_done;
          static sf2000_u8 mkdir_poison[SF2000_STORAGE_SECTOR]
            __attribute__((aligned(SF2000_STORAGE_SECTOR)));
          static sf2000_u8 mkdir_check[SF2000_STORAGE_SECTOR]
            __attribute__((aligned(SF2000_STORAGE_SECTOR)));
          sf2000_u32 mkdir_status = 0u;
          sf2000_u32 mkdir_parent_cluster = 0u;
          int mkdir_parent_root = 0;

          if (!mkdir_done)
            {
              sf2000_u32 poison_cluster = 0u;

              mkdir_done = 1u;
              for (poison_cluster = 2u; poison_cluster < fs->n_fatent;
                   poison_cluster++)
                {
                  sf2000_u32 poison_value = 0u;

                  if (sf2000_storage_fat_read_value(
                        fs, poison_cluster, &poison_value,
                        mkdir_check) != 0)
                    {
                      poison_cluster = fs->n_fatent;
                      break;
                    }
                  if (poison_value == 0u)
                    {
                      break;
                    }
                }
              if (poison_cluster < fs->n_fatent)
                {
                  sf2000_u8 *poison_alias =
                    (sf2000_u8 *)((uintptr_t)mkdir_poison + 0x20000000u);
                  sf2000_u32 poison_sector = fs->database +
                    (poison_cluster - 2u) * fs->csize;
                  int mkdir_result;

                  /* Poison only the first sector: that is where the dot
                   * entries land and where leftover garbage becomes corrupt
                   * entries; the end-marker invariant makes deeper sectors
                   * unreachable, and one sector keeps the marker budget
                   * small.  The coupling is deliberate: alloc_cluster takes
                   * the first free FAT entry, so the next mkdir claims
                   * exactly the cluster this test just poisoned. */
                  memset(poison_alias, 0xa5, SF2000_STORAGE_SECTOR);
                  sf2000_watchdog_storage_begin(poison_sector);
                  mkdir_result = sf2000_sdio_write(
                    fs->pdrv, mkdir_poison, poison_sector, 1u);
                  sf2000_watchdog_storage_end(poison_sector, mkdir_result);
                  if (mkdir_result == 0)
                    {
                      mkdir_result = sf2000_storage_mkdir(
                        "/media/mmcblk0/sf2000/BOOTDIR");
                      if (mkdir_result == 0)
                        {
                          sf2000_u32 check_cluster = 0u;
                          int check_root = 0;
                          int check_result = sf2000_storage_resolve_directory(
                            fs, "/media/mmcblk0/sf2000/BOOTDIR",
                            &check_cluster, &check_root);

                          if (check_result == 0 &&
                              check_cluster >= 2u &&
                              check_cluster < fs->n_fatent &&
                              sf2000_storage_read_sector(
                                fs, fs->database +
                                (check_cluster - 2u) * fs->csize,
                                mkdir_check) == 0 &&
                              mkdir_check[0] == '.' &&
                              /* Dot names are space-padded (0x20) as FAT
                               * requires; NUL padding made fsck report
                               * "Bad short file name (.)" (run 333). */
                              mkdir_check[1] == ' ' &&
                              mkdir_check[11] ==
                                SF2000_FAT_ATTR_DIRECTORY &&
                              mkdir_check[32] == '.' &&
                              mkdir_check[33] == '.' &&
                              mkdir_check[34] == ' ' &&
                              mkdir_check[43] ==
                                SF2000_FAT_ATTR_DIRECTORY &&
                              mkdir_check[64] == 0u &&
                              /* '..' points at the parent directory's
                               * cluster; here the parent is the sf2000
                               * subdirectory, so the cluster must match.
                               * (A root parent stores 0 instead.) */
                              sf2000_storage_resolve_directory(
                                fs, "/media/mmcblk0/sf2000",
                                &mkdir_parent_cluster,
                                &mkdir_parent_root) == 0 &&
                              (sf2000_storage_le16(mkdir_check + 52u) << 16 |
                               sf2000_storage_le16(mkdir_check + 58u)) ==
                                mkdir_parent_cluster)
                            {
                              mkdir_status = 1u;
                            }
                          else
                            {
                              mkdir_status = 4u;
                            }
                        }
                      else
                        {
                          mkdir_status = 2u;
                        }
                    }
                  else
                    {
                      mkdir_status = 3u;
                    }
                }
              sf2000_storage_cache_reset();
            }
          sf2000_retained_mark("nuttx-storage-test-mkdir",
                               SF2000_RETAINED_KIND_BOOT, mkdir_status);
        }

        /* Re-mark the root entry names last, immediately before the summary
         * marks: the QEMU progress dump is incremental and can skip mid-run
         * markers once the ring wraps, and these names are what the smoke
         * asserts.  The browser has already decoded them above, so this is
         * test-only duplicate traffic. */
        if (result == 0)
          {
            size_t path_index;

            for (path_index = 0u; path_index < *count; path_index++)
              {
                sf2000_mark_path("ex", entries[path_index].name);
              }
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
        /* The in-place rewrite result is asserted by the smoke but its
         * first emission sits mid-block where the stress/sector passes can
         * evict it from the retained ring; repeat it with the other durable
         * summary facts. */
        sf2000_retained_mark("nuttx-storage-test-write",
                             SF2000_RETAINED_KIND_BOOT, write_status);
#ifdef SF2000_NUTTX_STORAGE_COMPARE
        /* The per-read compare breadcrumbs can be evicted by the dump
         * window when the stress pass exceeds the model's per-second
         * progress budget; re-mark the durable aggregate result here with
         * the other summary facts. */
        sf2000_retained_mark("nuttx-storage-compare",
                             SF2000_RETAINED_KIND_BOOT,
                             g_storage_compare_match != 0u ? 1u : 0u);
#endif
        sf2000_retained_mark("nuttx-storage-backend",
                             SF2000_RETAINED_KIND_BOOT, 1u);
      }
#endif
    sf2000_retained_mark("nuttx-storage-backend",
                         SF2000_RETAINED_KIND_BOOT, 1u);
    sf2000_retained_mark("nuttx-explorer-directory",
                         SF2000_RETAINED_KIND_BOOT,
                         result == 0 ? (uint32_t)*count : 0u);
    return result;
  }
#endif
}
