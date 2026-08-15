/* SPDX-License-Identifier: MIT */

/*
 * Small pre-NuttX loader for the SF2000 ASD image.
 *
 * The stock boot ROM can load and enter an ASD payload, but it does not know
 * about the retained NuttX journal.  This loader therefore does the one job
 * which must happen before NuttX starts: recover the previous retained RAM
 * into the preallocated system/bootloader/bootlog.txt journal (falling
 * back to the SD-root bootlog.txt/log.txt on older cards).  It then copies
 * the raw NuttX image
 * to its linked address and enters it.
 *
 * This is deliberately freestanding and uses only the ROM FatFs/disk entry
 * points already used by the Linux loader.  It does not depend on HCRTOS or
 * on any NuttX headers.
 */

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned int usize;
typedef unsigned long uintptr;

#define UART_BASE 0xb8818600u
#define UART_THR 0
#define UART_LSR 5
#define UART_LSR_THRE 0x20u

#define KSEG0_BASE 0x80000000u
#define KSEG1_BASE 0xa0000000u
#define RAM_TOP 0x88000000u
#define ROM_F_MOUNT_ADDR 0x8101f044u
#define ROM_F_OPEN_ADDR 0x8101f0d4u
#define ROM_DISK_READ_ADDR 0x8101ffb4u
#define ROM_DISK_WRITE_ADDR 0x81020020u
#define ROM_CACHE_FLUSH_ADDR 0x810032f4u

#define LOG_SECTOR_SIZE 512u
#define LOG_LIMIT 262144u
#define LOG_BATCH_SECTORS 8u
#define FA_READ 0x01u
#define MOUNT_TRIES 8u

/* Keep the retained journal and the direct-handoff diagnostic block below
 * the vendor fastboot staging window (physical 0x07000000 and above). */
#define PROGRESS_ADDR 0xa6800000u
#define RAW_DIAG_ADDR 0xa6810000u
#define HANDOFF_DIAG_ADDR 0xa6820000u
#define PROGRESS_MAGIC 0x52504653u
#define PROGRESS_VERSION 1u
#define PROGRESS_ENTRIES 1024u
#define PROGRESS_NAME_LEN 32u
#define HANDOFF_STORE_ADDR 0xa7f00000u
#define HANDOFF_EXEC_ADDR 0xa7f00000u
#define IMAGE_DIAG_MAGIC 0x494d4744u
#define IMAGE_DIAG_LAST_FAILURE 8u
#define IMAGE_DIAG_LAST_ATTEMPT 20u
#define IMAGE_DIAG_SLOT_WORDS 12u
#define PROBE_DIAG_MAGIC 0x50424744u
#define PROBE_DIAG_SLOT 32u
#define BOOT_DIAG_MAGIC 0x42544744u
#define BOOT_DIAG_SLOT 44u
#define LOADER_CP0_SLOT 56u
/* The loader's BSS is overwritten when the embedded NuttX image is moved to
 * 0x80001000.  FatFs keeps a pointer to the object passed to f_mount, so the
 * mounted volume must live in retained high RAM for the whole NuttX session. */
#define HANDOFF_VENDOR_GP_ADDR 0xa7f01800u
#define HANDOFF_FATFS_ADDR 0xa7f02000u

/* UniFrog deliberately keeps its boot trace and exception record in the
 * final 4 KiB of RAM.  Recover those records before NuttX reuses RAM so a
 * chain-boot failure after the display comes up remains diagnosable on the
 * next boot even when UniFrog never mounted the card and wrote log.txt. */
#define UNIFROG_EXCEPTION_ADDR 0xa7fff700u
#define UNIFROG_TRACE_ADDR 0xa7fff780u
#define UNIFROG_ACTIVITY_ADDR 0xa7fffdc0u
#define UNIFROG_EXCEPTION_MAGIC 0x55464245u
#define UNIFROG_TRACE_MAGIC 0x55464254u
#define UNIFROG_TRACE_VERSION 1u
#define UNIFROG_TRACE_ENTRIES 64u
#define UNIFROG_ACTIVITY_MAGIC 0x55464241u
#define UNIFROG_ACTIVITY_VERSION 1u

#ifndef LOADER_BUILD_TAG
#define LOADER_BUILD_TAG "unknown"
#endif

typedef unsigned long long u64;

struct fatfs {
	u8 fs_type;
	u8 pdrv;
	u8 n_fats;
	u8 wflag;
	u8 fsi_flag;
	u8 reserved0;
	u16 id;
	u16 n_rootdir;
	u16 csize;
	void *lfnbuf;
	u8 *dirbuf;
	u32 last_clst;
	u32 free_clst;
	u32 cdir;
	u32 cdc_scl;
	u32 cdc_size;
	u32 cdc_ofs;
	u32 n_fatent;
	u32 fsize;
	u32 volbase;
	u32 fatbase;
	u32 dirbase;
	u32 database;
	u32 bitbase;
	u32 winsect;
	u8 win[LOG_SECTOR_SIZE];
};

struct ffobjid {
	struct fatfs *fs;
	u16 id;
	u8 attr;
	u8 stat;
	u32 sclust;
	u8 reserved0[4];
	u64 objsize;
	u32 n_cont;
	u32 n_frag;
	u32 c_scl;
	u32 c_size;
	u32 c_ofs;
	u8 reserved1[4];
};

struct fil {
	struct ffobjid obj;
	u8 flag;
	u8 err;
	u8 reserved0[6];
	u64 fptr;
	u32 clust;
	u32 sect;
	u32 dir_sect;
	u8 *dir_ptr;
	u8 buf[LOG_SECTOR_SIZE];
};

struct progress_entry {
	u32 seq;
	u32 kind;
	u32 value;
	u32 name_ptr;
	char name[PROGRESS_NAME_LEN];
};

struct progress_log {
	u32 magic;
	u32 version;
	u32 seq;
	u32 write_index;
	u32 wrapped;
	u32 reserved[3];
	struct progress_entry entries[PROGRESS_ENTRIES];
};

struct unifrog_trace_entry {
	u32 seq;
	u32 event;
	u32 arg0;
	u32 arg1;
	u32 arg2;
	u32 r05_state;
};

struct unifrog_trace {
	u32 magic;
	u32 version;
	u32 count;
	u32 dropped;
	struct unifrog_trace_entry entries[UNIFROG_TRACE_ENTRIES];
};

struct unifrog_activity {
	u32 magic;
	u32 version;
	u32 flags;
	u32 phase;
	u32 marker;
	u32 heartbeat;
	u32 detail0;
	u32 detail1;
	u32 count;
	u32 checksum;
};

typedef int (*rom_f_mount_fn)(struct fatfs *fs, const char *path, u8 opt);
typedef int (*rom_f_open_fn)(struct fil *fp, const char *path, u8 mode);
typedef int (*rom_disk_read_fn)(u8 pdrv, u8 *buff, u32 sector, u32 count);
typedef int (*rom_disk_write_fn)(u8 pdrv, const u8 *buff, u32 sector,
		 u32 count);
typedef void (*rom_cache_flush_fn)(void *addr, unsigned long len);

static rom_f_mount_fn const rom_f_mount =
	(rom_f_mount_fn)ROM_F_MOUNT_ADDR;
static rom_f_open_fn const rom_f_open = (rom_f_open_fn)ROM_F_OPEN_ADDR;
static rom_disk_read_fn const rom_disk_read =
	(rom_disk_read_fn)ROM_DISK_READ_ADDR;
static rom_disk_write_fn const rom_disk_write =
	(rom_disk_write_fn)ROM_DISK_WRITE_ADDR;
static rom_cache_flush_fn const rom_cache_flush =
	(rom_cache_flush_fn)ROM_CACHE_FLUSH_ADDR;

extern u8 __bss_start[];
extern u8 __bss_end[];
extern const u8 nuttx_payload_start[];
extern const u8 nuttx_payload_end[];
extern const u8 nuttx_payload_handoff_start[];
extern const u8 nuttx_payload_handoff_end[];

static struct fatfs * const log_fs =
	(struct fatfs *)(uintptr)HANDOFF_FATFS_ADDR;
static struct fil log_file;
/* A retained log is written before NuttX can service the UI.  Keep several
 * completed sectors together so a contiguous FAT run uses one ROM
 * disk_write transaction.  The file remains correct when fragmented: the
 * flush routine splits a batch at every non-contiguous LBA and falls back to
 * single-sector writes if a ROM rejects a multi-sector request. */
static u8 log_sector[LOG_SECTOR_SIZE * LOG_BATCH_SECTORS]
	__attribute__((aligned(LOG_SECTOR_SIZE)));
static u8 log_fat_sector[LOG_SECTOR_SIZE];
static u8 log_live_sector[LOG_SECTOR_SIZE];
static u32 log_fat_lba = 0xffffffffu;
static u32 log_cluster_index = 0xffffffffu;
static u32 log_cluster = 0xffffffffu;
static u32 log_batch_start = 0xffffffffu;
static u32 log_batch_count;
static u32 log_sector_index = 0xffffffffu;
static u32 log_pos;
static u32 log_limit;
static u32 log_wrapped;
static int log_ready;
static int log_tried;
static volatile struct progress_log * const progress_log =
	(volatile struct progress_log *)PROGRESS_ADDR;

static volatile u32 * const loader_diag =
	(volatile u32 *)HANDOFF_DIAG_ADDR;

static void uart_putc(char ch)
{
	volatile u8 *uart = (volatile u8 *)UART_BASE;
	unsigned int timeout = 100000;

	if (ch == '\n')
		uart_putc('\r');
	while (timeout-- != 0 && (uart[UART_LSR] & UART_LSR_THRE) == 0)
		;
	uart[UART_THR] = (u8)ch;
}

static void uart_puts(const char *s)
{
	while (*s != '\0')
		uart_putc(*s++);
}

static void uart_hex(u32 value)
{
	static const char digits[] = "0123456789abcdef";
	int shift;

	uart_puts("0x");
	for (shift = 28; shift >= 0; shift -= 4)
		uart_putc(digits[(value >> shift) & 0xfu]);
}

static u32 le16(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8);
}

static u32 le32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) |
		((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int rom_word_present(u32 value)
{
	return value != 0 && value != 0xffffffffu;
}

static int rom_call_present(u32 address)
{
	return rom_word_present(*(volatile u32 *)address);
}

static void zero_memory(u8 *memory, usize size)
{
	u32 i;

	for (i = 0; i < size; i++)
		memory[i] = 0;
}

static void zero_sector(u8 *sector)
{
	zero_memory(sector, LOG_SECTOR_SIZE);
}

static void loader_delay(void)
{
	volatile u32 i;

	/* A quick powercycle can leave the card controller between the stock
	 * loader's final read and the next f_mount call.  This delay is used only
	 * after a failed mount, so the normal boot path is unchanged. */
	for (i = 0; i < 12000000u; i++)
		__asm__ volatile ("nop");
}

static int log_fat_next(u32 cluster, u32 *next)
{
	u32 fat_offset;
	u32 fat_lba;
	u32 offset;
	u32 value;

	if (cluster < 2 || cluster >= log_fs->n_fatent)
		return -1;

	if (log_fs->fs_type == 3) {
		fat_offset = cluster * 4u;
		fat_lba = log_fs->fatbase + fat_offset / LOG_SECTOR_SIZE;
		offset = fat_offset % LOG_SECTOR_SIZE;
		if (fat_lba != log_fat_lba) {
			if (rom_disk_read(log_fs->pdrv, log_fat_sector,
					fat_lba, 1) != 0)
				return -1;
			log_fat_lba = fat_lba;
		}
		value = le32(log_fat_sector + offset) & 0x0fffffffu;
		if (value >= 0x0ffffff8u)
			return 1;
		*next = value;
		return 0;
	}

	if (log_fs->fs_type == 2) {
		fat_offset = cluster * 2u;
		fat_lba = log_fs->fatbase + fat_offset / LOG_SECTOR_SIZE;
		offset = fat_offset % LOG_SECTOR_SIZE;
		if (fat_lba != log_fat_lba) {
			if (rom_disk_read(log_fs->pdrv, log_fat_sector,
					fat_lba, 1) != 0)
				return -1;
			log_fat_lba = fat_lba;
		}
		value = le16(log_fat_sector + offset);
		if (value >= 0xfff8u)
			return 1;
		*next = value;
		return 0;
	}

	return -1;
}

static int log_file_lba(u32 file_sector, u32 *lba)
{
	u32 cluster = log_file.obj.sclust;
	u32 cluster_index;
	u32 sector_in_cluster;
	u32 walked;

	if (log_fs->csize == 0 || cluster < 2)
		return -1;

	cluster_index = file_sector / log_fs->csize;
	sector_in_cluster = file_sector % log_fs->csize;
	/* Most callers walk the log forwards one sector at a time.  Preserve the
	 * last FAT-chain position so a large retained dump is O(sectors), rather
	 * than traversing the chain from the first cluster for every sector.  A
	 * backwards lookup (the previous-live-sector probe at mount is one) simply
	 * restarts from the file start. */
	if (log_cluster_index != 0xffffffffu &&
		cluster_index >= log_cluster_index && log_cluster >= 2u) {
		cluster = log_cluster;
		walked = log_cluster_index;
	} else {
		walked = 0u;
	}
	while (walked < cluster_index) {
		u32 next = 0;
		int ret = log_fat_next(cluster, &next);

		if (ret != 0)
			return -1;
		cluster = next;
		walked++;
	}

	if (cluster < 2 || cluster >= log_fs->n_fatent)
		return -1;
	log_cluster_index = cluster_index;
	log_cluster = cluster;
	*lba = log_fs->database + (cluster - 2u) * log_fs->csize +
		sector_in_cluster;
	return 0;
}

static void bootlog_flush_batch(void)
{
	u32 completed = 0u;

	if (!log_ready || log_batch_start == 0xffffffffu ||
		log_batch_count == 0u)
		return;

	while (completed < log_batch_count) {
		u32 lba;
		u32 run = 1u;
		u32 i;
		int result;

		if (log_file_lba(log_batch_start + completed, &lba) != 0)
			break;
		while (completed + run < log_batch_count) {
			u32 next_lba;

			if (log_file_lba(log_batch_start + completed + run,
					&next_lba) != 0 || next_lba != lba + run)
				break;
			run++;
		}
		if (rom_call_present(ROM_CACHE_FLUSH_ADDR)) {
			/* Keep the per-sector flush contract used by the proven single
			 * sector path; only the SD command is coalesced. */
			for (i = 0u; i < run; i++)
				rom_cache_flush(log_sector +
					(i + completed) * LOG_SECTOR_SIZE,
					LOG_SECTOR_SIZE);
		}
		result = rom_disk_write(log_fs->pdrv,
			log_sector + completed * LOG_SECTOR_SIZE, lba, run);
		if (result != 0 && run > 1u) {
			/* A few early ROMs implemented only the count=1 subset of the
			 * FatFs ABI.  Preserve their behavior without sacrificing the
			 * fast path on ROMs which support a real multi-sector write. */
			for (i = 0u; i < run; i++)
				(void)rom_disk_write(log_fs->pdrv,
					log_sector + (completed + i) * LOG_SECTOR_SIZE,
					lba + i, 1u);
		}
		completed += run;
	}

	log_batch_start = 0xffffffffu;
	log_batch_count = 0u;
}

static void bootlog_finalize_sector(void)
{
	u32 off;

	if (!log_ready || log_sector_index == 0xffffffffu)
		return;
	if (log_batch_start == 0xffffffffu ||
		log_sector_index != log_batch_start + log_batch_count) {
		if (log_batch_start != 0xffffffffu)
			bootlog_flush_batch();
		log_batch_start = log_sector_index;
		log_batch_count = 0u;
	}
	off = log_pos % LOG_SECTOR_SIZE;
	if (off != 0u)
		log_sector[(log_sector_index - log_batch_start) *
			LOG_SECTOR_SIZE + off] = 0;
	log_batch_count++;
	log_sector_index = 0xffffffffu;
}

static void bootlog_flush_current(void)
{
	bootlog_finalize_sector();
	bootlog_flush_batch();
}

static void bootlog_open_sector(u32 sector_index)
{
	if (sector_index == log_sector_index)
		return;
	bootlog_finalize_sector();
	if (log_batch_start == 0xffffffffu)
		log_batch_start = sector_index;
	if (sector_index != log_batch_start + log_batch_count ||
		log_batch_count >= LOG_BATCH_SECTORS) {
		bootlog_flush_batch();
		log_batch_start = sector_index;
	}
	zero_sector(log_sector + log_batch_count * LOG_SECTOR_SIZE);
	log_sector_index = sector_index;
}

static void bootlog_putc(char ch)
{
	u32 off;

	if (!log_ready)
		return;
	if (log_pos >= log_limit)
		{
			/* The log file is full: wrap to the start so the newest
			 * session's dump (the boot after an OS hang) always lands in
			 * the file instead of being silently dropped.  The oldest
			 * session is overwritten.  The marker below is written at the
			 * wrap point itself (log_pos is already reset, so it lands at
			 * the start of the new session) and tells a reader of the file
			 * where a session was lost. */
			static const char wrapped_marker[] =
				"\n*** log wrapped, oldest session overwritten ***\n";
			u32 k;

			bootlog_flush_current();
			log_pos = 0u;
			log_wrapped = 1u;
			for (k = 0u; k < sizeof(wrapped_marker) - 1u; k++)
				bootlog_putc(wrapped_marker[k]);
		}
	bootlog_open_sector(log_pos / LOG_SECTOR_SIZE);
	off = log_pos % LOG_SECTOR_SIZE;
	log_sector[(log_sector_index - log_batch_start) * LOG_SECTOR_SIZE + off] =
		(u8)ch;
	log_pos++;
	if (log_pos % LOG_SECTOR_SIZE == 0) {
		bootlog_finalize_sector();
		if (log_batch_count >= LOG_BATCH_SECTORS)
			bootlog_flush_batch();
	} else if (off + 1u < LOG_SECTOR_SIZE) {
		log_sector[(log_sector_index - log_batch_start) *
			LOG_SECTOR_SIZE + off + 1u] = 0;
	}
}

static void bootlog_flush(void)
{
	u32 off;

	if (!log_ready)
		return;
	/* A flush is also a journal checkpoint.  Finish the current sector with
	 * NUL padding before writing it, so a later checkpoint starts at a new
	 * sector instead of re-opening and zeroing the sector just persisted. */
	while (log_sector_index != 0xffffffffu && log_pos < log_limit &&
		log_pos % LOG_SECTOR_SIZE != 0u) {
		off = log_pos % LOG_SECTOR_SIZE;
		log_sector[(log_sector_index - log_batch_start) *
			LOG_SECTOR_SIZE + off] = 0;
		log_pos++;
	}
	bootlog_flush_current();
}

static void bootlog_puts(const char *s)
{
	while (*s != '\0')
		bootlog_putc(*s++);
}

static void bootlog_hex(u32 value)
{
	static const char digits[] = "0123456789abcdef";
	int shift;

	bootlog_puts("0x");
	for (shift = 28; shift >= 0; shift -= 4)
		bootlog_putc(digits[(value >> shift) & 0xfu]);
}

static void progress_reset(void)
{
	u32 i;

	progress_log->magic = PROGRESS_MAGIC;
	progress_log->version = PROGRESS_VERSION;
	progress_log->seq = 0;
	progress_log->write_index = 0;
	progress_log->wrapped = 0;
	for (i = 0; i < PROGRESS_ENTRIES; i++) {
		progress_log->entries[i].seq = 0;
		progress_log->entries[i].kind = 0;
		progress_log->entries[i].value = 0;
		progress_log->entries[i].name_ptr = 0;
		progress_log->entries[i].name[0] = '\0';
	}
}

static void bootlog_dump_raw_diag(void)
{
	volatile u32 *diag = (volatile u32 *)RAW_DIAG_ADDR;
	u32 i;

	bootlog_puts("raw diag addr=");
	bootlog_hex(RAW_DIAG_ADDR);
	for (i = 0; i < 32; i++) {
		bootlog_puts(" w");
		bootlog_hex(i);
		bootlog_puts("=");
		bootlog_hex(diag[i]);
	}
	bootlog_puts("\n");

	/* The normal journal can wrap while a large ASD is being read.  These
	 * fixed records retain the last failure and the last attempt independently
	 * of that ring, so storage failures and post-handoff freezes remain
	 * diagnosable after any number of retries. */
	for (i = 0; i < 2u; i++) {
		u32 base = i == 0u ? IMAGE_DIAG_LAST_FAILURE : IMAGE_DIAG_LAST_ATTEMPT;
		const char *label = i == 0u ? "last-failure" : "last-attempt";
		u32 magic = ((volatile u32 *)RAW_DIAG_ADDR)[base];
		volatile u32 *record = ((volatile u32 *)RAW_DIAG_ADDR) + base;

		bootlog_puts("image diag ");
		bootlog_puts(label);
		bootlog_puts(" magic=");
		bootlog_hex(magic);
		if (magic != IMAGE_DIAG_MAGIC) {
			bootlog_puts(" invalid\n");
			continue;
		}
		bootlog_puts(" attempt=");
		bootlog_hex(record[1]);
		bootlog_puts(" path_hash=");
		bootlog_hex(record[2]);
		bootlog_puts(" mode=");
		bootlog_hex(record[3]);
		bootlog_puts(" phase=");
		bootlog_hex(record[4]);
		bootlog_puts(" value=");
		bootlog_hex(record[5]);
		bootlog_puts(" detail=");
		bootlog_hex(record[6]);
		bootlog_puts(" file_size=");
		bootlog_hex(record[7]);
		bootlog_puts(" prefix=");
		bootlog_hex(record[8]);
		bootlog_puts(" payload=");
		bootlog_hex(record[9]);
		bootlog_puts(" destination=");
		bootlog_hex(record[10]);
		bootlog_puts(" vendor_gp=");
		bootlog_hex(record[11]);
		bootlog_puts("\n");
	}

	/* Durable OS-image classification record: survives journal wraps and
	 * Linux marker floods, so the probe decision that gated (or skipped) the
	 * boot confirmation is always recoverable on the next session. */
	{
		volatile u32 *probe = ((volatile u32 *)RAW_DIAG_ADDR) + PROBE_DIAG_SLOT;		bootlog_puts(" probe diag magic=");
		bootlog_hex(probe[0]);
		if (probe[0] == PROBE_DIAG_MAGIC) {
			bootlog_puts(" seq=");
			bootlog_hex(probe[1]);
			bootlog_puts(" path_hash=");
			bootlog_hex(probe[2]);
			bootlog_puts(" result=");
			bootlog_hex(probe[3]);
			bootlog_puts(" flags=");
			bootlog_hex(probe[4]);
		}
		bootlog_puts("\n");
	}

	/* Durable boot-phase timing record: the previous boot's cold/warm
	 * split (loader CP0 entry/handoff counts, NuttX config/menu elapsed)
	 * survives journal wraps and marker floods, so every bootlog shows
	 * the last session's phase timings regardless of how much storage
	 * activity wrapped the ring. */
	{
		volatile u32 *boot = ((volatile u32 *)RAW_DIAG_ADDR) + BOOT_DIAG_SLOT;
		bootlog_puts("boot diag magic=");
		bootlog_hex(boot[0]);
		if (boot[0] == BOOT_DIAG_MAGIC) {
			bootlog_puts(" seq=");
			bootlog_hex(boot[1]);
			bootlog_puts(" loader_entry_cp0=");
			bootlog_hex(boot[2]);
			bootlog_puts(" loader_handoff_cp0=");
			bootlog_hex(boot[3]);
			bootlog_puts(" config_ms=");
			bootlog_hex(boot[4]);
			bootlog_puts(" menu_ms=");
			bootlog_hex(boot[5]);
			bootlog_puts(" mount_ms=");
			bootlog_hex(boot[7]);
			bootlog_puts(" tick0=");
			bootlog_hex(boot[8]);
			bootlog_puts(" list_ms=");
			bootlog_hex(boot[9]);
			bootlog_puts(" draw_ms=");
			bootlog_hex(boot[10]);
			bootlog_puts(" flags=");
			bootlog_hex(boot[6]);
		}
		bootlog_puts("\n");
	}

	diag = (volatile u32 *)HANDOFF_DIAG_ADDR;
	bootlog_puts("handoff diag addr=");
	bootlog_hex(HANDOFF_DIAG_ADDR);
	/* The direct-boot stub records its source and reserved handoff ranges in
	 * the extended portion of this diagnostic block.  Keep those fields in the
	 * retained power-cycle log; the QEMU ownership oracle checks the same
	 * values. */
	for (i = 0; i < 128; i++) {
		bootlog_puts(" w");
		bootlog_hex(i);
		bootlog_puts("=");
		bootlog_hex(diag[i]);
	}
	bootlog_puts("\n");
	bootlog_puts("handoff stages");
	bootlog_puts(" LINX=");
	bootlog_hex(diag[0xc0u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0xc4u / sizeof(u32)]);
	bootlog_puts(" LJAL=");
	bootlog_hex(diag[0xd0u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0xd4u / sizeof(u32)]);
	bootlog_puts(" LWRP=");
	bootlog_hex(diag[0x120u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0x124u / sizeof(u32)]);
	bootlog_puts(" LWCF=");
	bootlog_hex(diag[0x128u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0x12cu / sizeof(u32)]);
	bootlog_puts(" LCRT=");
	bootlog_hex(diag[0xf0u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0xf4u / sizeof(u32)]);
	bootlog_puts(" LLOG=");
	bootlog_hex(diag[0xf8u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0xfcu / sizeof(u32)]);
	bootlog_puts(" LELF=");
	bootlog_hex(diag[0x100u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0x104u / sizeof(u32)]);
	bootlog_puts(" LMAP=");
	bootlog_hex(diag[0x108u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0x10cu / sizeof(u32)]);
	bootlog_puts(" LJMP=");
	bootlog_hex(diag[0x110u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0x114u / sizeof(u32)]);
	bootlog_puts(" LDTB=");
	bootlog_hex(diag[0x118u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0x11cu / sizeof(u32)]);
	bootlog_puts(" RMNT=");
	bootlog_hex(diag[0x144u / sizeof(u32)]);
	bootlog_puts("/");
	bootlog_hex(diag[0x140u / sizeof(u32)]);
	bootlog_puts("\n");
}

static void bootlog_dump_entry(volatile struct progress_entry *entry)
{
	u32 i;

	if (entry->seq == 0)
		return;
	bootlog_puts("progress seq=");
	bootlog_hex(entry->seq);
	bootlog_puts(" kind=");
	bootlog_hex(entry->kind);
	bootlog_puts(" value=");
	bootlog_hex(entry->value);
	bootlog_puts(" name=");
	for (i = 0; i < PROGRESS_NAME_LEN && entry->name[i] != '\0'; i++)
		bootlog_putc(entry->name[i]);
	bootlog_puts(" ptr=");
	bootlog_hex(entry->name_ptr);
	bootlog_puts("\n");
}

static void bootlog_dump_previous_progress(void)
{
	u32 i;
	u32 count;
	u32 start;

	bootlog_puts("progress raw addr=");
	bootlog_hex(PROGRESS_ADDR);
	bootlog_puts(" magic=");
	bootlog_hex(progress_log->magic);
	bootlog_puts(" version=");
	bootlog_hex(progress_log->version);
	bootlog_puts(" seq=");
	bootlog_hex(progress_log->seq);
	bootlog_puts(" write=");
	bootlog_hex(progress_log->write_index);
	bootlog_puts(" wrapped=");
	bootlog_hex(progress_log->wrapped);
	bootlog_puts("\n");
	bootlog_dump_raw_diag();

	if (progress_log->version != PROGRESS_VERSION ||
		progress_log->seq == 0 ||
		progress_log->write_index > PROGRESS_ENTRIES ||
		progress_log->wrapped > 1)
		return;

	count = progress_log->wrapped ? PROGRESS_ENTRIES :
		progress_log->write_index;
	start = progress_log->wrapped ? progress_log->write_index : 0;
	if (start >= PROGRESS_ENTRIES)
		start = 0;
	for (i = 0; i < count; i++)
		bootlog_dump_entry(&progress_log->entries[
			(start + i) % PROGRESS_ENTRIES]);
}

/* The Linux loader keeps its own progress journal at physical 0x07a00000.
 * Dump it after the NuttX journal so a failed Linux handoff reveals exactly
 * how far the incoming loader ran before it stopped. */
#define LINUX_PROGRESS_ADDR 0xa7a00000u
#define LINUX_PROGRESS_MAGIC 0x52504653u

static void bootlog_dump_linux_progress(void)
{
	volatile struct progress_log *linux_log =
		(volatile struct progress_log *)LINUX_PROGRESS_ADDR;
	u32 i;
	u32 count;
	u32 start;

	bootlog_puts("linux progress raw addr=");
	bootlog_hex(LINUX_PROGRESS_ADDR);
	bootlog_puts(" magic=");
	bootlog_hex(linux_log->magic);
	bootlog_puts(" version=");
	bootlog_hex(linux_log->version);
	bootlog_puts(" seq=");
	bootlog_hex(linux_log->seq);
	bootlog_puts(" write=");
	bootlog_hex(linux_log->write_index);
	bootlog_puts(" wrapped=");
	bootlog_hex(linux_log->wrapped);
	bootlog_puts("\n");
	if (linux_log->magic != LINUX_PROGRESS_MAGIC ||
		linux_log->version != PROGRESS_VERSION ||
		linux_log->seq == 0 ||
		linux_log->write_index > PROGRESS_ENTRIES ||
		linux_log->wrapped > 1)
		return;
	count = linux_log->wrapped ? PROGRESS_ENTRIES :
		linux_log->write_index;
	start = linux_log->wrapped ? linux_log->write_index : 0;
	if (start >= PROGRESS_ENTRIES)
		start = 0;
	for (i = 0; i < count; i++)
		bootlog_dump_entry(&linux_log->entries[
			(start + i) % PROGRESS_ENTRIES]);
}

static const char *unifrog_trace_name(u32 event)
{
	switch (event) {
	case 1u: return "fastboot.stub.backlight_off";
	case 10u: return "fastboot.stage1.start";
	case 11u: return "fastboot.stage1.backlight_off";
	case 12u: return "fastboot.stage1.mount_result";
	case 13u: return "fastboot.stage1.handoff_result";
	case 14u: return "fastboot.stage1.load_start";
	case 15u: return "fastboot.stage1.load_done";
	case 16u: return "fastboot.stage1.asd_start";
	case 17u: return "fastboot.stage1.asd_done";
	case 18u: return "fastboot.stage1.jump";
	case 19u: return "fastboot.stage1.fail";
	case 100u: return "unifrog.main.start";
	case 101u: return "unifrog.app_main.start";
	case 102u: return "unifrog.module_init.begin";
	case 103u: return "unifrog.module_init.done";
	case 104u: return "unifrog.frontend_thread.start";
	case 105u: return "unifrog.board_init.begin";
	case 106u: return "unifrog.board_init.done";
	case 107u: return "unifrog.storage.done";
	case 108u: return "unifrog.log_reset.done";
	case 109u: return "unifrog.frontend.begin";
	case 110u: return "unifrog.fb_open.begin";
	case 111u: return "unifrog.fb_clear.done";
	case 112u: return "unifrog.boot_logo.done";
	case 113u: return "unifrog.native.begin";
	case 114u: return "unifrog.dirs.done";
	case 115u: return "unifrog.settings.done";
	case 116u: return "unifrog.theme.done";
	case 117u: return "unifrog.input.done";
	case 118u: return "unifrog.boot_ok.done";
	case 119u: return "unifrog.ui_open.done";
	case 120u: return "unifrog.launch.done";
	case 121u: return "unifrog.loop.begin";
	case 122u: return "unifrog.loop.done";
	case 123u: return "unifrog.ui.begin";
	case 124u: return "unifrog.ge_fill.done";
	case 125u: return "unifrog.ge_sync.done";
	case 126u: return "unifrog.ui_present.begin";
	case 127u: return "unifrog.ui_present.done";
	case 128u: return "unifrog.input.local_done";
	case 129u: return "unifrog.input.wireless_done";
	case 130u: return "unifrog.input.clear_done";
	case 131u: return "unifrog.boot_ok.begin";
	case 132u: return "unifrog.boot_ok.write_done";
	case 133u: return "unifrog.ui_open.begin";
	case 134u: return "unifrog.ui_fill.done";
	case 135u: return "unifrog.ge_open.done";
	case 136u: return "unifrog.ge_fill.setup";
	case 137u: return "unifrog.ge_state.done";
	case 138u: return "unifrog.ge_submit.begin";
	case 139u: return "unifrog.ge_submit.done";
	case 140u: return "unifrog.ge_clock";
	/* Disposable vanilla-v0.5.2 GE diagnostic events.  Keep these
	 * deliberately outside the established 100-140 trace ABI. */
	case 150u: return "unifrog.ge_open.begin";
	case 151u: return "unifrog.ge_open.done";
	case 152u: return "unifrog.ge_clock.before";
	case 153u: return "unifrog.ge_clock.after";
	case 154u: return "unifrog.ui_open.begin";
	case 155u: return "unifrog.ui_open.done";
	case 156u: return "unifrog.native.begin";
	case 157u: return "unifrog.dirs.done";
	case 158u: return "unifrog.settings.done";
	case 159u: return "unifrog.theme.done";
	case 160u: return "unifrog.input.done";
	case 161u: return "unifrog.boot_ok.begin";
	case 162u: return "unifrog.boot_ok.write_done";
	case 163u: return "unifrog.ui_call.begin";
	case 164u: return "unifrog.ui_call.done";
	/* Per-module init progress (SDK module.c diagnostic marks).  The module
	 * name is packed into arg1/arg2 as up to 8 ASCII characters. */
	case 170u: return "unifrog.module.enter";
	case 171u: return "unifrog.module.done";
	/* hcRTOS SDK driver init trace events (boot_trace.h). */
	case 200u: return "sdk.pwm.probe_begin";
	case 201u: return "sdk.pwm.pinmux_active";
	case 202u: return "sdk.pwm.register_done";
	case 210u: return "sdk.backlight.probe_begin";
	case 211u: return "sdk.backlight.default_off";
	case 212u: return "sdk.backlight.pwm_duty";
	case 213u: return "sdk.backlight.gpio_status";
	case 214u: return "sdk.backlight.write";
	case 220u: return "sdk.lcd.probe_begin";
	case 221u: return "sdk.lcd.display_begin";
	case 222u: return "sdk.lcd.reset_done";
	case 223u: return "sdk.lcd.panel_probe_done";
	case 224u: return "sdk.lcd.init_seq_done";
	case 225u: return "sdk.lcd.dispon";
	case 226u: return "sdk.lcd.rgb_on";
	case 240u: return "sdk.fb.probe_begin";
	case 241u: return "sdk.fb.alloc_done";
	case 242u: return "sdk.fb.register_done";
	case 243u: return "sdk.fb.gma_off";
	default: return "unknown";
	}
}

static u32 unifrog_checksum_mix(u32 checksum, u32 value)
{
	return checksum ^ (value + 0x9e3779b9u +
		(checksum << 6) + (checksum >> 2));
}

static u32 unifrog_activity_checksum(
	volatile const struct unifrog_activity *activity)
{
	u32 checksum = 0x41435456u;

	checksum = unifrog_checksum_mix(checksum, activity->magic);
	checksum = unifrog_checksum_mix(checksum, activity->version);
	checksum = unifrog_checksum_mix(checksum, activity->flags);
	checksum = unifrog_checksum_mix(checksum, activity->phase);
	checksum = unifrog_checksum_mix(checksum, activity->marker);
	checksum = unifrog_checksum_mix(checksum, activity->heartbeat);
	checksum = unifrog_checksum_mix(checksum, activity->detail0);
	checksum = unifrog_checksum_mix(checksum, activity->detail1);
	checksum = unifrog_checksum_mix(checksum, activity->count);
	return checksum;
}

static void bootlog_dump_unifrog_state(void)
{
	volatile struct unifrog_trace *trace =
		(volatile struct unifrog_trace *)UNIFROG_TRACE_ADDR;
	volatile struct unifrog_activity *activity =
		(volatile struct unifrog_activity *)UNIFROG_ACTIVITY_ADDR;
	volatile u32 *exception = (volatile u32 *)UNIFROG_EXCEPTION_ADDR;
	u32 activity_checksum;
	u32 count;
	u32 i;

	bootlog_puts("unifrog exception magic=");
	bootlog_hex(exception[0]);
	if (exception[0] == UNIFROG_EXCEPTION_MAGIC) {
		bootlog_puts(" version=");
		bootlog_hex(exception[1]);
		bootlog_puts(" cause=");
		bootlog_hex(exception[2]);
		bootlog_puts(" epc=");
		bootlog_hex(exception[3]);
		bootlog_puts(" badvaddr=");
		bootlog_hex(exception[4]);
		bootlog_puts(" ra=");
		bootlog_hex(exception[5]);
		bootlog_puts(" count=");
		bootlog_hex(exception[6]);
		bootlog_puts(" status=");
		bootlog_hex(exception[7]);
		bootlog_puts(" sp=");
		bootlog_hex(exception[8]);
		bootlog_puts(" task=");
		bootlog_hex(exception[9]);
		bootlog_puts(" phase=");
		bootlog_hex(exception[11]);
		bootlog_puts(" marker=");
		bootlog_hex(exception[12]);
	}
	bootlog_puts("\n");

	activity_checksum = unifrog_activity_checksum(activity);
	bootlog_puts("unifrog activity magic=");
	bootlog_hex(activity->magic);
	bootlog_puts(" version=");
	bootlog_hex(activity->version);
	bootlog_puts(" flags=");
	bootlog_hex(activity->flags);
	bootlog_puts(" phase=");
	bootlog_hex(activity->phase);
	bootlog_puts(" marker=");
	bootlog_hex(activity->marker);
	bootlog_puts(" heartbeat=");
	bootlog_hex(activity->heartbeat);
	bootlog_puts(" detail0=");
	bootlog_hex(activity->detail0);
	bootlog_puts(" detail1=");
	bootlog_hex(activity->detail1);
	bootlog_puts(" count=");
	bootlog_hex(activity->count);
	bootlog_puts(" checksum=");
	bootlog_hex(activity->checksum);
	bootlog_puts(" expected=");
	bootlog_hex(activity_checksum);
	bootlog_puts(" valid=");
	bootlog_hex(activity->magic == UNIFROG_ACTIVITY_MAGIC &&
		activity->version == UNIFROG_ACTIVITY_VERSION &&
		activity->checksum == activity_checksum ? 1u : 0u);
	bootlog_puts("\n");

	bootlog_puts("unifrog trace addr=");
	bootlog_hex(UNIFROG_TRACE_ADDR);
	bootlog_puts(" magic=");
	bootlog_hex(trace->magic);
	bootlog_puts(" version=");
	bootlog_hex(trace->version);
	bootlog_puts(" count=");
	bootlog_hex(trace->count);
	bootlog_puts(" dropped=");
	bootlog_hex(trace->dropped);
	bootlog_puts("\n");
	if (trace->magic != UNIFROG_TRACE_MAGIC ||
		trace->version != UNIFROG_TRACE_VERSION)
		return;
	count = trace->count;
	if (count > UNIFROG_TRACE_ENTRIES)
		count = UNIFROG_TRACE_ENTRIES;
	for (i = 0; i < count; i++) {
		volatile struct unifrog_trace_entry *entry = &trace->entries[i];

		bootlog_puts("unifrog trace seq=");
		bootlog_hex(entry->seq);
		bootlog_puts(" event=");
		bootlog_hex(entry->event);
		bootlog_puts(" name=");
		bootlog_puts(unifrog_trace_name(entry->event));
		bootlog_puts(" arg0=");
		bootlog_hex(entry->arg0);
		bootlog_puts(" arg1=");
		bootlog_hex(entry->arg1);
		bootlog_puts(" arg2=");
		bootlog_hex(entry->arg2);
		bootlog_puts(" r05=");
		bootlog_hex(entry->r05_state);
		/* Per-module init marks carry the module name packed as up to 8
		 * ASCII characters in arg1 (chars 0-3) and arg2 (chars 4-7). */
		if (entry->event == 170u || entry->event == 171u) {
			u32 words[2] = { entry->arg1, entry->arg2 };
			u32 w;
			int j;

			bootlog_puts(" mod=\"");
			for (w = 0; w < 2; w++) {
				for (j = 24; j >= 0; j -= 8) {
					u8 c = (u8)(words[w] >> j);

					if (c >= 0x20u && c < 0x7fu)
						bootlog_putc((char)c);
				}
			}
			bootlog_puts("\"");
		}
		bootlog_puts("\n");
	}
}

static void bootlog_dump_previous_live_sector(void)
{
	u32 sector_index;
	u32 lba;
	u32 i;

	if (!log_ready || log_limit < LOG_SECTOR_SIZE * 2u)
		return;
	sector_index = log_limit / LOG_SECTOR_SIZE - 1u;
	if (log_file_lba(sector_index, &lba) != 0 ||
		rom_disk_read(log_fs->pdrv, log_live_sector, lba, 1) != 0)
		return;

	bootlog_puts("previous live sector index=");
	bootlog_hex(sector_index);
	bootlog_puts(" lba=");
	bootlog_hex(lba);
	bootlog_puts(" first=");
	bootlog_hex(le32(log_live_sector));
	bootlog_puts("\n");
	if (log_live_sector[0] == 0)
		return;
	bootlog_puts("previous live text begin\n");
	for (i = 0; i < LOG_SECTOR_SIZE && log_live_sector[i] != 0; i++) {
		char ch = (char)log_live_sector[i];
		if (ch == '\n' || ch == '\r' || ch == '\t' ||
			(ch >= ' ' && ch <= '~'))
			bootlog_putc(ch);
		else
			bootlog_putc('.');
	}
	bootlog_puts("\nprevious live text end\n");
}

static void bootlog_init(void)
{
	u32 attempt;
	u32 attempts = 0;
	int rc = -1;

	if (log_tried)
		return;
	log_tried = 1;
	if (!rom_call_present(ROM_F_MOUNT_ADDR) ||
		!rom_call_present(ROM_F_OPEN_ADDR) ||
		!rom_call_present(ROM_DISK_READ_ADDR) ||
		!rom_call_present(ROM_DISK_WRITE_ADDR)) {
		uart_puts("nuttx-loader: ROM storage hooks unavailable\n");
		return;
	}

	uart_puts("nuttx-loader: ROM storage hooks present\n");
	uart_puts("nuttx-loader: vendor gp=");
	uart_hex(*(volatile u32 *)HANDOFF_VENDOR_GP_ADDR);
	uart_puts(" fatfs=");
	uart_hex(HANDOFF_FATFS_ADDR);
	uart_puts("\n");
	uart_puts("nuttx-loader: f_mount begin\n");
	loader_diag[7] = 0x4d000000u;
	for (attempt = 0; attempt < MOUNT_TRIES; attempt++) {
		attempts = attempt + 1u;
		zero_memory((u8 *)log_fs, sizeof(*log_fs));
		rc = rom_f_mount(log_fs, "", 1);
		if (rc == 0)
			break;
		loader_diag[7] = 0x4d000000u |
			((attempt + 1u) << 16) | ((u32)rc & 0xffffu);
		if (attempt + 1u < MOUNT_TRIES)
			loader_delay();
	}
	if (rc == 0)
		loader_diag[7] = 0x4d800000u |
			((attempt + 1u) << 16) | log_fs->fs_type;
	uart_puts("nuttx-loader: f_mount end rc=");
	uart_hex((u32)rc);
	uart_puts(" attempts=");
	uart_hex(attempts);
	uart_puts(" fs_type=");
	uart_hex(log_fs->fs_type);
	uart_puts("\n");
	if (rc != 0) {
		uart_puts("nuttx-loader: f_mount rc=");
		uart_hex((u32)rc);
		uart_puts("\n");
		return;
	}
	uart_puts("nuttx-loader: f_open begin\n");
	/* The ROM FatFs has no LFN support and matches directory names through
	 * their exact 8.3 short form only: a lookup of the 10-character
	 * "bootloader" never resolves.  The bootloader's working area is
	 * therefore opened through the short-name spellings of the directory
	 * that hosts the N+1 journal: "BOOTLOAD" when the NuttX writer created
	 * it (direct 8.3 truncation, no alias) and "bootlo~1" when a host
	 * tool created it (the DOS ~1 alias).  Either spelling reaches the same
	 * directory; a card with neither falls back to the SD-root bootlog.txt
	 * and finally to the sf2000_linux loader's log.txt.  The journal is
	 * written to whichever file opened. */
	rc = rom_f_open(&log_file, "system/BOOTLOAD/bootlog.txt", FA_READ);
	uart_puts("nuttx-loader: f_open end rc=");
	uart_hex((u32)rc);
	uart_puts("\n");
	if (rc != 0 || log_file.obj.fs == (void *)0 ||
		log_file.obj.sclust < 2 || log_file.obj.objsize < LOG_SECTOR_SIZE) {
		uart_puts("nuttx-loader: BOOTLOAD journal unavailable rc=");
		uart_hex((u32)rc);
		uart_puts(", trying bootlo~1\n");
		rc = rom_f_open(&log_file, "system/bootlo~1/bootlog.txt", FA_READ);
		if (rc != 0 || log_file.obj.fs == (void *)0 ||
			log_file.obj.sclust < 2 ||
			log_file.obj.objsize < LOG_SECTOR_SIZE) {
			uart_puts("nuttx-loader: bootlo~1 journal unavailable rc=");
			uart_hex((u32)rc);
			uart_puts(", trying bootlog.txt\n");
			rc = rom_f_open(&log_file, "bootlog.txt", FA_READ);
			if (rc != 0 || log_file.obj.fs == (void *)0 ||
				log_file.obj.sclust < 2 ||
				log_file.obj.objsize < LOG_SECTOR_SIZE) {
				uart_puts("nuttx-loader: bootlog.txt unavailable rc=");
				uart_hex((u32)rc);
				uart_puts(", trying log.txt\n");
				rc = rom_f_open(&log_file, "log.txt", FA_READ);
				if (rc != 0 || log_file.obj.fs == (void *)0 ||
					log_file.obj.sclust < 2 ||
					log_file.obj.objsize < LOG_SECTOR_SIZE) {
					loader_diag[7] = 0x4f000000u | ((u32)rc & 0xffffu);
					uart_puts("nuttx-loader: log.txt unavailable rc=");
					uart_hex((u32)rc);
					uart_puts("\n");
					return;
				}
			}
		}
	}
	uart_puts("nuttx-loader: f_open end rc=");
	uart_hex((u32)rc);
	uart_puts("\n");
	if (rc != 0 || log_file.obj.fs == (void *)0 ||
		log_file.obj.sclust < 2 || log_file.obj.objsize < LOG_SECTOR_SIZE) {/* The bootloader owns system/bootloader/ (NuttX prepares the
	 * directory and the preallocated bootlog.txt on the first boot), so
	 * that is the primary N+1 journal.  The ROM FatFs is built without
	 * LFN support, so the directory must be reachable through its plain
	 * 8.3 short name: the NuttX writer stores "bootloader" as the direct
	 * truncation "BOOTLOAD   " (no tilde alias), which matches the ROM
	 * lookup; a card prepared with tools that use a "BOOTLO~1" style
	 * alias would fail the open, so fall back to the SD-root bootlog.txt
	 * and finally to the sf2000_linux loader's log.txt.  The journal is
	 * written to whichever file opened. */
		uart_puts("nuttx-loader: system bootlog unavailable rc=");
		uart_hex((u32)rc);
		uart_puts(", trying bootlog.txt\n");
		rc = rom_f_open(&log_file, "bootlog.txt", FA_READ);
		if (rc != 0 || log_file.obj.fs == (void *)0 ||
			log_file.obj.sclust < 2 ||
			log_file.obj.objsize < LOG_SECTOR_SIZE) {
			uart_puts("nuttx-loader: bootlog.txt unavailable rc=");
			uart_hex((u32)rc);
			uart_puts(", trying log.txt\n");
			rc = rom_f_open(&log_file, "log.txt", FA_READ);
			if (rc != 0 || log_file.obj.fs == (void *)0 ||
				log_file.obj.sclust < 2 ||
				log_file.obj.objsize < LOG_SECTOR_SIZE) {
				loader_diag[7] = 0x4f000000u | ((u32)rc & 0xffffu);
				uart_puts("nuttx-loader: log.txt unavailable rc=");
				uart_hex((u32)rc);
				uart_puts("\n");
				return;
			}
		}
	}

	log_limit = log_file.obj.objsize < LOG_LIMIT ?
		(u32)log_file.obj.objsize : LOG_LIMIT;
	log_ready = 1;
	log_pos = 0;
	log_fat_lba = 0xffffffffu;
	log_cluster_index = 0xffffffffu;
	log_cluster = 0xffffffffu;
	log_batch_start = 0xffffffffu;
	log_batch_count = 0u;
	log_sector_index = 0xffffffffu;
	bootlog_puts("loader mount=ok attempts=");
	bootlog_hex(attempts);
	bootlog_puts(" fs_type=");
	bootlog_hex(log_fs->fs_type);
	bootlog_puts("\n");
	bootlog_puts("sf2000-nuttx loader bootlog\n");
	bootlog_puts("loader build=" LOADER_BUILD_TAG "\n");
	bootlog_dump_previous_live_sector();
	bootlog_dump_previous_progress();
	bootlog_dump_linux_progress();
	bootlog_dump_unifrog_state();
	bootlog_flush();
}

static void clear_bss(void)
{
	u8 *p;

	for (p = __bss_start; p < __bss_end; p++)
		*p = 0;
}

static void disable_interrupts(void)
{
	u32 status;

	__asm__ volatile(
		"mfc0 %0, $12\n\t"
		"li $8, -2\n\t"
		"and %0, %0, $8\n\t"
		"mtc0 %0, $12\n\t"
		"nop\n\t"
		"nop\n\t"
		"nop"
		: "=&r"(status) : : "$8", "memory");
}

static void copy_forward(u8 *dst, const u8 *src, usize len)
{
	while (len-- != 0)
		*dst++ = *src++;
}

static void copy_handoff_to_high_ram(void)
{
	usize handoff_size = (usize)(nuttx_payload_handoff_end -
		nuttx_payload_handoff_start);
	uintptr source;

	if (handoff_size == 0 || handoff_size > 0x1000u) {
		uart_puts("nuttx-loader: invalid handoff blob\n");
		for (;;)
			;
	}

	/* KSEG1 on both ends prevents a dirty D-cache alias from hiding the
	 * copied code.  The stub source lives inside the loader's own cached
	 * .text; a stale KSEG0 line there (left by the stock loader's image copy
	 * or by this loader's own execution) would otherwise be copied verbatim
	 * into the high-RAM window and entered. */
	source = (uintptr)nuttx_payload_handoff_start | KSEG1_BASE;
	copy_forward((u8 *)HANDOFF_STORE_ADDR, (const u8 *)source,
		handoff_size);
	__asm__ volatile("sync" ::: "memory");
}

typedef void (*nuttx_handoff_fn)(const u8 *payload, usize payload_size);

static u32 loader_cp0_count(void)
{
	u32 count;

	__asm__ volatile("mfc0 %0, $9" : "=r"(count));
	return count;
}

void nuttx_loader_main(void)
{
	usize payload_size;
	u32 vendor_gp;

	/* The stock loader enters an ASD with the vendor FatFs $gp already live.
	 * Capture it before NuttX installs its own ABI globals. */
	__asm__ volatile("move %0, $gp" : "=r"(vendor_gp));
	*(volatile u32 *)HANDOFF_VENDOR_GP_ADDR = vendor_gp;
	clear_bss();
	disable_interrupts();
	/* CP0 Count free-runs from CPU reset at the ROM's final PLL rate, so
	 * this snapshot is the earliest timebase available in the ASD.  The
	 * bootloader publishes it (and the handoff snapshot below) as retained
	 * markers so a log can split cold boot into ROM+loader vs NuttX phases
	 * and explain why a warm reboot (card already powered and mounted) is
	 * faster than a cold one. */
	loader_diag[8] = loader_cp0_count();
	/* Mirror into the retained raw diagnostic block (words 56/57), which the
	 * NuttX payload never touches, so the boot diag record always carries the
	 * ROM+loader phase even when the handoff diag region at 0x06820000 is
	 * rewritten by the NuttX handoff context. */
	((volatile u32 *)RAW_DIAG_ADDR)[LOADER_CP0_SLOT] = loader_cp0_count();
	uart_puts("\nnuttx-loader: start\n");
#ifdef NUTTX_LOADER_SKIP_STORAGE
	uart_puts("nuttx-loader: storage recovery skipped for QEMU handoff test\n");
#else
	bootlog_init();
#endif
	progress_reset();
	bootlog_puts("stage loader-entry\n");
	bootlog_flush();

	payload_size = (usize)(nuttx_payload_end - nuttx_payload_start);
	uart_puts("nuttx-loader: payload=");
	uart_hex((u32)payload_size);
	uart_puts("\n");
	if (payload_size == 0 || payload_size > RAM_TOP - KSEG0_BASE) {
		uart_puts("nuttx-loader: invalid payload\n");
		for (;;)
			;
	}

	bootlog_puts("stage loader-handoff\n");
	bootlog_puts("payload=");
	bootlog_hex((u32)payload_size);
	bootlog_puts("\n");
	bootlog_flush();
	loader_diag[9] = loader_cp0_count();
	((volatile u32 *)RAW_DIAG_ADDR)[LOADER_CP0_SLOT + 1u] = loader_cp0_count();
	copy_handoff_to_high_ram();
	uart_puts("nuttx-loader: handoff copied\n");
	/* The high-RAM routine can no longer be affected by payload overwrite. */
	((nuttx_handoff_fn)(uintptr)HANDOFF_EXEC_ADDR)(nuttx_payload_start,
		payload_size);

	for (;;)
		;
}
