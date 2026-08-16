/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_bootloader.h"

#include <nuttx/arch.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arch/chip/retained.h>
#include "sf2000_build_id.h"

#include "libretro_min.h"
#include "sf2000_board.h"
#include "sf2000_input.h"
#include "sf2000_nuttx_frontend.h"
#include "sf2000_sdio.h"
#include "sf2000_storage.h"
#include "sf2000_watchdog.h"

#define SF2000_BOOT_PATH_MAX 512u
#define SF2000_BOOT_ENTRY_CAP 96u
#define SF2000_BOOT_OPTION_CAP 64u
#define SF2000_BOOT_CONFIG_MAX 4096u
/* UniFrog pre-main hang auto-retry: the handoff path of the last flat-BIN
 * (UniFrog) attempt is mirrored into the retained raw block (words 59..
 * 60.. of 0x06810000 are free) so the recovery-watchdog reset that follows
 * a pre-main hang can re-boot the same image automatically.  The UniFrog
 * fastboot trace header lives in the top 4 KiB of RAM; the bootloader
 * zeroes its magic before handoff and the next boot treats a still-zero
 * magic as proof the payload's own stub never ran.  UNIFROG_TRACE_ADDR is
 * the KSEG1 (uncached) alias; UniFrog writes the same physical address
 * through its KSEG0 view. */
#define SF2000_BOOT_RETRY_PATH_ADDR 0xa6810300u
#define SF2000_BOOT_RETRY_MAX 2u
#define SF2000_UNIFROG_TRACE_ADDR 0xa7fff780u
#define SF2000_UNIFROG_TRACE_MAGIC 0x55464254u
#define SF2000_BOOT_OPTION_TEXT_MAX 255u
/* boot.cfg delay values: -1 (stored as SF2000_BOOT_DELAY_WAIT_FOREVER)
 * waits for input forever, 0 boots the default entry immediately, and
 * 1..SF2000_BOOT_DELAY_MAX count down seconds. */
#define SF2000_BOOT_DELAY_WAIT_FOREVER 0xffffffffu
#define SF2000_BOOT_DELAY_MAX 3600u
/* The bootloader owns a dedicated working area on the card: everything it
 * persists (boot.cfg, the retained bootlog.txt the ROM loader recovers)
 * lives under system/bootloader/.  bisrv.asd must stay in bios/ because
 * the stock ROM loader requires it there.  Legacy cards that still keep
 * boot.cfg in bios/ are read through SF2000_BOOT_CONFIG_LEGACY_PATH so an
 * existing setup survives the move. */
#define SF2000_BOOT_SYSTEM_DIR "/media/mmcblk0/system"
#define SF2000_BOOT_SYSTEM_BOOTLOADER_DIR "/media/mmcblk0/system/bootloader"
#define SF2000_BOOT_CONFIG_PATH "/media/mmcblk0/system/bootloader/boot.cfg"
#define SF2000_BOOT_CONFIG_LEGACY_PATH "/media/mmcblk0/bios/boot.cfg"
#define SF2000_BOOT_LOG_PATH "/media/mmcblk0/system/bootloader/bootlog.txt"
#define SF2000_BOOT_LOG_SIZE 262144u
/* Standard session log written by the bootloader itself at safe shutdown
 * (the ROM loader only writes the recovery bootlog.txt on the NEXT boot,
 * so a power-off without a reboot used to lose the whole session).  The
 * file uses the loglinux/logunifrog key=value convention so it can be
 * grepped by hand or by script for issues and timings. */
#define SF2000_BOOT_LOG_STD_PATH "/media/mmcblk0/system/bootloader/logboot.txt"
#define SF2000_BOOT_LOG_STD_MAX 131072u
/* Layout mirrors the sf2000_linux_frontend browser menu: a panel header
 * strip with title/subtitle, rounded accent-highlighted list rows, a
 * right-edge scrollbar and a panel footer with button hints.  The 5x7
 * bitmap font is drawn at 1x (native) with a compact row pitch to match the
 * frontend's compact browser menu. */
#define SF2000_BOOT_HEADER_H 38u
#define SF2000_BOOT_ROW_HEIGHT 16u
#define SF2000_BOOT_LIST_Y 45u
#define SF2000_BOOT_FOOTER_Y 211u
#define SF2000_BOOT_FOOTER_H 29u
#define SF2000_BOOT_STATUS_Y 218u
#define SF2000_BOOT_INPUT_INTERVAL_MS 5u
#define SF2000_BOOT_STORAGE_RETRY_TICKS (1000u / \
                                         SF2000_BOOT_INPUT_INTERVAL_MS)
#define SF2000_BOOT_REPEAT_DELAY_TICKS (200u / \
                                        SF2000_BOOT_INPUT_INTERVAL_MS)
#define SF2000_BOOT_REPEAT_INTERVAL_TICKS (40u / \
                                           SF2000_BOOT_INPUT_INTERVAL_MS)
/* OS-image probe window and interactive confirmation timeout. */
#define SF2000_BOOT_PROBE_BYTES 0x1020u
#define SF2000_BOOT_CONFIRM_TIMEOUT_MS 10000u

/* Explorer sort modes, persisted as sort= in boot.cfg.  Dirs-first is the
 * default so directories always sit above files, each group alphabetical. */
#define SF2000_BOOT_SORT_DIRS 0u
#define SF2000_BOOT_SORT_NAME 1u
#define SF2000_BOOT_SORT_NONE 2u
#define SF2000_BOOT_SORT_COUNT 3u

/* Text file reader: A in the explorer reads the selected file through the
 * card backend and shows up to this many bytes.  Text is displayed as the
 * file's own physical lines (blank lines preserved) so the whole document
 * stays visible at once; a line longer than the display width is clipped
 * at the right edge — the 320 px screen is the only character limit.  A
 * larger file first asks for confirmation and then shows only this prefix;
 * nothing is ever staged into the fastboot window. */
#define SF2000_BOOT_READER_LIMIT 4096u
/* Longest line the 5x7 glyph renderer fits at 1x: 6 px per glyph from
 * x=10 within the 300 px text area. */
#define SF2000_BOOT_READER_CHARS_PER_LINE 48u
#define SF2000_BOOT_READER_TOP 44u
#define SF2000_BOOT_READER_LINE_H 9u
#define SF2000_BOOT_READER_TEXT_LINES 17u

/* These are the exact virtual addresses used by MuFrog/Unifrog fastboot.
 * The physical range is 0x07000000..0x07fe0000; the KSEG0 aliases are
 * intentional because the vendor loader reads the staged file there and
 * enters its high-RAM stage through the cached alias. */
#define SF2000_BOOT_STAGE_PHYS 0x07000000u
#define SF2000_BOOT_STAGE_END_PHYS 0x07fe0000u
#define SF2000_BOOT_STAGE_ADDR 0x87000000u
#define SF2000_BOOT_STAGE_END_ADDR 0x87fe0000u
#define SF2000_BOOT_HANDOFF_ADDR 0x87fe0000u
#define SF2000_BOOT_HANDOFF_PHYS \
  (SF2000_BOOT_HANDOFF_ADDR & 0x1fffffffu)
#define SF2000_BOOT_STAGE_BYTES \
  (SF2000_BOOT_STAGE_END_PHYS - SF2000_BOOT_STAGE_PHYS)
#define SF2000_BOOT_FASTBOOT_PHYS 0x07fe0000u
#define SF2000_BOOT_ASD_HEADER 0x200u
#define SF2000_BOOT_ASD_IMAGE_OFFSET 0x1000u
#define SF2000_BOOT_ASD_ENTRY_OFFSET 0xe00u
#define SF2000_BOOT_ASD_DEST 0x80000200u
#define SF2000_BOOT_BIN_DEST 0x80001000u
#define SF2000_BOOT_VENDOR_GP_ADDR 0xa7f01800u
#define SF2000_BOOT_VENDOR_FATFS_ADDR 0xa7f02000u
#define SF2000_BOOT_VENDOR_FATFS_BACKUP_ADDR 0xa6824000u
#define SF2000_BOOT_VENDOR_FATFS_BYTES 588u
#define SF2000_BOOT_CACHE_FLUSH_ADDR 0x810032f4u
#define SF2000_BOOT_HANDOFF_DIAG_ADDR 0xa6820000u
#define SF2000_BOOT_HANDOFF_MODE_OFFSET 0xd8u
#define SF2000_BOOT_HANDOFF_ENTRY0_OFFSET 0xdcu
#define SF2000_BOOT_HANDOFF_ENTRY1_OFFSET 0xe0u
#define SF2000_BOOT_HANDOFF_PATH_OFFSET 0xe4u
#define SF2000_BOOT_HANDOFF_MODE_GENERIC 0u
#define SF2000_BOOT_HANDOFF_MODE_STOCK 1u
#define SF2000_BOOT_STOCK_ENTRY_WORD 0x40088000u

#define SF2000_BOOT_KEY(id) (1u << (id))
#define SF2000_BOOT_DIRECTION_MASK \
  (SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_UP) | \
   SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_DOWN) | \
   SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_LEFT) | \
   SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_RIGHT) | \
   SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_L) | \
   SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_R))

_Static_assert((SF2000_BOOT_STAGE_ADDR & 0x1fffffffu) ==
               SF2000_BOOT_STAGE_PHYS,
               "boot stage virtual and physical addresses disagree");
_Static_assert((SF2000_BOOT_STAGE_END_ADDR & 0x1fffffffu) ==
               SF2000_BOOT_STAGE_END_PHYS,
               "boot stage end virtual and physical addresses disagree");
_Static_assert(SF2000_BOOT_STAGE_END_PHYS == SF2000_BOOT_FASTBOOT_PHYS,
               "boot stage must end at the vendor fastboot chunk");
_Static_assert(SF2000_BOOT_HANDOFF_PHYS == SF2000_BOOT_FASTBOOT_PHYS,
               "boot handoff must begin after the payload staging window");
_Static_assert(SF2000_BOOT_HANDOFF_PHYS >= SF2000_BOOT_FASTBOOT_PHYS,
               "boot handoff is outside vendor fastboot memory");
_Static_assert(SF2000_BOOT_HANDOFF_PHYS + 0x1000u <= 0x08000000u,
               "boot handoff exceeds physical RAM");
_Static_assert((SF2000_BOOT_VENDOR_FATFS_BACKUP_ADDR & 0x1fffffffu) <
               SF2000_BOOT_STAGE_PHYS,
               "vendor state backup overlaps fastboot staging");

extern const uint8_t sf2000_boot_handoff_start[];
extern const uint8_t sf2000_boot_handoff_end[];

static struct sf2000_storage_entry g_boot_entries[SF2000_BOOT_ENTRY_CAP];
static char g_boot_path[SF2000_BOOT_PATH_MAX];
static char g_boot_status[SF2000_STORAGE_NAME_MAX + 1u];
static char g_boot_config_data[SF2000_BOOT_CONFIG_MAX];
static char g_boot_reader_data[SF2000_BOOT_READER_LIMIT + 1u];

struct sf2000_boot_option
{
  char text[SF2000_BOOT_OPTION_TEXT_MAX + 1u];
  char path[SF2000_BOOT_PATH_MAX];
  uint8_t explore;
  uint8_t delay_edit;
  uint8_t shutdown;
};

static struct sf2000_boot_option g_boot_options[SF2000_BOOT_OPTION_CAP];
static size_t g_boot_option_count;
static unsigned int g_boot_config_delay = 2u;
static unsigned int g_boot_sort_mode = SF2000_BOOT_SORT_DIRS;
/* delay=0 instant boot ran in board init before the display was brought up.
 * When it returned (cancelled or failed handoff) the menu flow must not
 * re-run the countdown auto-boot, which would immediately attempt the same
 * image a second time. */
static int g_boot_instant_attempted;

static int sf2000_boot_is_root(void)
{
  return strcmp(g_boot_path, "/media/mmcblk0/") == 0 ||
         strcmp(g_boot_path, "/media/mmcblk0") == 0;
}

static int sf2000_boot_compare_ci(const char *left, const char *right)
{
  while (*left != '\0' && *right != '\0')
    {
      char left_char = *left++;
      char right_char = *right++;

      if (left_char >= 'A' && left_char <= 'Z')
        left_char = (char)(left_char + ('a' - 'A'));
      if (right_char >= 'A' && right_char <= 'Z')
        right_char = (char)(right_char + ('a' - 'A'));
      if (left_char != right_char)
        return left_char < right_char ? -1 : 1;
    }
  if (*left == '\0' && *right == '\0')
    return 0;
  return *left == '\0' ? -1 : 1;
}

/* Returns 1 when `entry` belongs before `other` in the active sort mode.
 * Dirs-first keeps directories above files and sorts each group by name;
 * name mode sorts everything alphabetically; none keeps FAT directory
 * order (the pre-sort behavior). */
static int sf2000_boot_sort_before(const struct sf2000_storage_entry *entry,
                                   const struct sf2000_storage_entry *other)
{
  int name_order;

  if (g_boot_sort_mode == SF2000_BOOT_SORT_NONE)
    return 0;
  name_order = sf2000_boot_compare_ci(entry->name, other->name);
  if (g_boot_sort_mode == SF2000_BOOT_SORT_DIRS)
    {
      if (entry->directory && !other->directory)
        return 1;
      if (!entry->directory && other->directory)
        return 0;
    }
  return name_order < 0;
}

/* Stable insertion sort over the in-memory entry array.  The listing is at
 * most SF2000_BOOT_ENTRY_CAP entries, so an O(n^2) sort is trivially fast
 * (the durable boot diag shows the whole listing at ~4 ms). */
static void sf2000_boot_sort_entries(size_t count)
{
  size_t i;

  if (g_boot_sort_mode == SF2000_BOOT_SORT_NONE || count < 2u)
    return;
  for (i = 1u; i < count; i++)
    {
      struct sf2000_storage_entry entry = g_boot_entries[i];
      size_t j = i;

      while (j != 0u &&
             sf2000_boot_sort_before(&entry, &g_boot_entries[j - 1u]))
        {
          g_boot_entries[j] = g_boot_entries[j - 1u];
          j--;
        }
      g_boot_entries[j] = entry;
    }
}

/* The bootloader's own working area (system/bootloader: boot.cfg, the
 * retained bootlog) is not bootable content; keep it out of the explorer so
 * a user cannot boot or read the bootloader's private files. */
static int sf2000_boot_entry_hidden(const char *path, const char *name,
                                    int directory)
{
  static const char suffix[] = "/system/";
  size_t length;

  if (!directory || name == NULL || name[0] == '\0')
    {
      return 0;
    }
  length = strlen(path);
  if (length < sizeof(suffix) - 1u)
    {
      return 0;
    }
  return strcmp(path + length - (sizeof(suffix) - 1u), suffix) == 0 &&
         strcmp(name, "bootloader") == 0;
}

static int sf2000_boot_reload(size_t *count)
{
  size_t i;
  size_t kept = 0u;
  int result;

  memset(g_boot_entries, 0, sizeof(g_boot_entries));
  result = sf2000_storage_list_directory(
    g_boot_path, g_boot_entries, SF2000_BOOT_ENTRY_CAP, count);
  if (result < 0)
    {
      *count = 0;
      strcpy(g_boot_status, "Waiting for storage...");
      return -1;
    }
  for (i = 0u; i < *count; i++)
    {
      if (sf2000_boot_entry_hidden(g_boot_path, g_boot_entries[i].name,
                                   g_boot_entries[i].directory) != 0)
        {
          continue;
        }
      if (kept != i)
        {
          g_boot_entries[kept] = g_boot_entries[i];
        }
      kept++;
    }
  *count = kept;
  sf2000_boot_sort_entries(*count);
  g_boot_status[0] = '\0';
  return 0;
}

static void sf2000_boot_draw_header(struct sf2000_nuttx_frontend *frontend,
                                    const char *title, const char *subtitle,
                                    uint16_t panel, uint16_t header_color,
                                    uint16_t muted)
{
  sf2000_nuttx_frontend_fill(frontend, 0u, 0u, 320u, SF2000_BOOT_HEADER_H,
                             panel);
  sf2000_nuttx_frontend_draw_text_scaled(frontend, 10u, 15u, title,
                                         header_color, panel, 300u, 1u, 1u);
  if (subtitle != NULL)
    {
      sf2000_nuttx_frontend_draw_text(frontend, 10u, 24u, subtitle, muted,
                                      panel, 300u);
    }
}

static void sf2000_boot_draw_row(struct sf2000_nuttx_frontend *frontend,
                                 size_t index, size_t selected, size_t y,
                                 const char *name, unsigned int directory,
                                 uint16_t background, uint16_t text,
                                 uint16_t accent, uint16_t selected_text)
{
  char line[SF2000_BOOT_OPTION_TEXT_MAX + 2u];

  if (index == selected)
    {
      sf2000_nuttx_frontend_fill_round(frontend, 7u, y - 2u, 306u, 16u, 5u,
                                       accent, background);
    }
  if (directory)
    {
      snprintf(line, sizeof(line), ">%s", name);
    }
  else
    {
      snprintf(line, sizeof(line), "%s", name);
    }
  /* 1x glyphs are 7px tall; the card is 16px starting at y-2, so the
   * text sits at y+2 to center it vertically.  Center the complete rendered
   * line in the card as well; at 1x each character advances by six pixels. */
  /* Keep rows left aligned like the frontend browser.  The y offset remains
   * centered within the 16px highlight card for the native 7px glyphs. */
  sf2000_nuttx_frontend_draw_text_scaled(
    frontend, 14u, y + 2u, line,
    index == selected ? selected_text : text,
    index == selected ? accent : background, 313u, 1u, 1u);
}

static void sf2000_boot_draw_scrollbar(struct sf2000_nuttx_frontend *frontend,
                                       size_t count, size_t visible,
                                       size_t first, uint16_t panel,
                                       uint16_t accent)
{
  size_t track = SF2000_BOOT_FOOTER_Y - 44u;
  size_t thumb;
  size_t position;

  if (count <= visible || track == 0u)
    {
      return;
    }
  thumb = track * visible / count;
  if (thumb < 8u)
    {
      thumb = 8u;
    }
  position = track * first / count;
  if (position + thumb > track)
    {
      position = track > thumb ? track - thumb : 0u;
    }
  sf2000_nuttx_frontend_fill(frontend, 314u, 44u, 2u, track, panel);
  sf2000_nuttx_frontend_fill(frontend, 314u, 44u + position, 2u, thumb,
                             accent);
}

static void sf2000_boot_draw_footer(struct sf2000_nuttx_frontend *frontend,
                                    const char *hint, const char *status,
                                    uint16_t panel, uint16_t muted)
{
  sf2000_nuttx_frontend_fill(frontend, 0u, SF2000_BOOT_FOOTER_Y, 320u,
                             SF2000_BOOT_FOOTER_H, panel);
  sf2000_nuttx_frontend_draw_text(frontend, 10u, SF2000_BOOT_STATUS_Y,
                                  status != NULL && status[0] != '\0' ?
                                  status : hint, muted, panel, 300u);
}

static void sf2000_boot_draw(struct sf2000_nuttx_frontend *frontend,
                             size_t count, size_t selected, size_t first)
{
  /* Palette mirrors the sf2000_linux_frontend ui_config defaults:
   * background 0x0862, panel 0x10c4, header 0xffff, text 0xef7d,
   * muted 0x94b2, accent 0x35df, selected_text 0x0000. */
  uint16_t background = sf2000_frontend_rgb565(8u, 24u, 16u);
  uint16_t panel = sf2000_frontend_rgb565(16u, 12u, 32u);
  uint16_t header_color = sf2000_frontend_rgb565(255u, 255u, 255u);
  uint16_t text = sf2000_frontend_rgb565(238u, 238u, 238u);
  uint16_t muted = sf2000_frontend_rgb565(148u, 150u, 148u);
  uint16_t accent = sf2000_frontend_rgb565(49u, 186u, 255u);
  uint16_t selected_text = sf2000_frontend_rgb565(0u, 0u, 0u);
  size_t visible = (SF2000_BOOT_STATUS_Y - SF2000_BOOT_LIST_Y) /
                   SF2000_BOOT_ROW_HEIGHT;
  size_t row;

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_boot_draw_header(frontend, "SF2000 EXPLORER", g_boot_path, panel,
                          header_color, muted);

  for (row = 0; row < visible && first + row < count; row++)
    {
      size_t index = first + row;
      size_t y = SF2000_BOOT_LIST_Y + row * SF2000_BOOT_ROW_HEIGHT;

      sf2000_boot_draw_row(frontend, index, selected, y,
                           g_boot_entries[index].name,
                           g_boot_entries[index].directory, background,
                           text, accent, selected_text);
    }

  if (count == 0u)
    {
      sf2000_nuttx_frontend_draw_text(
        frontend, 14u, 100u,
        g_boot_status[0] != '\0' ? g_boot_status : "Directory empty",
        muted, background, 292u);
    }
  sf2000_boot_draw_scrollbar(frontend, count, visible, first, panel, accent);
  sf2000_boot_draw_footer(frontend,
                          "A:read B:back L/R:pg Y:sort SEL:list START:boot",
                          g_boot_status, panel, muted);
  (void)sf2000_nuttx_frontend_present(frontend);
}

static void sf2000_boot_draw_options(
  struct sf2000_nuttx_frontend *frontend, size_t selected, size_t first)
{
  /* Palette mirrors the sf2000_linux_frontend ui_config defaults:
   * background 0x0862, panel 0x10c4, header 0xffff, text 0xef7d,
   * muted 0x94b2, accent 0x35df, selected_text 0x0000. */
  uint16_t background = sf2000_frontend_rgb565(8u, 24u, 16u);
  uint16_t panel = sf2000_frontend_rgb565(16u, 12u, 32u);
  uint16_t header_color = sf2000_frontend_rgb565(255u, 255u, 255u);
  uint16_t text = sf2000_frontend_rgb565(238u, 238u, 238u);
  uint16_t muted = sf2000_frontend_rgb565(148u, 150u, 148u);
  uint16_t accent = sf2000_frontend_rgb565(49u, 186u, 255u);
  uint16_t selected_text = sf2000_frontend_rgb565(0u, 0u, 0u);
  size_t visible = (SF2000_BOOT_STATUS_Y - SF2000_BOOT_LIST_Y) /
                   SF2000_BOOT_ROW_HEIGHT;
  size_t row;

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_boot_draw_header(frontend, "BOOT OPTIONS",
                          SF2000_BOOT_CONFIG_PATH, panel,
                          header_color, muted);

  for (row = 0; row < visible && first + row < g_boot_option_count; row++)
    {
      size_t index = first + row;
      size_t y = SF2000_BOOT_LIST_Y + row * SF2000_BOOT_ROW_HEIGHT;

      sf2000_boot_draw_row(frontend, index, selected, y,
                           g_boot_options[index].text, 0u, background,
                           text, accent, selected_text);
    }
  sf2000_boot_draw_scrollbar(frontend, g_boot_option_count, visible, first,
                             panel, accent);
  sf2000_boot_draw_footer(frontend,
                          "A:boot B:explore X/Y:move SELECT:remove",
                          g_boot_status, panel, muted);
  (void)sf2000_nuttx_frontend_present(frontend);
}

static void sf2000_boot_draw_countdown(
  struct sf2000_nuttx_frontend *frontend, unsigned int seconds,
  const char *option)
{
  /* Palette mirrors the sf2000_linux_frontend ui_config defaults:
   * background 0x0862, panel 0x10c4, header 0xffff, text 0xef7d,
   * muted 0x94b2, accent 0x35df, selected_text 0x0000. */
  uint16_t background = sf2000_frontend_rgb565(8u, 24u, 16u);
  uint16_t panel = sf2000_frontend_rgb565(16u, 12u, 32u);
  uint16_t header_color = sf2000_frontend_rgb565(255u, 255u, 255u);
  uint16_t text = sf2000_frontend_rgb565(238u, 238u, 238u);
  uint16_t muted = sf2000_frontend_rgb565(148u, 150u, 148u);
  /* The boot task stack is shared with nested storage and graphics calls.
   * The display is only 320 pixels wide, so retaining a full path here has
   * no visual benefit and needlessly increases the first-frame stack use. */
  char message[96];

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_boot_draw_header(frontend, "BOOT OPTIONS", NULL, panel,
                          header_color, muted);
  snprintf(message, sizeof(message), "Booting %.78s", option);
  sf2000_nuttx_frontend_draw_text_scaled(frontend, 13u, 70u, message, text,
                                         background, 294u, 1u, 1u);
  if (seconds == SF2000_BOOT_DELAY_WAIT_FOREVER)
    snprintf(message, sizeof(message), "waiting for input");
  else
    snprintf(message, sizeof(message), "in %u seconds", seconds);
  sf2000_nuttx_frontend_draw_text_scaled(frontend, 13u, 86u, message, text,
                                         background, 294u, 1u, 1u);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 150u,
                                  "Press any button to interrupt", muted,
                                  background, 294u);
  (void)sf2000_nuttx_frontend_present(frontend);
}

static void sf2000_boot_draw_confirm(struct sf2000_nuttx_frontend *frontend,
                                     const char *name, uint32_t size,
                                     int is_asd)
{
  /* Palette mirrors the sf2000_linux_frontend ui_config defaults. */
  uint16_t background = sf2000_frontend_rgb565(8u, 24u, 16u);
  uint16_t panel = sf2000_frontend_rgb565(16u, 12u, 32u);
  uint16_t header_color = sf2000_frontend_rgb565(255u, 255u, 255u);
  uint16_t text = sf2000_frontend_rgb565(238u, 238u, 238u);
  uint16_t muted = sf2000_frontend_rgb565(148u, 150u, 148u);
  char line[SF2000_BOOT_OPTION_TEXT_MAX + 2u];

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_boot_draw_header(frontend, "CONFIRM BOOT", NULL, panel,
                          header_color, muted);
  snprintf(line, sizeof(line), "%.60s", name);
  sf2000_nuttx_frontend_draw_text_scaled(frontend, 13u, 58u, line, text,
                                         background, 294u, 1u, 1u);
  if (size != 0u)
    {
      snprintf(line, sizeof(line), "%lu bytes",
               (unsigned long)size);
      sf2000_nuttx_frontend_draw_text(frontend, 13u, 76u, line, muted,
                                      background, 294u);
    }
  snprintf(line, sizeof(line),
           is_asd ? "Not a recognized .asd image" :
           "Not a recognized OS image (.bin/.asd)");
  sf2000_nuttx_frontend_draw_text_scaled(frontend, 13u, 100u, line, text,
                                         background, 294u, 1u, 1u);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 150u,
                                  "A: Boot anyway   B: Cancel", muted,
                                  background, 294u);
  (void)sf2000_nuttx_frontend_present(frontend);
}

/* Ask before staging a file that does not look like an OS image.  Returns
 * 1 to proceed, 0 to cancel.  A timeout cancels by default so an unheld
 * device never boots a data file. */
static int sf2000_boot_confirm(struct sf2000_nuttx_frontend *frontend,
                               struct sf2000_input *input,
                               const char *name, uint32_t size, int is_asd)
{
  unsigned int ticks = SF2000_BOOT_CONFIRM_TIMEOUT_MS /
                       SF2000_BOOT_INPUT_INTERVAL_MS;
  uint32_t previous;

  sf2000_retained_mark("bootloader-confirm-start",
                       SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)(is_asd != 0) | (size << 1));
  sf2000_boot_draw_confirm(frontend, name, size, is_asd);
  sf2000_input_poll(input);
  previous = sf2000_input_buttons(input);
  for (;;)
    {
      uint32_t current;
      uint32_t pressed;

      sf2000_watchdog_pet();
      sf2000_input_poll(input);
      current = sf2000_input_buttons(input);
      pressed = current & ~previous;
      previous = current;
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_A)) != 0u)
        {
          sf2000_retained_mark("bootloader-confirm-accept",
                               SF2000_RETAINED_KIND_BOOT, 1u);
          return 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_B)) != 0u)
        {
          sf2000_retained_mark("bootloader-confirm-cancel",
                               SF2000_RETAINED_KIND_BOOT, 2u);
          return 0;
        }
      if (ticks == 0u)
        {
          sf2000_retained_mark("bootloader-confirm-timeout",
                               SF2000_RETAINED_KIND_BOOT, 3u);
          return 0;
        }
      ticks--;
      up_mdelay(SF2000_BOOT_INPUT_INTERVAL_MS);
    }
}

/* ------------------------------------------------------------------
 * Power off.
 *
 * The "Power off (safe to remove card)" entry in the boot options menu
 * flushes the card through sf2000_storage_sync() (every write in the
 * driver is already verified on the fly, so the flush is a final FSINFO
 * write + verify) and then parks the device on a "safe to remove" screen,
 * petting the watchdog, until the user power-cycles.  The bootloader never
 * touches the card again after this point, so removing it mid-power-off is
 * always safe.
 */

/* ------------------------------------------------------------------
 * Standard session log.
 *
 * The ROM-phase loader writes the retained journal into bootlog.txt only
 * on the NEXT boot, so a safe shutdown (which never reboots) used to lose
 * the whole session.  The bootloader therefore writes its own standard
 * key=value log (system/bootloader/logboot.txt) at power-off, covering the
 * same ground as the loader's recovery dump but in the parseable
 * loglinux/logunifrog style: one LOGBOOT-prefixed line per record with
 * space-separated key=value fields, so a host script can grep for issues
 * and timings.  The log is written BEFORE the final storage sync so the
 * sync's FSINFO write + verify also covers the log's FAT updates.
 */

static size_t sf2000_boot_log_append(char *buffer, size_t capacity,
                                     size_t offset, const char *format, ...)
{
  va_list arguments;
  int written;

  if (offset >= capacity)
    return offset;
  va_start(arguments, format);
  written = vsnprintf(buffer + offset, capacity - offset, format, arguments);
  va_end(arguments);
  if (written <= 0)
    return offset;
  return offset + (size_t)written < capacity ?
    offset + (size_t)written : capacity;
}

static int sf2000_boot_log_save(void)
{
  static char g_boot_log_data[SF2000_BOOT_LOG_STD_MAX]
    __attribute__((aligned(16u)));
  volatile struct sf2000_retained_log *log =
    (volatile struct sf2000_retained_log *)SF2000_RETAINED_ADDR;
  volatile uint32_t *raw =
    (volatile uint32_t *)SF2000_RETAINED_RAW_ADDR;
  uint32_t boot[12];
  size_t offset = 0u;
  size_t count;
  size_t start;
  size_t i;
  int result;

  offset = sf2000_boot_log_append(
    g_boot_log_data, sizeof(g_boot_log_data), offset,
    "LOGBOOT ts_ms=%u build=%s reason=poweroff\n",
    sf2000_boot_elapsed_ms(), SF2000_BUILD_ID);

  /* Durable boot-phase timing record (survives ring wraps). */
  memcpy((void *)boot, (const void *)(raw + SF2000_RETAINED_BOOT_DIAG_SLOT),
         sizeof(boot));
  if (boot[0] == SF2000_RETAINED_BOOT_DIAG_MAGIC)
    {
      offset = sf2000_boot_log_append(
        g_boot_log_data, sizeof(g_boot_log_data), offset,
        "LOGBOOT diag seq=0x%x loader_entry_cp0=0x%x loader_handoff_cp0=0x%x "
        "config_ms=%u menu_ms=%u mount_ms=%u tick0=%u list_ms=%u "
        "draw_ms=%u flags=0x%x\n",
        boot[1], boot[2], boot[3], boot[4], boot[5], boot[7], boot[8],
        boot[9], boot[10], boot[6]);
    }

  /* Durable OS-image records (last failure + last attempt). */
  for (i = 0u; i < 2u; i++)
    {
      uint32_t base = i == 0u ? SF2000_RETAINED_IMAGE_DIAG_LAST_FAILURE
                              : SF2000_RETAINED_IMAGE_DIAG_LAST_ATTEMPT;
      const char *label = i == 0u ? "last_failure" : "last_attempt";
      uint32_t record[SF2000_RETAINED_IMAGE_DIAG_SLOT_WORDS];

      memcpy((void *)record,
             (const void *)(raw + base),
             sizeof(record));
      if (record[0] != SF2000_RETAINED_IMAGE_DIAG_MAGIC)
        continue;
      offset = sf2000_boot_log_append(
        g_boot_log_data, sizeof(g_boot_log_data), offset,
        "LOGBOOT image %s attempt=0x%x path_hash=0x%x mode=0x%x "
        "phase=0x%x value=0x%x detail=0x%x file_size=0x%x prefix=0x%x "
        "payload=0x%x destination=0x%x vendor_gp=0x%x\n",
        label, record[1], record[2], record[3], record[4], record[5],
        record[6], record[7], record[8], record[9], record[10], record[11]);
    }

  /* Durable OS-image classification record. */
  {
    uint32_t probe[12];

    memcpy((void *)probe,
           (const void *)(raw + SF2000_RETAINED_PROBE_DIAG_SLOT),
           sizeof(probe));
    if (probe[0] == SF2000_RETAINED_PROBE_DIAG_MAGIC)
      {
        offset = sf2000_boot_log_append(
          g_boot_log_data, sizeof(g_boot_log_data), offset,
          "LOGBOOT probe seq=0x%x path_hash=0x%x result=0x%x flags=0x%x\n",
          probe[1], probe[2], probe[3], probe[4]);
      }
  }

  /* The retained ring itself, oldest first, mirroring the loader dump. */
  if (log->magic == SF2000_RETAINED_MAGIC &&
      log->version == SF2000_RETAINED_VERSION &&
      log->write_index <= SF2000_RETAINED_ENTRIES &&
      log->wrapped <= 1u)
    {
      count = log->wrapped ? SF2000_RETAINED_ENTRIES : log->write_index;
      start = log->wrapped ? log->write_index : 0u;
      offset = sf2000_boot_log_append(
        g_boot_log_data, sizeof(g_boot_log_data), offset,
        "LOGBOOT ring seq=0x%x write=0x%x wrapped=%u count=%u\n",
        log->seq, log->write_index, log->wrapped, (unsigned int)count);
      for (i = 0u; i < count; i++)
        {
          volatile struct sf2000_retained_entry *entry =
            &log->entries[(start + i) % SF2000_RETAINED_ENTRIES];
          char name[SF2000_RETAINED_NAME_LEN];
          size_t name_length = 0u;

          if (entry->seq == 0u)
            continue;
          while (name_length + 1u < sizeof(name) &&
                 entry->name[name_length] != '\0')
            {
              name[name_length] = entry->name[name_length];
              name_length++;
            }
          name[name_length] = '\0';
          offset = sf2000_boot_log_append(
            g_boot_log_data, sizeof(g_boot_log_data), offset,
            "LOGBOOT event seq=0x%x kind=0x%x value=0x%x name=%s\n",
            entry->seq, entry->kind, entry->value, name);
        }
    }

  result = sf2000_storage_write_file(SF2000_BOOT_LOG_STD_PATH,
                                     g_boot_log_data, offset);
  sf2000_retained_mark("bootloader-log-save", SF2000_RETAINED_KIND_BOOT,
                       result == 0 ? 1u : 0u);
  return result;
}

static void sf2000_boot_draw_poweroff(struct sf2000_nuttx_frontend *frontend,
                                      int synced, int log_saved)
{
  /* Palette mirrors the sf2000_linux_frontend ui_config defaults. */
  uint16_t background = sf2000_frontend_rgb565(8u, 24u, 16u);
  uint16_t panel = sf2000_frontend_rgb565(16u, 12u, 32u);
  uint16_t header_color = sf2000_frontend_rgb565(255u, 255u, 255u);
  uint16_t text = sf2000_frontend_rgb565(238u, 238u, 238u);
  uint16_t muted = sf2000_frontend_rgb565(148u, 150u, 148u);
  uint16_t accent = sf2000_frontend_rgb565(49u, 186u, 255u);

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_boot_draw_header(frontend, "POWER OFF", NULL, panel, header_color,
                          muted);
  sf2000_nuttx_frontend_draw_text_scaled(
    frontend, 13u, 70u,
    synced ? "Storage flushed - safe to" : "Storage flush failed - do not",
    synced ? text : accent, background, 294u, 1u, 1u);
  sf2000_nuttx_frontend_draw_text_scaled(
    frontend, 13u, 86u,
    synced ? "remove the SD card now" : "remove the card yet",
    synced ? text : accent, background, 294u, 1u, 1u);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 122u,
                                  log_saved ? "Session log written to"
                                            : "Session log NOT written",
                                  log_saved ? muted : accent, background,
                                  294u);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 134u,
                                  log_saved ? "system/bootloader/logboot.txt"
                                            : "- card write failed",
                                  log_saved ? muted : accent, background,
                                  294u);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 150u,
                                  "Power cycle the device to restart",
                                  muted, background, 294u);
  (void)sf2000_nuttx_frontend_present(frontend);
}

static void sf2000_boot_poweroff(struct sf2000_nuttx_frontend *frontend,
                                 struct sf2000_input *input)
{
  int log_saved;
  int synced;

  /* A 128 KB session-log write plus the final FSINFO flush can take a
   * second or two on a slow card, so pet the watchdog around each phase;
   * the storage driver does not pet it and the park loop below only starts
   * petting after this point. */
  sf2000_watchdog_pet();
  log_saved = sf2000_boot_log_save() == 0;
  sf2000_watchdog_pet();
  synced = sf2000_storage_sync();
  sf2000_watchdog_pet();

  sf2000_retained_mark("bootloader-poweroff", SF2000_RETAINED_KIND_BOOT,
                       synced == 0 ? 1u : 0u);
  sf2000_boot_draw_poweroff(frontend, synced == 0, log_saved);
  for (;;)
    {
      sf2000_watchdog_pet();
      sf2000_input_poll(input);
      (void)sf2000_input_buttons(input);
      up_mdelay(SF2000_BOOT_INPUT_INTERVAL_MS);
    }
}

/* ------------------------------------------------------------------
 * Text file reader.
 *
 * A in the explorer opens the selected file through the card backend and
 * shows its text (up to SF2000_BOOT_READER_LIMIT bytes) wrapped to the
 * fixed 5x7 glyph pitch.  Larger files ask for confirmation first and show
 * only the prefix.  The reader is purely visual: it never stages a file
 * into the fastboot window and never touches the boot list.
 */

static void sf2000_boot_reader_sanitize(char *data, size_t *size)
{
  size_t read_index = 0u;
  size_t write_index = 0u;

  while (read_index < *size)
    {
      unsigned char character = (unsigned char)data[read_index++];

      if (character == '\r')
        {
          continue;
        }
      if (character == '\t')
        {
          character = ' ';
        }
      else if (character < 0x20u && character != '\n')
        {
          character = '.';
        }
      else if (character >= 0x80u)
        {
          character = '?';
        }
      data[write_index++] = (char)character;
    }
  *size = write_index;
  data[write_index] = '\0';
}

/* Number of physical lines in the sanitized text.  Every newline ends a
 * line; a trailing partial line counts, a trailing newline does not. */
static size_t sf2000_boot_reader_line_count(const char *data, size_t size)
{
  size_t byte = 0u;
  size_t lines = 0u;

  while (byte < size)
    {
      if (data[byte++] == '\n')
        {
          lines++;
        }
    }
  if (size != 0u && data[size - 1u] != '\n')
    {
      lines++;
    }
  return lines;
}

/* Byte offset where physical line `line_index` starts; equals `size` past
 * the last line. */
static size_t sf2000_boot_reader_line_start(const char *data, size_t size,
                                            size_t line_index)
{
  size_t byte = 0u;
  size_t lines = 0u;

  while (byte < size && lines < line_index)
    {
      if (data[byte++] == '\n')
        {
          lines++;
        }
    }
  return byte;
}

/* Length of one physical line in characters (the byte span up to its
 * terminating newline). */
static size_t sf2000_boot_reader_line_length(const char *data, size_t size,
                                             size_t line_index)
{
  size_t byte = sf2000_boot_reader_line_start(data, size, line_index);
  size_t length = 0u;

  while (byte < size && data[byte] != '\n')
    {
      length++;
      byte++;
    }
  return length;
}

/* Extract one physical line into `line`, skipping the first `skip`
 * characters (horizontal panning).  A line longer than the display width
 * is clipped; an empty line returns 0. */
static size_t sf2000_boot_reader_line(const char *data, size_t size,
                                      size_t line_index, size_t skip,
                                      char *line, size_t capacity)
{
  size_t byte = sf2000_boot_reader_line_start(data, size, line_index);
  size_t count = 0u;
  size_t skipped = 0u;

  while (byte < size && data[byte] != '\n')
    {
      if (skipped < skip)
        {
          skipped++;
        }
      else if (count + 1u < capacity)
        {
          line[count++] = data[byte];
        }
      byte++;
    }
  line[count] = '\0';
  return count;
}

static void sf2000_boot_draw_reader(struct sf2000_nuttx_frontend *frontend,
                                    const char *name, const char *data,
                                    size_t data_size, uint32_t file_size,
                                    size_t scroll, size_t hscroll,
                                    size_t total_lines)
{
  /* Palette mirrors the sf2000_linux_frontend ui_config defaults. */
  uint16_t background = sf2000_frontend_rgb565(8u, 24u, 16u);
  uint16_t panel = sf2000_frontend_rgb565(16u, 12u, 32u);
  uint16_t header_color = sf2000_frontend_rgb565(255u, 255u, 255u);
  uint16_t text = sf2000_frontend_rgb565(238u, 238u, 238u);
  uint16_t muted = sf2000_frontend_rgb565(148u, 150u, 148u);
  uint16_t accent = sf2000_frontend_rgb565(49u, 186u, 255u);
  size_t row;

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_boot_draw_header(frontend, "READING", name, panel, header_color,
                          muted);
  if (data_size == 0u)
    {
      sf2000_nuttx_frontend_draw_text(frontend, 14u, 90u, "File is empty",
                                      muted, background, 292u);
    }
  for (row = 0u; row < SF2000_BOOT_READER_TEXT_LINES; row++)
    {
      char line[SF2000_BOOT_READER_CHARS_PER_LINE + 1u];
      size_t line_index = scroll + row;
      size_t start;
      size_t length;
      size_t visible;

      /* Past the last line (its start byte is at the end of the text); a
       * blank physical line still has a start before the end and is drawn. */
      start = sf2000_boot_reader_line_start(data, data_size, line_index);
      if (start >= data_size)
        {
          break;
        }
      length = sf2000_boot_reader_line_length(data, data_size, line_index);
      visible = length > hscroll ? length - hscroll : 0u;
      (void)sf2000_boot_reader_line(data, data_size, line_index, hscroll,
                                    line, sizeof(line));
      sf2000_nuttx_frontend_draw_text(
        frontend, 10u,
        SF2000_BOOT_READER_TOP + row * SF2000_BOOT_READER_LINE_H, line,
        text, background, 10u + SF2000_BOOT_READER_CHARS_PER_LINE * 6u +
        SF2000_BOOT_READER_CHARS_PER_LINE);
      /* The pan window still has content past the right edge: draw a '>'
       * marker right after the last visible glyph.  draw_text's max_width
       * is an absolute right bound, so pass a real x coordinate. */
      if (visible > SF2000_BOOT_READER_CHARS_PER_LINE)
        {
          sf2000_nuttx_frontend_draw_text(
            frontend, 10u + SF2000_BOOT_READER_CHARS_PER_LINE * 6u,
            SF2000_BOOT_READER_TOP + row * SF2000_BOOT_READER_LINE_H, ">",
            accent, background,
            10u + (SF2000_BOOT_READER_CHARS_PER_LINE + 1u) * 6u + 12u);
        }
      /* Panned right: show a left-edge '<' so the user knows content is
       * hidden on the left. */
      if (hscroll != 0u && visible != 0u)
        {
          sf2000_nuttx_frontend_draw_text(
            frontend, 4u, SF2000_BOOT_READER_TOP + row * SF2000_BOOT_READER_LINE_H,
            "<", accent, background, 16u);
        }
    }
  if (file_size > (uint32_t)data_size)
    {
      char note[64];

      snprintf(note, sizeof(note), "Showing %u of %lu bytes",
               (unsigned int)data_size, (unsigned long)file_size);
      sf2000_nuttx_frontend_draw_text(
        frontend, 10u, SF2000_BOOT_READER_TOP +
        SF2000_BOOT_READER_TEXT_LINES * SF2000_BOOT_READER_LINE_H, note,
        muted, background, 300u);
    }
  sf2000_boot_draw_scrollbar(frontend, total_lines,
                             SF2000_BOOT_READER_TEXT_LINES, scroll, panel,
                             accent);
  sf2000_boot_draw_footer(frontend,
                          "A/B:exit UP/DOWN:scroll LEFT/RIGHT:pan",
                          "", panel, muted);
  (void)sf2000_nuttx_frontend_present(frontend);
}

static void sf2000_boot_draw_reader_confirm(
  struct sf2000_nuttx_frontend *frontend, const char *name, uint32_t size)
{
  /* Palette mirrors the sf2000_linux_frontend ui_config defaults. */
  uint16_t background = sf2000_frontend_rgb565(8u, 24u, 16u);
  uint16_t panel = sf2000_frontend_rgb565(16u, 12u, 32u);
  uint16_t header_color = sf2000_frontend_rgb565(255u, 255u, 255u);
  uint16_t text = sf2000_frontend_rgb565(238u, 238u, 238u);
  uint16_t muted = sf2000_frontend_rgb565(148u, 150u, 148u);
  char line[SF2000_BOOT_OPTION_TEXT_MAX + 2u];

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_boot_draw_header(frontend, "CONFIRM READ", NULL, panel,
                          header_color, muted);
  snprintf(line, sizeof(line), "%.60s", name);
  sf2000_nuttx_frontend_draw_text_scaled(frontend, 13u, 58u, line, text,
                                         background, 294u, 1u, 1u);
  snprintf(line, sizeof(line), "%lu bytes", (unsigned long)size);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 76u, line, muted,
                                  background, 294u);
  snprintf(line, sizeof(line),
           "File is larger than the reader limit");
  sf2000_nuttx_frontend_draw_text_scaled(frontend, 13u, 100u, line, text,
                                         background, 294u, 1u, 1u);
  snprintf(line, sizeof(line), "Only the first %u bytes will be shown",
           (unsigned int)SF2000_BOOT_READER_LIMIT);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 112u, line, muted,
                                  background, 294u);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 150u,
                                  "A: Read   B: Cancel", muted,
                                  background, 294u);
  (void)sf2000_nuttx_frontend_present(frontend);
}

/* Ask before reading a file larger than the reader limit.  Returns 1 to
 * proceed, 0 to cancel.  A timeout cancels by default so an unheld device
 * never spends time staging a huge file. */
static int sf2000_boot_reader_confirm(struct sf2000_nuttx_frontend *frontend,
                                      struct sf2000_input *input,
                                      const char *name, uint32_t size)
{
  unsigned int ticks = SF2000_BOOT_CONFIRM_TIMEOUT_MS /
                       SF2000_BOOT_INPUT_INTERVAL_MS;
  uint32_t previous;

  sf2000_retained_mark("bootloader-reader-confirm",
                       SF2000_RETAINED_KIND_BOOT, size);
  sf2000_boot_draw_reader_confirm(frontend, name, size);
  sf2000_input_poll(input);
  previous = sf2000_input_buttons(input);
  for (;;)
    {
      uint32_t current;
      uint32_t pressed;

      sf2000_watchdog_pet();
      sf2000_input_poll(input);
      current = sf2000_input_buttons(input);
      pressed = current & ~previous;
      previous = current;
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_A)) != 0u)
        {
          return 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_B)) != 0u)
        {
          return 0;
        }
      if (ticks == 0u)
        {
          return 0;
        }
      ticks--;
      up_mdelay(SF2000_BOOT_INPUT_INTERVAL_MS);
    }
}

/* Read and show the selected file.  The A press that opened the reader is
 * seeded into the edge history so it cannot exit immediately. */
static void sf2000_boot_reader(struct sf2000_nuttx_frontend *frontend,
                               struct sf2000_input *input, const char *path,
                               const char *name, uint32_t file_size)
{
  size_t data_size = 0u;
  size_t total_lines;
  size_t longest_line = 0u;
  size_t scroll = 0u;
  size_t hscroll = 0u;
  size_t line;
  uint32_t previous = 0u;
  uint32_t previous_directional = 0u;
  unsigned int repeat_ticks = 0u;
  int redraw = 1;

  /* Start from a blank buffer so a short or failing read can never leave
   * the previous file's bytes visible through the reader. */
  memset(g_boot_reader_data, 0, sizeof(g_boot_reader_data));
  if (sf2000_storage_read_prefix(path, g_boot_reader_data,
                                 SF2000_BOOT_READER_LIMIT,
                                 &data_size) != 0)
    {
      strcpy(g_boot_status, "Read failed");
      return;
    }
  sf2000_boot_reader_sanitize(g_boot_reader_data, &data_size);
  total_lines = sf2000_boot_reader_line_count(g_boot_reader_data, data_size);
  /* The horizontal pan ceiling: the right edge must be able to reach the
   * end of the longest line in the file. */
  for (line = 0u; line < total_lines; line++)
    {
      size_t length = sf2000_boot_reader_line_length(g_boot_reader_data,
                                                     data_size, line);

      if (length > longest_line)
        {
          longest_line = length;
        }
    }
  sf2000_retained_mark("bootloader-reader-open", SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)data_size);
  sf2000_input_poll(input);
  previous = sf2000_input_buttons(input);
  for (;;)
    {
      uint32_t current;
      uint32_t pressed;
      uint32_t directional;

      sf2000_watchdog_pet();
      sf2000_input_poll(input);
      current = sf2000_input_buttons(input);
      pressed = current & ~previous;
      directional = current & SF2000_BOOT_DIRECTION_MASK;
      if (directional == 0u)
        {
          repeat_ticks = 0u;
        }
      else if (directional != previous_directional)
        {
          repeat_ticks = SF2000_BOOT_REPEAT_DELAY_TICKS;
        }
      else if (repeat_ticks != 0u)
        {
          repeat_ticks--;
        }
      else
        {
          pressed |= directional;
          repeat_ticks = SF2000_BOOT_REPEAT_INTERVAL_TICKS - 1u;
        }
      previous = current;
      previous_directional = directional;

      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_UP)) != 0u)
        {
          if (scroll != 0u)
            {
              scroll--;
              redraw = 1;
            }
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_DOWN)) != 0u &&
          scroll + SF2000_BOOT_READER_TEXT_LINES < total_lines)
        {
          scroll++;
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_LEFT)) != 0u)
        {
          size_t step = hscroll > SF2000_BOOT_READER_CHARS_PER_LINE / 2u ?
            SF2000_BOOT_READER_CHARS_PER_LINE / 2u : hscroll;

          if (step != 0u)
            {
              hscroll -= step;
              redraw = 1;
            }
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_RIGHT)) != 0u)
        {
          size_t ceiling = longest_line > SF2000_BOOT_READER_CHARS_PER_LINE ?
            longest_line - SF2000_BOOT_READER_CHARS_PER_LINE : 0u;
          size_t step = hscroll + SF2000_BOOT_READER_CHARS_PER_LINE / 2u <
                        ceiling ? SF2000_BOOT_READER_CHARS_PER_LINE / 2u :
                        ceiling - hscroll;

          if (step != 0u)
            {
              hscroll += step;
              redraw = 1;
            }
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_A)) != 0u ||
          (pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_B)) != 0u)
        {
          sf2000_retained_mark("bootloader-reader-exit",
                               SF2000_RETAINED_KIND_BOOT,
                               (uint32_t)scroll);
          g_boot_status[0] = '\0';
          return;
        }
      if (redraw)
        {
          sf2000_boot_draw_reader(frontend, name, g_boot_reader_data,
                                  data_size, file_size, scroll, hscroll,
                                  total_lines);
          redraw = 0;
        }
      up_mdelay(SF2000_BOOT_INPUT_INTERVAL_MS);
    }
}

static int sf2000_boot_append(const char *name)
{
  size_t length = strlen(g_boot_path);
  size_t name_length = strlen(name);

  if (length + name_length + 2u > sizeof(g_boot_path))
    return -1;
  if (length != 0u && g_boot_path[length - 1u] != '/')
    g_boot_path[length++] = '/';
  memcpy(g_boot_path + length, name, name_length + 1u);
  return 0;
}

static int sf2000_boot_child_path(char *destination, size_t capacity,
                                  const char *name)
{
  size_t path_length = strlen(g_boot_path);
  size_t name_length = strlen(name);
  size_t separator = path_length != 0u &&
                     g_boot_path[path_length - 1u] != '/' ? 1u : 0u;

  if (path_length + separator + name_length + 1u > capacity)
    return -1;
  memcpy(destination, g_boot_path, path_length);
  if (separator != 0u)
    destination[path_length++] = '/';
  memcpy(destination + path_length, name, name_length + 1u);
  return 0;
}

static void sf2000_boot_parent(void)
{
  size_t length;

  if (sf2000_boot_is_root())
    {
      strcpy(g_boot_status, "Already at card root");
      return;
    }
  length = strlen(g_boot_path);
  while (length != 0u && g_boot_path[length - 1u] == '/')
    g_boot_path[--length] = '\0';
  while (length != 0u && g_boot_path[length - 1u] != '/')
    g_boot_path[--length] = '\0';
  if (length == 0u)
    strcpy(g_boot_path, "/media/mmcblk0/");
  else
    g_boot_path[length] = '\0';
  g_boot_status[0] = '\0';
}

static int sf2000_boot_ends_with_ci(const char *name, const char *suffix)
{
  size_t name_length = strlen(name);
  size_t suffix_length = strlen(suffix);
  size_t i;

  if (name_length < suffix_length)
    return 0;
  name += name_length - suffix_length;
  for (i = 0; i < suffix_length; i++)
    {
      char left = name[i];
      char right = suffix[i];
      if (left >= 'A' && left <= 'Z')
        left = (char)(left + ('a' - 'A'));
      if (right >= 'A' && right <= 'Z')
        right = (char)(right + ('a' - 'A'));
      if (left != right)
        return 0;
    }
  return 1;
}

static int sf2000_boot_text_equal_ci(const char *left, const char *right)
{
  while (*left != '\0' && *right != '\0')
    {
      char left_char = *left++;
      char right_char = *right++;

      if (left_char >= 'A' && left_char <= 'Z')
        left_char = (char)(left_char + ('a' - 'A'));
      if (right_char >= 'A' && right_char <= 'Z')
        right_char = (char)(right_char + ('a' - 'A'));
      if (left_char != right_char)
        return 0;
    }
  return *left == '\0' && *right == '\0';
}

static char *sf2000_boot_trim(char *text)
{
  char *end;

  while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n')
    text++;
  end = text + strlen(text);
  while (end != text &&
         (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' ||
          end[-1] == '\n'))
    end--;
  *end = '\0';
  return text;
}

static int sf2000_boot_option_path(char *destination, size_t capacity,
                                   const char *option)
{
  static const char root[] = "/media/mmcblk0/";
  static const char *const explicit_roots[] =
    {
      "/media/mmcblk0",
      "/media/mmcblk0p1",
      "/media/mmcblk0p2",
      "/mnt/sd"
    };
  size_t i;
  int written;

  if (destination == NULL || option == NULL || option[0] == '\0')
    return -1;

  /* Preserve a fully-qualified OS mount path.  This is useful when a card
   * exposes multiple partitions; the normal spelling remains relative to
   * the primary card root. */
  for (i = 0u; i < sizeof(explicit_roots) / sizeof(explicit_roots[0]); i++)
    {
      size_t length = strlen(explicit_roots[i]);

      if (strcmp(option, explicit_roots[i]) == 0)
        {
          written = snprintf(destination, capacity, "%s/",
                             explicit_roots[i]);
          return written >= 0 && (size_t)written < capacity ? 0 : -1;
        }
      if (strncmp(option, explicit_roots[i], length) == 0 &&
          option[length] == '/')
        {
          written = snprintf(destination, capacity, "%s", option);
          return written >= 0 && (size_t)written < capacity ? 0 : -1;
        }
    }

  if (option[0] == '/')
    {
      written = snprintf(destination, capacity, "%s%s", root, option + 1u);
    }
  else
    {
      written = snprintf(destination, capacity, "%s%s", root, option);
    }
  return written >= 0 && (size_t)written < capacity ? 0 : -1;
}

static int sf2000_boot_config_add(const char *line)
{
  struct sf2000_boot_option *option;

  if (line == NULL || line[0] == '\0')
    return 0;
  if (g_boot_option_count >=
      sizeof(g_boot_options) / sizeof(g_boot_options[0]))
    return -1;
  option = &g_boot_options[g_boot_option_count++];
  memset(option, 0, sizeof(*option));
  if (sf2000_boot_text_equal_ci(line, "explore"))
    {
      strcpy(option->text, "explore");
      option->explore = 1u;
      return 0;
    }
  if (strlen(line) > SF2000_BOOT_OPTION_TEXT_MAX ||
      sf2000_boot_option_path(option->path, sizeof(option->path), line) != 0)
    {
      g_boot_option_count--;
      return -1;
    }
  strcpy(option->text, line);
  return 0;
}

/* The label of the built-in menu-delay editor, kept current with the
 * configured countdown. */
static void sf2000_boot_delay_text(struct sf2000_boot_option *option)
{
  if (g_boot_config_delay == SF2000_BOOT_DELAY_WAIT_FOREVER)
    snprintf(option->text, sizeof(option->text), "Menu delay: infinite");
  else if (g_boot_config_delay == 0u)
    snprintf(option->text, sizeof(option->text), "Menu delay: instant");
  else
    snprintf(option->text, sizeof(option->text), "Menu delay: %us",
             g_boot_config_delay);
}

/* The option menu always shows three built-in entries that are never
 * written back to boot.cfg: the explorer sentinel (returns to the file
 * browser), the menu-delay editor (adjusted with the d-pad LEFT/RIGHT), and
 * the power-off sentinel (flushes the card and parks the device so it can
 * be removed safely).  ensure_sentinels is idempotent so it can be called
 * both after a config load and when the menu is entered without any config
 * at all.  The power-off entry is pinned last so it can never be the
 * default auto-boot target. */
static int sf2000_boot_menu_ensure_sentinels(void)
{
  size_t i;
  int have_explore = 0;
  int have_delay_edit = 0;
  int have_shutdown = 0;

  for (i = 0u; i < g_boot_option_count; i++)
    {
      if (g_boot_options[i].explore)
        {
          have_explore = 1;
        }
      if (g_boot_options[i].delay_edit)
        {
          have_delay_edit = 1;
        }
      if (g_boot_options[i].shutdown)
        {
          have_shutdown = 1;
        }
    }
  if (!have_explore &&
      g_boot_option_count < sizeof(g_boot_options) / sizeof(g_boot_options[0]))
    {
      if (sf2000_boot_config_add("explore") != 0)
        {
          return -1;
        }
    }
  /* The menu-delay editor sits between the explore and power-off
   * sentinels.  It is never persisted and cannot be moved or removed. */
  if (!have_delay_edit &&
      g_boot_option_count < sizeof(g_boot_options) / sizeof(g_boot_options[0]))
    {
      struct sf2000_boot_option *option = &g_boot_options[g_boot_option_count];

      memset(option, 0, sizeof(*option));
      option->delay_edit = 1u;
      sf2000_boot_delay_text(option);
      g_boot_option_count++;
    }
  if (!have_shutdown &&
      g_boot_option_count < sizeof(g_boot_options) / sizeof(g_boot_options[0]))
    {
      struct sf2000_boot_option *option = &g_boot_options[g_boot_option_count];

      memset(option, 0, sizeof(*option));
      strcpy(option->text, "Power off (safe to remove card)");
      option->shutdown = 1u;
      g_boot_option_count++;
    }
  return 0;
}

static int sf2000_boot_config_finish(void)
{
  size_t i;

  /* Keep exactly one explorer entry, and make it the final real menu item
   * even when a hand-edited file placed it earlier in the list. */
  for (i = 0u; i < g_boot_option_count; )
    {
      size_t next;

      if (!g_boot_options[i].explore)
        {
          i++;
          continue;
        }
      for (next = i + 1u; next < g_boot_option_count; next++)
        g_boot_options[next - 1u] = g_boot_options[next];
      g_boot_option_count--;
    }
  return sf2000_boot_menu_ensure_sentinels();
}

/* Ensure the bootloader's working area exists on the card: the
 * system/bootloader directory and the preallocated bootlog.txt that the
 * ROM-phase loader recovers as its N+1 log.  The ROM loader cannot create
 * directories or files, so NuttX prepares them once; the first boot after
 * flashing still falls back to the SD-root bootlog.txt and later boots use
 * the new location. */
static int sf2000_boot_ensure_system_dir(void)
{
  static uint8_t g_boot_log_probe[512u]
    __attribute__((aligned(16u)));
  size_t probe = 0u;
  uint32_t ensure_mkdir_ms = sf2000_boot_elapsed_ms();

  if (sf2000_storage_mkdir(SF2000_BOOT_SYSTEM_DIR) != 0 ||
      sf2000_storage_mkdir(SF2000_BOOT_SYSTEM_BOOTLOADER_DIR) != 0)
    {
      sf2000_retained_mark("bootloader-ensure-dir",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      return -1;
    }
  /* Per-phase ensure timing so a slow boot can be pinned down without
   * decoding the whole ring: dirs (mkdir zeroing) vs log preallocation. */
  sf2000_retained_mark("bootloader-ensure-dir-ms",
                       SF2000_RETAINED_KIND_BOOT,
                       sf2000_boot_elapsed_ms() - ensure_mkdir_ms);
  if (sf2000_storage_read_prefix(SF2000_BOOT_LOG_PATH, g_boot_log_probe,
                                 sizeof(g_boot_log_probe), &probe) != 0 ||
      probe != sizeof(g_boot_log_probe))
    {
      uint32_t ensure_log_ms = sf2000_boot_elapsed_ms();

      if (sf2000_storage_preallocate(SF2000_BOOT_LOG_PATH,
                                     SF2000_BOOT_LOG_SIZE) != 0)
        {
          sf2000_retained_mark("bootloader-ensure-log",
                               SF2000_RETAINED_KIND_BOOT, 1u);
          return -1;
        }
      sf2000_retained_mark("bootloader-ensure-log-ms",
                           SF2000_RETAINED_KIND_BOOT,
                           sf2000_boot_elapsed_ms() - ensure_log_ms);
      sf2000_retained_mark("bootloader-ensure-log-created",
                           SF2000_RETAINED_KIND_BOOT, 1u);
    }
  return 0;
}

static int sf2000_boot_config_load(unsigned int *delay_seconds)
{
  size_t size = 0u;
  size_t offset = 0u;
  int have_delay = 0;
  char *cursor;

  g_boot_option_count = 0u;
  memset(g_boot_options, 0, sizeof(g_boot_options));
  g_boot_sort_mode = SF2000_BOOT_SORT_DIRS;
  if (sf2000_storage_read_file(SF2000_BOOT_CONFIG_PATH,
                               g_boot_config_data,
                               sizeof(g_boot_config_data) - 1u,
                               &size) != 0 || size == 0u)
    {
      size = 0u;
      /* Legacy cards keep their config in bios/boot.cfg; read it so an
       * existing setup survives the move to system/bootloader.  The first
       * save then writes the new location and later boots read it there. */
      if (sf2000_storage_read_file(SF2000_BOOT_CONFIG_LEGACY_PATH,
                                   g_boot_config_data,
                                   sizeof(g_boot_config_data) - 1u,
                                   &size) != 0 || size == 0u)
        {
          sf2000_retained_mark("bootloader-config-missing",
                               SF2000_RETAINED_KIND_BOOT, 1u);
          return -1;
        }
      sf2000_retained_mark("bootloader-config-legacy",
                           SF2000_RETAINED_KIND_BOOT, 1u);
    }
  g_boot_config_data[size] = '\0';
  cursor = g_boot_config_data;
  while (offset < size)
    {
      char *line = cursor;
      char *end = strchr(line, '\n');
      char *trimmed;

      if (end == NULL)
        {
          cursor += strlen(cursor);
          offset = size;
        }
      else
        {
          *end = '\0';
          cursor = end + 1u;
          offset = (size_t)(cursor - g_boot_config_data);
        }
      trimmed = sf2000_boot_trim(line);
      if (trimmed[0] == '\0' || trimmed[0] == '#')
        continue;
      /* sort= is recognized in any position so a hand-edited file is not
       * rejected just because the lines were reordered. */
      if (strncmp(trimmed, "sort=", 5u) == 0)
        {
          const char *value = trimmed + 5u;

          if (sf2000_boot_text_equal_ci(value, "dirs"))
            g_boot_sort_mode = SF2000_BOOT_SORT_DIRS;
          else if (sf2000_boot_text_equal_ci(value, "name"))
            g_boot_sort_mode = SF2000_BOOT_SORT_NAME;
          else if (sf2000_boot_text_equal_ci(value, "none"))
            g_boot_sort_mode = SF2000_BOOT_SORT_NONE;
          sf2000_retained_mark("bootloader-config-sort",
                               SF2000_RETAINED_KIND_BOOT,
                               g_boot_sort_mode);
          continue;
        }
      if (!have_delay)
        {
          char *number = trimmed;
          char *end_number;
          unsigned long parsed;

          /* Both the bare-number legacy form and the self-documenting
           * delay=NNN form are accepted; -1 means wait for input forever
           * and 0 boots the default entry immediately. */
          if (strncmp(trimmed, "delay=", 6u) == 0)
            number = trimmed + 6u;
          if (number[0] == '-' && number[1] == '1' && number[2] == '\0')
            {
              if (delay_seconds != NULL)
                *delay_seconds = SF2000_BOOT_DELAY_WAIT_FOREVER;
              g_boot_config_delay = SF2000_BOOT_DELAY_WAIT_FOREVER;
              have_delay = 1;
              continue;
            }
          if (number[0] < '0' || number[0] > '9')
            {
              sf2000_retained_mark("bootloader-config-invalid",
                                   SF2000_RETAINED_KIND_BOOT, 3u);
              return -1;
            }
          parsed = strtoul(number, &end_number, 10);

          end_number = sf2000_boot_trim(end_number);
          if (end_number == number || *end_number != '\0' ||
              parsed > SF2000_BOOT_DELAY_MAX)
            {
              sf2000_retained_mark("bootloader-config-invalid",
                                   SF2000_RETAINED_KIND_BOOT, 1u);
              return -1;
            }
          if (delay_seconds != NULL)
            *delay_seconds = (unsigned int)parsed;
          g_boot_config_delay = (unsigned int)parsed;
          have_delay = 1;
          continue;
        }
      if (sf2000_boot_config_add(trimmed) != 0)
        {
          sf2000_retained_mark("bootloader-config-invalid",
                               SF2000_RETAINED_KIND_BOOT,
                               (uint32_t)g_boot_option_count);
          return -1;
        }
    }
  if (!have_delay)
    {
      sf2000_retained_mark("bootloader-config-invalid",
                           SF2000_RETAINED_KIND_BOOT, 2u);
      return -1;
    }
  if (sf2000_boot_config_finish() != 0)
    {
      sf2000_retained_mark("bootloader-config-invalid",
                           SF2000_RETAINED_KIND_BOOT,
                           (uint32_t)g_boot_option_count);
      return -1;
    }
  sf2000_retained_mark("bootloader-config-delay", SF2000_RETAINED_KIND_BOOT,
                       delay_seconds != NULL ? *delay_seconds : 0u);
  {
    /* Count the entries that are part of the persisted config: only the
     * real boot-list entries.  The explore, delay-edit and power-off
     * entries are menu-only and never written to boot.cfg. */
    size_t real_options = 0u;
    size_t entry;

    for (entry = 0u; entry < g_boot_option_count; entry++)
      {
        if (!g_boot_options[entry].explore &&
            !g_boot_options[entry].delay_edit &&
            !g_boot_options[entry].shutdown)
          {
            real_options++;
          }
      }
    sf2000_retained_mark("bootloader-config-options",
                         SF2000_RETAINED_KIND_BOOT,
                         (uint32_t)real_options);
  }
  return g_boot_option_count != 0u ? 0 : -1;
}

/* Serialize the in-memory boot list back to system/bootloader/boot.cfg in
 * the self-documenting format: a comment header, delay=NNN, the sort mode,
 * then one file path per line.  The explore and power-off sentinels are
 * menu-only and never persisted.  The storage writer rewrites an existing
 * file in place (growing its cluster chain when needed) and creates the
 * file when the card has none, so persistence works on any card.  The
 * working directory is ensured first so a save without a preceding
 * successful load still lands in the right place.  Returns 0 on success,
 * -1 on write failure, -2 when the serialized config would exceed the read
 * buffer. */
static int sf2000_boot_config_save(void)
{
  static const char *const sort_names[SF2000_BOOT_SORT_COUNT] =
    { "dirs", "name", "none" };
  static const char header[] =
    "# sf2000_bootloader configuration\n"
    "# --------------------------------\n"
    "# delay=: seconds to wait on the menu before the first boot-list\n"
    "#         entry starts automatically (0 = boot it instantly,\n"
    "#         -1 = wait for input forever).\n"
    "# sort=:  file browser order: dirs (folders first), name\n"
    "#         (alphabetical) or none (directory order).\n"
    "# Remaining lines: the boot list, one file path per line, relative\n"
    "# to the SD card root.  The first entry is the default and boots\n"
    "# when the timeout expires.  Lines starting with '#' are comments.\n"
    "# To add a system, just insert its path on its own line, e.g.:\n"
    "#   games/MyGame.bin\n";
  size_t offset = 0u;
  size_t i;
  int result;

  if (sizeof(header) >= sizeof(g_boot_config_data))
    return -2;
  memcpy(g_boot_config_data, header, sizeof(header) - 1u);
  offset = sizeof(header) - 1u;
  if (g_boot_config_delay == SF2000_BOOT_DELAY_WAIT_FOREVER)
    {
      offset += (size_t)snprintf(g_boot_config_data + offset,
                                 sizeof(g_boot_config_data) - offset,
                                 "delay=-1\n");
    }
  else
    {
      offset += (size_t)snprintf(g_boot_config_data + offset,
                                 sizeof(g_boot_config_data) - offset,
                                 "delay=%u\n", g_boot_config_delay);
    }
  if (offset >= sizeof(g_boot_config_data))
    return -2;
  if (g_boot_sort_mode < SF2000_BOOT_SORT_COUNT)
    {
      offset += (size_t)snprintf(g_boot_config_data + offset,
                                 sizeof(g_boot_config_data) - offset,
                                 "sort=%s\n", sort_names[g_boot_sort_mode]);
    }
  for (i = 0u; i < g_boot_option_count && offset < sizeof(g_boot_config_data);
       i++)
    {
      size_t line_length;

      /* The explore, delay-edit and power-off entries are menu-only and
       * never reach the persisted file. */
      if (g_boot_options[i].explore || g_boot_options[i].delay_edit ||
          g_boot_options[i].shutdown)
        {
          continue;
        }
      line_length = strlen(g_boot_options[i].text);
      if (offset + line_length + 2u >= sizeof(g_boot_config_data))
        return -2;
      memcpy(g_boot_config_data + offset, g_boot_options[i].text,
             line_length);
      offset += line_length;
      g_boot_config_data[offset++] = '\n';
    }
  if (offset >= sizeof(g_boot_config_data))
    return -2;
  g_boot_config_data[offset] = '\0';
  sf2000_retained_mark("bootloader-config-save-bytes",
                       SF2000_RETAINED_KIND_BOOT, (uint32_t)offset);
  if (sf2000_boot_ensure_system_dir() != 0)
    {
      sf2000_retained_mark("bootloader-config-save-nodir",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      return -1;
    }
  result = sf2000_storage_write_file(SF2000_BOOT_CONFIG_PATH,
                                     g_boot_config_data, offset);
  if (result != 0)
    {
      sf2000_retained_mark("bootloader-config-save-fail",
                           SF2000_RETAINED_KIND_BOOT,
                           (uint32_t)-result);
      return result;
    }
  sf2000_retained_mark("bootloader-config-saved",
                       SF2000_RETAINED_KIND_BOOT, (uint32_t)offset);
  return 0;
}

/* Map a boot.cfg persistence result to a one-line status message. */
static void sf2000_boot_config_save_status(int result, const char *success)
{
  if (result == 0)
    {
      strcpy(g_boot_status, success);
    }
  else if (result == -3)
    {
      strcpy(g_boot_status, "bios/ missing on card");
    }
  else if (result == -5)
    {
      strcpy(g_boot_status, "card full");
    }
  else if (result == -2)
    {
      strcpy(g_boot_status, "boot.cfg too large");
    }
  else
    {
      strcpy(g_boot_status, "boot.cfg write failed");
    }
}

/* The boot-list spelling of an explorer file: the path relative to the
 * card root, which is the persistent boot.cfg line shape. */
static int sf2000_boot_relative_name(const char *name, char *destination,
                                     size_t capacity)
{
  static const char root[] = "/media/mmcblk0/";
  size_t root_length = strlen(root);
  size_t relative_length;

  if (sf2000_boot_child_path(destination, capacity, name) != 0)
    return -1;
  if (strncmp(destination, root, root_length) == 0)
    memmove(destination, destination + root_length,
            strlen(destination) - root_length + 1u);
  else if (destination[0] == '/')
    memmove(destination, destination + 1u, strlen(destination));
  relative_length = strlen(destination);
  if (relative_length == 0u ||
      relative_length > SF2000_BOOT_OPTION_TEXT_MAX)
    return -1;
  return 0;
}

/* Append the selected explorer file to the boot list.  The persisted line is
 * the path relative to the card root so a hand-edited boot.cfg keeps its
 * shape; sf2000_boot_option_path() maps it back to a full path on load.
 * Returns 0 when added, 1 when already present, -1 when the list is full.
 *
 * Note: the delay-edit and power-off sentinels are appended after the
 * explore sentinel at config load, so an in-session add lands after them
 * (the sentinels are not re-pinned until the next boot re-runs
 * config_finish).  This is harmless and self-corrects on reload; do not
 * "fix" it without re-validating the qemu-mkdir-write-smoke navigation. */
static int sf2000_boot_add_to_options(const char *name)
{
  char relative[SF2000_BOOT_PATH_MAX];
  struct sf2000_boot_option *option;
  size_t i;

  if (sf2000_boot_relative_name(name, relative, sizeof(relative)) != 0)
    return -1;
  /* Skip a duplicate before the capacity check: a file already in a full
   * boot list must still report "already present" so that SELECT can
   * remove it. */
  for (i = 0u; i < g_boot_option_count; i++)
    {
      if (sf2000_boot_text_equal_ci(g_boot_options[i].text, relative))
        return 1;
    }
  if (g_boot_option_count >=
      sizeof(g_boot_options) / sizeof(g_boot_options[0]))
    return -1;
  option = &g_boot_options[g_boot_option_count++];
  memset(option, 0, sizeof(*option));
  strcpy(option->text, relative);
  if (sf2000_boot_option_path(option->path, sizeof(option->path),
                              relative) != 0)
    {
      g_boot_option_count--;
      return -1;
    }
  sf2000_retained_mark("bootloader-option-added",
                       SF2000_RETAINED_KIND_BOOT,
                       sf2000_storage_path_hash(relative));
  return 0;
}

/* Move a boot-list entry one position up (-1) or down (+1).  The explore
 * sentinel is pinned last by sf2000_boot_config_finish on load, so moves
 * never cross it. */
static int sf2000_boot_option_move(size_t *selected, int direction)
{
  size_t index = *selected;

  if (index >= g_boot_option_count || g_boot_options[index].explore ||
      g_boot_options[index].delay_edit || g_boot_options[index].shutdown)
    return -1;
  if (direction < 0)
    {
      if (index == 0u)
        return -1;
      {
        struct sf2000_boot_option option = g_boot_options[index];

        g_boot_options[index] = g_boot_options[index - 1u];
        g_boot_options[index - 1u] = option;
      }
      (*selected)--;
    }
  else
    {
      if (index + 1u >= g_boot_option_count ||
          g_boot_options[index + 1u].explore ||
          g_boot_options[index + 1u].delay_edit ||
          g_boot_options[index + 1u].shutdown)
        return -1;
      {
        struct sf2000_boot_option option = g_boot_options[index];

        g_boot_options[index] = g_boot_options[index + 1u];
        g_boot_options[index + 1u] = option;
      }
      (*selected)++;
    }
  return 0;
}

/* Remove a boot-list entry (never a menu-only sentinel). */
static int sf2000_boot_option_remove(size_t selected)
{
  size_t i;

  if (selected >= g_boot_option_count ||
      g_boot_options[selected].explore ||
      g_boot_options[selected].delay_edit ||
      g_boot_options[selected].shutdown)
    return -1;
  for (i = selected + 1u; i < g_boot_option_count; i++)
    g_boot_options[i - 1u] = g_boot_options[i];
  g_boot_option_count--;
  return 0;
}

/* Explorer SELECT: toggle the selected file's membership in the boot list.
 * Returns 1 when added, 0 when removed, -1 when the list is full, -2 on
 * any other error. */
static int sf2000_boot_toggle_option(const char *name)
{
  char relative[SF2000_BOOT_PATH_MAX];
  size_t i;
  int added = sf2000_boot_add_to_options(name);

  if (added == 0)
    {
      return 1;
    }
  if (added != 1)
    {
      return -1;
    }
  /* Already present: remove it. */
  if (sf2000_boot_relative_name(name, relative, sizeof(relative)) != 0)
    {
      return -2;
    }
  for (i = 0u; i < g_boot_option_count; i++)
    {
      if (!g_boot_options[i].explore && !g_boot_options[i].shutdown &&
          sf2000_boot_text_equal_ci(g_boot_options[i].text, relative))
        {
          if (sf2000_boot_option_remove(i) != 0)
            {
              return -2;
            }
          sf2000_retained_mark("bootloader-option-removed",
                               SF2000_RETAINED_KIND_BOOT,
                               sf2000_storage_path_hash(relative));
          return 0;
        }
    }
  return -2;
}

static int sf2000_boot_is_file(const struct sf2000_storage_entry *entry)
{
  return entry != NULL && !entry->directory;
}

static uint32_t sf2000_boot_le32(const uint8_t *data)
{
  return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
         ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

/* ------------------------------------------------------------------
 * OS-image classification and boot confirmation.
 *
 * The explorer boots any selected file through the vendor fastboot ABI,
 * so a data file (text, log, media) selected by accident would be staged
 * and jumped into, freezing the device on garbage.  Before staging, read
 * a small window of the file and classify it:
 *   - ELF magic 0x7f 'E' 'L' 'F' is an executable no matter the name;
 *   - an .asd container must have a plausible MIPS32 instruction at the
 *     vendor entry slot (payload offset 0xe00, file offset 0x1000);
 *   - a flat .bin must start with two plausible MIPS32 instruction words
 *     (nop / mfc0 / lui / j / beq ... are the observed entries).
 * Anything that fails the probe is gated behind an explicit A/B
 * confirmation; the countdown auto-boot refuses it outright so a stale
 * boot.cfg entry cannot hang a hands-free boot.
 * ------------------------------------------------------------------ */

static int sf2000_boot_word_mips_like(uint32_t word)
{
  uint32_t opcode = word >> 26u;

  /* Valid MIPS32r1 opcode fields: R-type/regimm/j/jal, branches, the
   * arithmetic/immediate family, coprocessors, and the load/store set.
   * Two consecutive words from this set are a strong code signal; plain
   * ASCII or binary data almost never decodes as two instructions. */
  switch (opcode)
    {
      case 0x00u: case 0x01u: case 0x02u: case 0x03u:
      case 0x04u: case 0x05u: case 0x06u: case 0x07u:
      case 0x08u: case 0x09u: case 0x0au: case 0x0bu:
      case 0x0cu: case 0x0du: case 0x0eu: case 0x0fu:
      case 0x10u: case 0x11u: case 0x12u: case 0x13u:
      case 0x14u: case 0x15u: case 0x16u: case 0x17u:
      case 0x20u: case 0x21u: case 0x22u: case 0x23u:
      case 0x24u: case 0x25u: case 0x26u:
      case 0x28u: case 0x29u: case 0x2au: case 0x2bu:
      case 0x2du: case 0x2eu: case 0x2fu:
      case 0x30u: case 0x31u: case 0x33u:
      case 0x38u: case 0x39u:
        return 1;
      default:
        return 0;
    }
}

/* Every printable ASCII byte 0x20..0x7e shifts right into a valid MIPS
 * opcode field (0x08..0x1f), so a word of four printable characters would
 * pass the opcode whitelist alone and let timestamp logs or digit text
 * masquerade as code.  Real MIPS entry code always carries a
 * non-printable byte (nop's zero fields, lui's high immediates like
 * 0x879f, mfc0's zero/status fields), so reject all-printable words. */
static int sf2000_boot_word_ascii_text(uint32_t word)
{
  unsigned int i;

  for (i = 0u; i < 4u; i++)
    {
      uint8_t byte = (uint8_t)(word & 0xffu);

      if (byte < 0x20u || byte > 0x7eu)
        {
          return 0;
        }
      word >>= 8u;
    }
  return 1;
}

/* Count distinct 32-bit values among words[0..count). */
static unsigned int sf2000_boot_distinct_words(const uint32_t *words,
                                               unsigned int count)
{
  unsigned int distinct = 0u;
  unsigned int i;
  unsigned int j;

  for (i = 0u; i < count; i++)
    {
      int seen = 0;

      for (j = 0u; j < i; j++)
        {
          if (words[j] == words[i])
            {
              seen = 1;
              break;
            }
        }
      if (!seen)
        {
          distinct++;
        }
    }
  return distinct;
}

/* Score a run of little-endian words as boot code.  Three independent
 * signals guard against preallocated/log files:
 *   - at least min_like words must decode as a plausible MIPS opcode and
 *     carry a non-printable byte (real entry: nop; mfc0; andi; beq ...);
 *   - at least min_distinct distinct word values (a zero/preallocated
 *     file is uniform and fails this);
 *   - printable-ASCII bytes must stay below max_pct_printable (real code
 *     is ~3-25% printable, text/log content is 80%+).
 * Returns 1 if the window looks like executable code, else 0. */
static int sf2000_boot_words_like_code(const uint8_t *probe, size_t size,
                                       size_t offset, unsigned int count,
                                       unsigned int min_like,
                                       unsigned int min_distinct,
                                       unsigned int max_pct_printable)
{
  uint32_t words[8];
  unsigned int i;
  unsigned int like = 0u;
  unsigned int printable_bytes = 0u;

  if (count > 8u)
    {
      count = 8u;
    }
  if (size < offset + 4u * count)
    {
      return 0;
    }
  for (i = 0u; i < count; i++)
    {
      uint32_t word = sf2000_boot_le32(probe + offset + 4u * i);
      uint32_t scan = word;
      unsigned int j;

      words[i] = word;
      if (sf2000_boot_word_mips_like(word) &&
          !sf2000_boot_word_ascii_text(word))
        {
          like++;
        }
      for (j = 0u; j < 4u; j++)
        {
          uint8_t byte = (uint8_t)(scan & 0xffu);

          if (byte >= 0x20u && byte <= 0x7eu)
            {
              printable_bytes++;
            }
          scan >>= 8u;
        }
    }
  if (like < min_like)
    {
      return 0;
    }
  if (sf2000_boot_distinct_words(words, count) < min_distinct)
    {
      return 0;
    }
  if ((printable_bytes * 100u) / (4u * count) > max_pct_printable)
    {
      return 0;
    }
  return 1;
}

/* Classify a staged image by content, not by name alone:
 *   - ELF magic is an executable whatever the filename says;
 *   - otherwise only .asd / .bin names are candidates (everything else,
 *     logs, configs, text, is gated behind the boot confirmation);
 *   - an .asd must have plausible MIPS code at the vendor entry slot
 *     (file offset 0x1000 = payload offset 0xe00);
 *   - a flat .bin must start with a plausible MIPS entry sequence.
 * The probe reads only the first SF2000_BOOT_PROBE_BYTES via the prefix
 * reader, so files larger than the probe window (logs, ROMs, media) are
 * classified on their header instead of failing.  Any file that cannot be
 * positively identified -- including one whose probe read fails -- is
 * treated as non-OS and gated behind the explicit boot confirmation; the
 * image handoff reports the precise storage error if the user boots
 * anyway. */
static int sf2000_boot_image_looks_like_os(const char *path, int is_asd)
{
  static uint8_t probe[SF2000_BOOT_PROBE_BYTES];
  size_t size = 0u;
  int result;
  uint32_t flags = (uint32_t)(is_asd != 0);

  if (sf2000_storage_read_prefix(path, probe, sizeof(probe), &size) != 0)
    {
#ifdef SF2000_NUTTX_QEMU
      /* The QEMU storage backend is a stub that reports read failure for
       * every file; the smokes exercise the boot paths, not the classifier,
       * so trust the configured image. */
      sf2000_retained_probe_event(sf2000_storage_path_hash(path),
                                  SF2000_RETAINED_PROBE_RESULT_ALLOW,
                                  flags);
      return 1;
#else
      /* Unreadable content cannot be positively identified as an OS image;
       * gate it behind the confirmation rather than letting a data file
       * boot silently.  The handoff reports the precise storage error if
       * the user confirms anyway. */
      sf2000_retained_probe_event(sf2000_storage_path_hash(path),
                                  SF2000_RETAINED_PROBE_RESULT_NON_OS,
                                  flags | 2u);
      return 0;
#endif
    }

  if (probe[0] == 0x7fu && probe[1] == 'E' && probe[2] == 'L' &&
      probe[3] == 'F')
    {
      result = SF2000_RETAINED_PROBE_RESULT_OS;
      sf2000_retained_probe_event(sf2000_storage_path_hash(path), result,
                                  flags);
      return result;
    }

  if (!is_asd && !sf2000_boot_ends_with_ci(path, ".bin"))
    {
      /* Not an ELF and not a .bin/.asd image: treat as non-OS and let
       * the explicit boot confirmation decide. */
      result = SF2000_RETAINED_PROBE_RESULT_NON_OS;
      sf2000_retained_probe_event(sf2000_storage_path_hash(path), result,
                                  flags);
      return result;
    }

  if (size < 4u)
    {
      result = SF2000_RETAINED_PROBE_RESULT_NON_OS;
      sf2000_retained_probe_event(sf2000_storage_path_hash(path), result,
                                  flags);
      return result;
    }

  if (is_asd)
    {
      if (size < 0x1010u)
        {
          result = SF2000_RETAINED_PROBE_RESULT_NON_OS;
          sf2000_retained_probe_event(sf2000_storage_path_hash(path),
                                      result, flags);
          return result;
        }
      result = sf2000_boot_words_like_code(probe, size, 0x1000u, 4u, 2u,
                                           2u, 50u);
    }
  else
    {
      result = sf2000_boot_words_like_code(probe, size, 0u, 8u, 4u, 3u,
                                           40u);
    }

  sf2000_retained_probe_event(sf2000_storage_path_hash(path),
                              result ? SF2000_RETAINED_PROBE_RESULT_OS :
                              SF2000_RETAINED_PROBE_RESULT_NON_OS,
                              flags);
  return result;
}

/* TIMER5 is the 1 MHz free-running tick source used by sf2000_delay.c;
 * its register reads microseconds since the tick driver started.  The
 * counter is never zeroed on warm reboots - Linux/UniFrog keep it running
 * through their whole session - so an absolute read after a previous OS
 * reports that session's uptime as "config ms" (runs 317/320/321 showed
 * ~10-19 s after Linux vs 43 ms on cold boots).  up_timer_initialize()
 * stores the tick count observed at NuttX start in the raw diag block;
 * subtract it so config_ms/menu_ms are true per-boot deltas. */
uint32_t sf2000_boot_elapsed_ms(void)
{
  uint32_t base = ((volatile uint32_t *)(uintptr_t)
                   SF2000_RETAINED_RAW_ADDR)
    [SF2000_RETAINED_TIMER5_BASE_SLOT];

  return (SF2000_REG32(SF2000_TIMER5) - base) / 1000u;
}

#if defined(SF2000_NUTTX_QEMU)
/* The QEMU storage stub replaces sf2000_storage.c, so there is no native
 * mount path to time; report zero so the boot diag record stays well-formed. */
static uint32_t sf2000_boot_mount_ms(void)
{
  return 0u;
}
#else
static uint32_t sf2000_boot_mount_ms(void)
{
  return sf2000_storage_mount_ms();
}
#endif

static void sf2000_boot_disable_interrupts(void)
{
  uint32_t status;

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

static void sf2000_boot_quiesce_interrupts(void)
{
  uint32_t enable1;
  uint32_t enable2;

  /* CPU IE alone is not an ownership boundary.  NuttX's scheduler leaves
   * Timer 5 armed and EIRQ22 enabled in the SoC controller.  An RTOS which
   * builds the controller masks incrementally can then receive that stale
   * source without having installed a handler for it.  Stop and acknowledge
   * the one timer NuttX owns, then hand over empty controller masks; incoming
   * kernels explicitly enable every source they install. */
  sf2000_boot_disable_interrupts();
  enable1 = SF2000_REG32(SF2000_IRQ_ENABLE1);
  enable2 = SF2000_REG32(SF2000_IRQ_ENABLE2);
  SF2000_REG32(SF2000_TIMER5 + 8u) = SF2000_TIMER_CTRL_INT;
  SF2000_REG32(SF2000_IRQ_ENABLE1) = 0u;
  SF2000_REG32(SF2000_IRQ_ENABLE2) = 0u;
  __asm__ volatile("sync" : : : "memory");
  sf2000_retained_mark("nuttx-handoff-irq-enable1-before",
                       SF2000_RETAINED_KIND_BOOT, enable1);
  sf2000_retained_mark("nuttx-handoff-irq-enable2-before",
                       SF2000_RETAINED_KIND_BOOT, enable2);
  sf2000_retained_mark("nuttx-handoff-irq-enable1-after",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_IRQ_ENABLE1));
  sf2000_retained_mark("nuttx-handoff-irq-enable2-after",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_IRQ_ENABLE2));
  sf2000_retained_mark("nuttx-handoff-timer5-after",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_TIMER5 + 8u));
}

typedef void (*sf2000_boot_handoff_fn)(const uint8_t *source,
                                       uint32_t size, uint32_t destination,
                                       uint32_t vendor_gp);
typedef void (*sf2000_boot_cache_flush_fn)(void *address,
                                           unsigned long size);

static void sf2000_boot_save_vendor_state(void)
{
  memcpy((void *)(uintptr_t)SF2000_BOOT_VENDOR_FATFS_BACKUP_ADDR,
         (const void *)(uintptr_t)SF2000_BOOT_VENDOR_FATFS_ADDR,
         SF2000_BOOT_VENDOR_FATFS_BYTES);
  sf2000_retained_mark("bootloader-vendor-state-saved",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_BOOT_VENDOR_FATFS_BACKUP_ADDR);
}

static void sf2000_boot_restore_vendor_state(uint32_t vendor_gp)
{
  memcpy((void *)(uintptr_t)SF2000_BOOT_VENDOR_FATFS_ADDR,
         (const void *)(uintptr_t)SF2000_BOOT_VENDOR_FATFS_BACKUP_ADDR,
         SF2000_BOOT_VENDOR_FATFS_BYTES);
  *(volatile uint32_t *)(uintptr_t)SF2000_BOOT_VENDOR_GP_ADDR = vendor_gp;
  sf2000_retained_mark("bootloader-vendor-state-restored",
                       SF2000_RETAINED_KIND_BOOT, vendor_gp);
}

static int sf2000_boot_image(const char *path, int is_asd)
{
  uint8_t *stage = (uint8_t *)(uintptr_t)SF2000_BOOT_STAGE_ADDR;
  size_t file_size = 0u;
  size_t payload_size;
  const uint8_t *source;
  uint32_t destination;
  uint32_t vendor_gp;
  uint32_t handoff_mode = SF2000_BOOT_HANDOFF_MODE_GENERIC;
  uint32_t entry0 = 0u;
  uint32_t entry1 = 0u;
  int is_linux = 0;
  int read_result;
  volatile uint32_t *handoff_diag =
    (volatile uint32_t *)(uintptr_t)SF2000_BOOT_HANDOFF_DIAG_ADDR;
  size_t handoff_size = (size_t)(sf2000_boot_handoff_end -
                                 sf2000_boot_handoff_start);
  sf2000_boot_handoff_fn handoff;

  /* This word lives in the vendor's retained high-RAM ABI area, which is
   * inside the full fastboot staging window.  Capture it before the first
   * sector is copied; reading it after a large image has been staged would
   * return image data instead of the stock loader's $gp. */
  vendor_gp = *(volatile const uint32_t *)(uintptr_t)
    SF2000_BOOT_VENDOR_GP_ADDR;
  sf2000_retained_image_begin(sf2000_storage_path_hash(path),
                              is_asd ? 1u : 2u,
                              SF2000_BOOT_STAGE_BYTES, vendor_gp);
  sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_VENDOR_GP,
                              vendor_gp, 0u);
  if ((vendor_gp & 0xe0000000u) != 0x80000000u)
    {
      strcpy(g_boot_status, "Vendor boot ABI unavailable");
      sf2000_retained_mark("bootloader-vendor-gp-invalid",
                           SF2000_RETAINED_KIND_BOOT, vendor_gp);
      sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                  vendor_gp, 1u);
      sf2000_retained_image_end();
      return -1;
    }
  sf2000_retained_mark("bootloader-vendor-gp",
                       SF2000_RETAINED_KIND_BOOT, vendor_gp);
  /* UniFrog's _start branches on a boot-mode byte at 0xb880006b (2 = skip
   * init, 1 = full init then return, anything else = wait loop), so record
   * the value we leave behind for the incoming image.  A post-handoff
   * freeze can then be attributed to the byte (or the EBASE bits[1:0] path
   * that skips it) instead of guessed at. */
  sf2000_retained_mark("bootloader-boot-mode-byte",
                       SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)SF2000_REG8(0xb880006bu));
  sf2000_boot_save_vendor_state();

  sf2000_retained_mark("bootloader-image-open", SF2000_RETAINED_KIND_BOOT,
                       is_asd ? 1u : 2u);
  sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_STORAGE_START,
                              is_asd ? 1u : 2u,
                              SF2000_BOOT_STAGE_BYTES);
  read_result = sf2000_storage_read_file(path, stage, SF2000_BOOT_STAGE_BYTES,
                                         &file_size);
  if (read_result != 0 || file_size == 0u)
    {
      strcpy(g_boot_status, "Image read failed");
      sf2000_boot_restore_vendor_state(vendor_gp);
      /* The storage reader records the precise mount/FAT/SDIO failure in the
       * retained journal.  Keep a separate boot-level boundary marker so a
       * log can distinguish a file-read failure from an ASD handoff failure. */
      sf2000_retained_mark("bootloader-image-read-stage",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      sf2000_retained_mark("bootloader-image-read-fail",
                           SF2000_RETAINED_KIND_BOOT, 0u);
      /* A native-reader failure has already published its exact phase,
       * sector/cluster, and SD/FAT detail.  Do not replace that durable
       * record with the less useful boot-level error.  Only synthesize an
       * error when the reader returned success for an empty file. */
      if (read_result == 0)
        {
          sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                      (uint32_t)file_size, 1u);
        }
      sf2000_retained_image_end();
      return -1;
    }

  sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_READ_OK,
                              (uint32_t)file_size, 0u);
  sf2000_retained_mark("bootloader-image-size", SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)file_size);
  sf2000_retained_raw_mark(0x67u, (uint32_t)file_size);

  /* The native reader writes the staged file through cached KSEG0.  On the
   * physical HC15xx the dirty lines are not reliably written back to RAM
   * before the handoff copy runs, so a later uncached read (or the target)
   * can see zeros or stale bytes.  Write the whole stage back to RAM now so
   * the handoff copies true file data. */
  up_flush_dcache((uintptr_t)stage, (uintptr_t)stage + file_size);
  sf2000_retained_mark("bootloader-stage-flushed",
                       SF2000_RETAINED_KIND_BOOT, (uint32_t)file_size);

  source = stage;
  payload_size = file_size;
  destination = SF2000_BOOT_BIN_DEST;
  if (is_asd)
    {
      uint32_t prefix = file_size >= 4u ? sf2000_boot_le32(stage) : 0u;

      /* Match the vendor fastboot contract exactly.  It identifies the
       * container by the selected .asd filename, skips the fixed 0x200-byte
       * prefix, and lets the payload decide whether it can boot.  A local
       * magic check is not part of that ABI and caused valid vendor ASD files
       * to be rejected before the handoff was attempted. */
      sf2000_retained_mark("bootloader-asd-prefix",
                           SF2000_RETAINED_KIND_BOOT, prefix);
      sf2000_retained_raw_mark(0x68u, prefix);
      if (file_size <= SF2000_BOOT_ASD_HEADER)
        {
          strcpy(g_boot_status, "ASD is too small");
          sf2000_boot_restore_vendor_state(vendor_gp);
          sf2000_retained_mark("bootloader-asd-too-small",
                               SF2000_RETAINED_KIND_BOOT,
                               (uint32_t)file_size);
          sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                      (uint32_t)file_size, 2u);
          sf2000_retained_image_end();
          return -1;
        }
      payload_size = file_size - SF2000_BOOT_ASD_HEADER;
      /* Match the vendor fastboot contract.  The LCFG fields at 0x184 and
       * 0x18c describe the stock container, but the vendor's direct stage-1
       * loader deliberately does not recompute that CRC.  It only skips the
       * 0x200-byte header, stages the payload above the running image, copies
       * it to 0x80000200, and enters the common 0x80001000 entry point.  A
       * local CRC gate made valid fastboot images unbootable on physical
       * cards and was not part of the family handoff ABI. */
      source += SF2000_BOOT_ASD_HEADER;
      destination = SF2000_BOOT_ASD_DEST;
      if (payload_size > SF2000_BOOT_ASD_ENTRY_OFFSET)
        {
          entry0 = sf2000_boot_le32(source + SF2000_BOOT_ASD_ENTRY_OFFSET);
          entry1 = sf2000_boot_le32(source + SF2000_BOOT_ASD_ENTRY_OFFSET +
                                    sizeof(uint32_t));
          if (entry0 == SF2000_BOOT_STOCK_ENTRY_WORD)
            {
              handoff_mode = SF2000_BOOT_HANDOFF_MODE_STOCK;
            }
        }
      sf2000_retained_mark("bootloader-asd-direct",
                           SF2000_RETAINED_KIND_BOOT,
                           (uint32_t)payload_size);
    }

  if (payload_size == 0u || payload_size > SF2000_BOOT_STAGE_BYTES ||
      (is_asd && payload_size <= SF2000_BOOT_ASD_ENTRY_OFFSET))
    {
      strcpy(g_boot_status, "Image is too small or too large");
      sf2000_boot_restore_vendor_state(vendor_gp);
      sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                  (uint32_t)payload_size, 3u);
      sf2000_retained_image_end();
      return -1;
    }
  if (handoff_size == 0u || handoff_size > 0x1000u)
    {
      strcpy(g_boot_status, "Handoff unavailable");
      sf2000_boot_restore_vendor_state(vendor_gp);
      sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_ERROR,
                                  (uint32_t)handoff_size, 4u);
      sf2000_retained_image_end();
      return -1;
    }

  sf2000_retained_image_file((uint32_t)file_size,
                             is_asd ? SF2000_BOOT_ASD_HEADER : 0u,
                             (uint32_t)payload_size, destination);
  handoff_diag[SF2000_BOOT_HANDOFF_MODE_OFFSET / sizeof(uint32_t)] =
    handoff_mode;
  handoff_diag[SF2000_BOOT_HANDOFF_ENTRY0_OFFSET / sizeof(uint32_t)] =
    entry0;
  handoff_diag[SF2000_BOOT_HANDOFF_ENTRY1_OFFSET / sizeof(uint32_t)] =
    entry1;
  handoff_diag[SF2000_BOOT_HANDOFF_PATH_OFFSET / sizeof(uint32_t)] =
    sf2000_storage_path_hash(path);
  sf2000_retained_image_event(SF2000_RETAINED_IMAGE_PHASE_HANDOFF_READY,
                              handoff_mode, entry0);

  memcpy((void *)(uintptr_t)SF2000_BOOT_HANDOFF_ADDR,
         sf2000_boot_handoff_start, handoff_size);
  /* KSEG0 handoff code is the fastboot contract.  Write it back before
   * entering it, just as unifrog_boot.c does for stage1. */
  ((sf2000_boot_cache_flush_fn)(uintptr_t)SF2000_BOOT_CACHE_FLUSH_ADDR)(
    (void *)(uintptr_t)SF2000_BOOT_HANDOFF_ADDR,
    (unsigned long)handoff_size);
  __asm__ volatile("sync" : : : "memory");
  sf2000_retained_mark("bootloader-handoff-flushed",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_BOOT_HANDOFF_ADDR);
  sf2000_retained_mark("bootloader-image-ready",
                       SF2000_RETAINED_KIND_BOOT, (uint32_t)payload_size);
  sf2000_retained_raw_mark(0x66u, (uint32_t)payload_size);
  /* No printf here, deliberately: the delay=0 instant path reaches this
   * point before nx_start, where libc stdio (fs_getfilep -> this_task) is
   * not safe and can fault on the uninitialized TCB pointer (silent
   * exception loop, recovered by the storage watchdog - runs 340/341).
   * The handoff parameters are already captured in the retained marks and
   * the image block above. */
  sf2000_watchdog_handoff_stop();
  {
    /* Linux alone needs the panel bus parked before its userspace display
     * service takes ownership.  This is a hardware handoff distinction, not
     * a watchdog policy: every selected payload receives WDT0 disabled. */
    if (is_asd && file_size > SF2000_BOOT_ASD_IMAGE_OFFSET + 8u)
      {
        uint32_t loader_word0 =
          sf2000_boot_le32(stage + SF2000_BOOT_ASD_IMAGE_OFFSET);
        uint32_t loader_word1 =
          sf2000_boot_le32(stage + SF2000_BOOT_ASD_IMAGE_OFFSET + 4u);

        if (sf2000_boot_ends_with_ci(path, "linux.asd") &&
            loader_word0 == 0x3c08a682u &&
            loader_word1 == 0x3c098682u)
          {
            is_linux = 1;
          }
      }
    sf2000_display_handoff_idle(is_linux);
  }
  /* Give every incoming image a coherent card/controller reset boundary.
   * The high-RAM handoff stub subsequently remounts the card through the ROM
   * FatFs ABI after it has copied the staged image and restored the vendor
   * object.  That reproduces the stock/direct fastboot storage state without
   * teaching this loader the identity of each incoming RTOS or application. */
  sf2000_sdio_handoff_reset(is_linux);
  /* Flat-BIN payloads (UniFrog and the family RTOS images) manage WDT0
   * themselves: the SDK re-arms a short count in software_init_hook and
   * disables it after clock init, so a long recovery count is harmless to a
   * healthy boot while a pre-main hang (the ROM FatFs re-mount inside the
   * handoff stub, or the payload's own CRT/clock init) resets back to this
   * loader instead of freezing the display.  ASD payloads keep the vendor
   * contract of entering with WDT0 disabled. */
  /* Flat-BIN (UniFrog) and our Linux ASD both manage WDT0 themselves, so a
   * long recovery count is harmless to a healthy boot while a pre-main hang
   * (the handoff stub's ROM FatFs re-mount, or the payload's own CRT/clock
   * init) resets back to this loader instead of freezing the display.
   * UniFrog re-arms a short count in software_init_hook and disables it
   * after clock init; the linux-loader arms an 8 s boot watchdog and the
   * kernel re-arms its own before initcalls.  Run 359: a Linux handoff hang
   * froze the display with the backlight off until a manual power-cycle
   * because ASD payloads were assumed to keep WDT0 disabled on entry.  Our
   * linux.asd is not a vendor ASD, so arm the recovery watchdog for it too;
   * with delay=0 instant boot the reset boots linux.asd again on its own. */
  if (!is_asd || is_linux)
    {
      /* Pre-main hang auto-retry: zero the payload's started/never-started
       * magic (uncached) and latch the handoff path and attempt count in
       * the retained raw block before arming the recovery watchdog.  A hang
       * before the payload's own started marker leaves the magic zero; the
       * next boot reads it back and re-boots the same image automatically
       * instead of dropping to the menu, at most SF2000_BOOT_RETRY_MAX
       * consecutive times.  UniFrog writes its trace magic unconditionally
       * on entry; our linux.asd's screen service writes the linux-started
       * magic after its first successful present (run 360: the loader
       * disarmed WDT0, so a linux hang froze until power-cycle - the loader
       * now re-arms it and this latch bounds the retry).  The KSEG0 alias of
       * the UniFrog trace header is invalidated so a stale dirty line from a
       * previous UniFrog session cannot resurrect the magic after the
       * uncached zero. */
      if (sf2000_boot_ends_with_ci(path, "unifrog.bin") || is_linux)
        {
          volatile uint32_t *raw =
            (volatile uint32_t *)(uintptr_t)SF2000_RETAINED_RAW_ADDR;
          char *retry_path =
            (char *)(uintptr_t)SF2000_BOOT_RETRY_PATH_ADDR;
          uint32_t attempts = raw[SF2000_RETAINED_UNIFROG_RETRY_SLOT];

          if (is_linux)
            {
              raw[SF2000_RETAINED_LINUX_STARTED_SLOT] = 0u;
            }
          else
            {
              volatile uint32_t *trace =
                (volatile uint32_t *)(uintptr_t)SF2000_UNIFROG_TRACE_ADDR;

              trace[0] = 0u;
              trace[2] = 0u;
              /* Drop any stale cached line of the trace header: the KSEG1
               * zero above already fixed RAM, and a leftover dirty line from
               * a previous UniFrog session would otherwise resurrect the
               * magic on writeback and defeat the started/never-started
               * check. */
              __asm__ volatile("cache 0x11, 0(%0)" : :
                                "r"((uintptr_t)SF2000_UNIFROG_TRACE_ADDR &
                                    0x9fffffffu));
            }
          strncpy(retry_path, path, SF2000_BOOT_PATH_MAX - 1u);
          retry_path[SF2000_BOOT_PATH_MAX - 1u] = '\0';
          if (attempts < SF2000_BOOT_RETRY_MAX)
            {
              attempts++;
            }
          raw[SF2000_RETAINED_UNIFROG_RETRY_SLOT] = attempts;
          sf2000_retained_mark("bootloader-retry-latch",
                               SF2000_RETAINED_KIND_BOOT, attempts);
        }
      sf2000_watchdog_recovery_arm();
    }
  {
    /* The incoming Linux loader sets its transient stack at 0x879f0000
     * (external/app memory).  Prove that region is CPU-visible before the
     * handoff so a hang on the loader's first stack write is distinguishable
     * from a later failure. */
    volatile uint32_t *stack_probe =
      (volatile uint32_t *)(uintptr_t)0x879f0000u;
    uint32_t probe = 0x5354414bu; /* STAK */

    *stack_probe = probe;
    __asm__ volatile("sync" : : : "memory");
    sf2000_retained_mark("bootloader-stack-probe",
                         SF2000_RETAINED_KIND_BOOT,
                         *stack_probe == probe ? 1u : 0u);
  }
  sf2000_boot_quiesce_interrupts();
  /* Enter the handoff stub through its KSEG0 address.  The stub's full
   * index-based cache sweeps use KSEG1 address encodings (the index is the
   * physical address), and the executing stub survives its own index being
   * invalidated by refetching from RAM. */
  handoff = (sf2000_boot_handoff_fn)(uintptr_t)
    SF2000_BOOT_HANDOFF_ADDR;
  handoff(source, (uint32_t)payload_size, destination, vendor_gp);
  for (;;)
    ;
  return -1;
}

/* START in the explorer: boot the selected file through the vendor fastboot
 * ABI.  A data file that does not look like an OS image is confirmed first,
 * mirroring the options menu. */
static void sf2000_boot_boot_selected(struct sf2000_nuttx_frontend *frontend,
                                      struct sf2000_input *input,
                                      size_t count, size_t selected,
                                      size_t first)
{
  char image_path[SF2000_BOOT_PATH_MAX];
  int is_asd = sf2000_boot_ends_with_ci(
    g_boot_entries[selected].name, ".asd");
  int looks_like_os;

  if (sf2000_boot_child_path(image_path, sizeof(image_path),
                             g_boot_entries[selected].name) != 0)
    {
      strcpy(g_boot_status, "Path too long");
      return;
    }
  sf2000_retained_mark("bootloader-image-probe", SF2000_RETAINED_KIND_BOOT,
                       sf2000_storage_path_hash(image_path));
  looks_like_os = sf2000_boot_image_looks_like_os(image_path, is_asd);
  sf2000_retained_mark("bootloader-image-class", SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)looks_like_os | (is_asd ? 0x100u : 0u));
  if (looks_like_os ||
      sf2000_boot_confirm(frontend, input, g_boot_entries[selected].name,
                          g_boot_entries[selected].size, is_asd))
    {
      strcpy(g_boot_status, "Booting image...");
      sf2000_boot_draw(frontend, count, selected, first);
      if (sf2000_boot_image(image_path, is_asd) != 0)
        {
          strcpy(g_boot_status, "Image boot failed");
        }
    }
  else
    {
      strcpy(g_boot_status, "Boot cancelled");
    }
}

static int sf2000_boot_countdown(struct sf2000_nuttx_frontend *frontend,
                                 struct sf2000_input *input,
                                 unsigned int delay_seconds,
                                 const char *option)
{
  unsigned int seconds;
  unsigned int tick;
  uint32_t current;

  sf2000_retained_mark("bootloader-countdown-start",
                       SF2000_RETAINED_KIND_BOOT, delay_seconds);

  if (delay_seconds == 0u)
    {
      /* delay=0: boot the default immediately.  A button already held at
       * this point (e.g. while powering on) is the escape hatch that
       * cancels the automatic boot and opens the menu instead, so a
       * hands-free boot loop always has a way out. */
      sf2000_input_poll(input);
      current = sf2000_input_buttons(input);
      if (current != 0u)
        {
          sf2000_retained_mark("bootloader-config-interrupted",
                               SF2000_RETAINED_KIND_BOOT, current);
          return 1;
        }
      return 0;
    }
  if (delay_seconds == SF2000_BOOT_DELAY_WAIT_FOREVER)
    {
      /* delay=-1: wait for input forever, redrawing the waiting screen
       * each second. */
      for (;;)
        {
          sf2000_boot_draw_countdown(frontend, SF2000_BOOT_DELAY_WAIT_FOREVER,
                                     option);
          for (tick = 0u;
               tick < 1000u / SF2000_BOOT_INPUT_INTERVAL_MS; tick++)
            {
              sf2000_watchdog_pet();
              sf2000_input_poll(input);
              current = sf2000_input_buttons(input);
              if (current != 0u)
                {
                  sf2000_retained_mark("bootloader-config-interrupted",
                                       SF2000_RETAINED_KIND_BOOT, current);
                  return 1;
                }
              up_mdelay(SF2000_BOOT_INPUT_INTERVAL_MS);
            }
        }
    }
  for (seconds = delay_seconds; seconds != 0u; seconds--)
    {
      sf2000_boot_draw_countdown(frontend, seconds, option);
      for (tick = 0u;
           tick < 1000u / SF2000_BOOT_INPUT_INTERVAL_MS; tick++)
        {
          sf2000_watchdog_pet();
          sf2000_input_poll(input);
          current = sf2000_input_buttons(input);
          if (current != 0u)
            {
              sf2000_retained_mark("bootloader-config-interrupted",
                                   SF2000_RETAINED_KIND_BOOT, current);
              return 1;
            }
          up_mdelay(SF2000_BOOT_INPUT_INTERVAL_MS);
        }
    }
  return 0;
}

static int sf2000_boot_option_menu(struct sf2000_nuttx_frontend *frontend,
                                   struct sf2000_input *input)
{
  size_t selected = 0u;
  size_t first = 0u;
  size_t visible = (SF2000_BOOT_STATUS_Y - SF2000_BOOT_LIST_Y) /
                   SF2000_BOOT_ROW_HEIGHT;
  uint32_t previous = 0u;
  uint32_t previous_directional = 0u;
  unsigned int repeat_ticks = 0u;
  int redraw = 1;

  /* The menu is entered even when no boot.cfg exists (from the explorer's
   * root), so make sure the explore and power-off sentinels are present. */
  (void)sf2000_boot_menu_ensure_sentinels();

  /* A held button that interrupted the countdown must not immediately select
   * the first entry in the menu.  Edge detection resumes after release. */
  sf2000_input_poll(input);
  previous = sf2000_input_buttons(input);
  for (;;)
    {
      uint32_t current;
      uint32_t pressed;
      uint32_t directional;

      sf2000_watchdog_pet();
      sf2000_input_poll(input);
      current = sf2000_input_buttons(input);
      pressed = current & ~previous;
      directional = current & SF2000_BOOT_DIRECTION_MASK;
      if (directional == 0u)
        repeat_ticks = 0u;
      else if (directional != previous_directional)
        repeat_ticks = SF2000_BOOT_REPEAT_DELAY_TICKS;
      else if (repeat_ticks != 0u)
        repeat_ticks--;
      else
        {
          pressed |= directional;
          repeat_ticks = SF2000_BOOT_REPEAT_INTERVAL_TICKS - 1u;
        }
      previous = current;
      previous_directional = directional;

      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_UP)) != 0u)
        {
          selected = selected == 0u ? g_boot_option_count - 1u :
                    selected - 1u;
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_DOWN)) != 0u)
        {
          selected = selected + 1u < g_boot_option_count ? selected + 1u : 0u;
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_L)) != 0u)
        {
          selected = selected > visible ? selected - visible : 0u;
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_R)) != 0u)
        {
          selected = selected + visible < g_boot_option_count ?
                     selected + visible : g_boot_option_count - 1u;
          redraw = 1;
        }
      /* Menu-delay editor: while the "Menu delay:" entry is selected, the
       * d-pad LEFT/RIGHT steps the countdown (infinite -1, then 0..3600
       * seconds) and persists it to boot.cfg immediately. */
      if ((pressed & (SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_LEFT) |
                      SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_RIGHT))) != 0u &&
          selected < g_boot_option_count &&
          g_boot_options[selected].delay_edit)
        {
          int save_result;
          int changed = 0;

          if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_LEFT)) != 0u)
            {
              if (g_boot_config_delay == SF2000_BOOT_DELAY_WAIT_FOREVER)
                g_boot_config_delay = SF2000_BOOT_DELAY_MAX;
              else if (g_boot_config_delay == 0u)
                g_boot_config_delay = SF2000_BOOT_DELAY_WAIT_FOREVER;
              else
                g_boot_config_delay--;
              changed = 1;
            }
          if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_RIGHT)) != 0u)
            {
              if (g_boot_config_delay == SF2000_BOOT_DELAY_WAIT_FOREVER)
                g_boot_config_delay = 0u;
              else if (g_boot_config_delay == SF2000_BOOT_DELAY_MAX)
                g_boot_config_delay = SF2000_BOOT_DELAY_WAIT_FOREVER;
              else
                g_boot_config_delay++;
              changed = 1;
            }
          if (changed != 0)
            {
              sf2000_boot_delay_text(&g_boot_options[selected]);
              save_result = sf2000_boot_config_save();
              sf2000_boot_config_save_status(save_result, "Delay saved");
              redraw = 1;
            }
        }
      /* Boot-list editing: X moves the selected entry up, Y moves it down,
       * SELECT removes it.  Every change is persisted to boot.cfg
       * immediately so a power loss cannot lose the edited boot order. */
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_X)) != 0u)
        {
          int save_result;

          if (sf2000_boot_option_move(&selected, -1) == 0)
            {
              save_result = sf2000_boot_config_save();
              sf2000_boot_config_save_status(save_result,
                                             "Moved up - saved");
            }
          else
            {
              strcpy(g_boot_status, "Cannot move up");
            }
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_Y)) != 0u)
        {
          int save_result;

          if (sf2000_boot_option_move(&selected, 1) == 0)
            {
              save_result = sf2000_boot_config_save();
              sf2000_boot_config_save_status(save_result,
                                             "Moved down - saved");
            }
          else
            {
              strcpy(g_boot_status, "Cannot move down");
            }
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_SELECT)) != 0u)
        {
          int save_result;

          if (sf2000_boot_option_remove(selected) == 0)
            {
              if (selected >= g_boot_option_count &&
                  g_boot_option_count != 0u)
                {
                  selected = g_boot_option_count - 1u;
                }
              save_result = sf2000_boot_config_save();
              sf2000_boot_config_save_status(save_result,
                                             "Removed - saved");
            }
          else
            {
              strcpy(g_boot_status, "Cannot remove explore");
            }
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_B)) != 0u)
        {
          sf2000_retained_mark("bootloader-config-explore",
                               SF2000_RETAINED_KIND_BOOT, 1u);
          return 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_A)) != 0u &&
          selected < g_boot_option_count)
        {
          struct sf2000_boot_option *option = &g_boot_options[selected];

          if (option->shutdown)
            {
              sf2000_boot_poweroff(frontend, input);
            }
          else if (option->explore)
            {
              sf2000_retained_mark("bootloader-config-explore",
                                   SF2000_RETAINED_KIND_BOOT, 2u);
              return 1;
            }
          else if (option->delay_edit)
            {
              strcpy(g_boot_status, "Use LEFT/RIGHT to change the delay");
              redraw = 1;
            }
          else
            {
              int is_asd = sf2000_boot_ends_with_ci(option->path, ".asd");

            sf2000_retained_mark("bootloader-option-probe",
                                 SF2000_RETAINED_KIND_BOOT,
                                 sf2000_storage_path_hash(option->path));
            if (sf2000_boot_image_looks_like_os(option->path, is_asd) ||
                sf2000_boot_confirm(frontend, input, option->text, 0u,
                                    is_asd))
              {
                strcpy(g_boot_status, "Booting configured image...");
                sf2000_boot_draw_options(frontend, selected, first);
                if (sf2000_boot_image(option->path, is_asd) != 0)
                  {
                    strcpy(g_boot_status, "Configured image failed");
                    redraw = 1;
                  }
              }
            else
              {
                strcpy(g_boot_status, "Boot cancelled");
                redraw = 1;
              }
            }
        }
      if (selected < first)
        first = selected;
      else if (selected >= first + visible && visible != 0u)
        first = selected - visible + 1u;
      if (redraw)
        {
          sf2000_boot_draw_options(frontend, selected, first);
          redraw = 0;
        }
      up_mdelay(SF2000_BOOT_INPUT_INTERVAL_MS);
    }
}

int sf2000_boot_try_instant(struct sf2000_input *input)
{
  unsigned int config_delay = 0u;
  int have_config;
  int is_asd;

  sf2000_retained_mark("bootloader-instant-check",
                       SF2000_RETAINED_KIND_BOOT, 1u);

  /* A pending recovery retry is owned by the menu flow (it keeps the
   * attempt counter and the started-magic check in one place); defer to
   * bootloader_run so the retry bookkeeping is not duplicated here.
   * For linux, only a *pre-takeover* hang leaves the latch pending (the
   * screen service writes the started magic at its first present), so a
   * warm instant boot after a healthy session proceeds normally; UniFrog
   * defers on any pending latch, as before. */
  {
    volatile uint32_t *raw =
      (volatile uint32_t *)(uintptr_t)SF2000_RETAINED_RAW_ADDR;
    const char *retry_path =
      (const char *)(uintptr_t)SF2000_BOOT_RETRY_PATH_ADDR;

    if (raw[SF2000_RETAINED_UNIFROG_RETRY_SLOT] != 0u)
      {
        int retry_is_linux =
          sf2000_boot_ends_with_ci(retry_path, ".asd");

        if (!retry_is_linux ||
            raw[SF2000_RETAINED_LINUX_STARTED_SLOT] !=
              SF2000_LINUX_STARTED_MAGIC)
          {
            return 1;
          }
        /* The last linux session started (its screen service published the
         * started magic), so this pending latch is the healthy session's
         * own handoff record, not a hang: reset the attempt counter here so
         * the bounded auto-retry counts from the next genuine pre-takeover
         * hang.  Without this, every healthy instant boot increments the
         * counter, pinning it at SF2000_BOOT_RETRY_MAX after two boots and
         * silently disabling the retry that protects the third.  The menu
         * flow clears the same counter when it sees the magic, so a healthy
         * countdown boot never accumulates either. */
        raw[SF2000_RETAINED_UNIFROG_RETRY_SLOT] = 0u;
        sf2000_retained_mark("bootloader-retry-cleared",
                             SF2000_RETAINED_KIND_BOOT,
                             SF2000_LINUX_STARTED_MAGIC);
      }
  }

  have_config = sf2000_boot_config_load(&config_delay) == 0;
  if (!have_config || config_delay != 0u)
    {
      sf2000_retained_mark("bootloader-instant-skip",
                           SF2000_RETAINED_KIND_BOOT,
                           have_config ? config_delay : 0xffffffffu);
      return 1;
    }

  g_boot_instant_attempted = 1;

  /* The default must be a real bootable file, not a menu-only entry. */
  if (g_boot_options[0].explore || g_boot_options[0].delay_edit ||
      g_boot_options[0].shutdown)
    {
      sf2000_retained_mark("bootloader-instant-no-default",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      return 1;
    }

  is_asd = sf2000_boot_ends_with_ci(g_boot_options[0].path, ".asd");
  if (!sf2000_boot_image_looks_like_os(g_boot_options[0].path, is_asd))
    {
      sf2000_retained_mark("bootloader-instant-refused",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      strcpy(g_boot_status, "Default image is not a recognized OS");
      return 1;
    }

  /* A button already held at power-on cancels the automatic boot, the same
   * escape hatch the countdown uses, so a hands-free boot loop always has a
   * way out. */
  sf2000_input_poll(input);
  if (sf2000_input_buttons(input) != 0u)
    {
      sf2000_retained_mark("bootloader-instant-interrupted",
                           SF2000_RETAINED_KIND_BOOT,
                           sf2000_input_buttons(input));
      return 1;
    }

  sf2000_retained_mark("bootloader-instant-boot", SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)is_asd);
  strcpy(g_boot_status, "Booting default image...");
  if (sf2000_boot_image(g_boot_options[0].path, is_asd) == 0)
    {
      for (;;)
        {
          sf2000_watchdog_pet();
        }
    }
  sf2000_retained_mark("bootloader-instant-failed",
                       SF2000_RETAINED_KIND_BOOT, 1u);
  return 1;
}

void sf2000_bootloader_run(struct sf2000_nuttx_frontend *frontend,
                           struct sf2000_input *input)
{
  size_t count = 0u;
  size_t selected = 0u;
  size_t first = 0u;
  uint32_t previous = 0u;
  uint32_t previous_directional = 0u;
  unsigned int repeat_ticks = 0u;
  unsigned int storage_retry_ticks = SF2000_BOOT_STORAGE_RETRY_TICKS;
  int redraw = 1;
  unsigned int config_delay = 0u;
  int have_config;
  uint32_t loader_entry_cp0;
  uint32_t loader_handoff_cp0;
  uint32_t config_ms;
  uint32_t menu_list_ms = 0u;
  uint32_t menu_draw_ms = 0u;
  uint32_t boot_diag_flags = 0u;

  strcpy(g_boot_path, "/media/mmcblk0/");
  sf2000_retained_mark("bootloader-explorer-start",
                       SF2000_RETAINED_KIND_BOOT, 1u);
  /* Publish the loader's CP0 Count snapshots (earliest timebase in the
   * ASD, taken before the journal mount and at the loader->NuttX handoff)
   * so a log can split the cold-boot time into ROM+loader vs NuttX phases.
   * Combined with the nuttx-cpu-count-mhz marker, the delta gives the
   * loader phase in milliseconds; the TIMER5-based nuttx-boot-ms-* markers
   * then cover the NuttX phase.  The same values are persisted into the
   * durable boot diag record below, which survives ring wraps that erase
   * these markers. */
  loader_entry_cp0 = ((volatile uint32_t *)(uintptr_t)SF2000_RETAINED_RAW_ADDR)[SF2000_RETAINED_LOADER_CP0_SLOT];
  loader_handoff_cp0 = ((volatile uint32_t *)(uintptr_t)SF2000_RETAINED_RAW_ADDR)[SF2000_RETAINED_LOADER_CP0_SLOT + 1u];
  sf2000_retained_mark("bootloader-loader-entry-cp0",
                       SF2000_RETAINED_KIND_BOOT, loader_entry_cp0);
  sf2000_retained_mark("bootloader-loader-handoff-cp0",
                       SF2000_RETAINED_KIND_BOOT, loader_handoff_cp0);

  {
    uint32_t ensure_start = sf2000_boot_elapsed_ms();

    (void)sf2000_boot_ensure_system_dir();
    sf2000_retained_mark("nuttx-boot-ms-ensure", SF2000_RETAINED_KIND_BOOT,
                         sf2000_boot_elapsed_ms() - ensure_start);
  }
  have_config = sf2000_boot_config_load(&config_delay) == 0;
  config_ms = sf2000_boot_elapsed_ms();
  if (have_config)
    {
      boot_diag_flags |= SF2000_RETAINED_BOOT_DIAG_FLAG_CONFIG;
    }
  sf2000_retained_mark("nuttx-boot-ms-config", SF2000_RETAINED_KIND_BOOT,
                       config_ms);
  /* All boot-time writes (system/bootloader, bootlog.txt, the config) are
   * complete and the card is about to be parked at the menu.  Flush once
   * so the FAT dirty flag a previous OS left is cleared: a card pulled
   * while the menu is showing, or after the power-off entry, must come up
   * clean under a host fsck. */
  {
    uint32_t sync_start = sf2000_boot_elapsed_ms();
    int boot_sync = sf2000_storage_sync();

    sf2000_retained_mark("nuttx-boot-ms-sync", SF2000_RETAINED_KIND_BOOT,
                         sf2000_boot_elapsed_ms() - sync_start);
    /* On-device diagnostic: 1 means the flush (and any FAT dirty-flag
     * clear) succeeded; 0 means it failed, which would explain a card
     * that still looks dirty to a host fsck. */
    sf2000_retained_mark("bootloader-boot-sync", SF2000_RETAINED_KIND_BOOT,
                         boot_sync == 0 ? 1u : 0u);
  }
  /* Flat-BIN auto-retry: a previous UniFrog handoff armed the 20 s recovery
   * watchdog and latched its path here.  If the watchdog reset us and the
   * trace magic we zeroed before that handoff is still zero, UniFrog's stub
   * never ran (a pre-main hang, typically the ROM FatFs re-mount inside the
   * handoff stub) - boot the recorded path again automatically, at most
   * SF2000_BOOT_RETRY_MAX consecutive times, then fall back to the menu.
   * A button held at this point cancels the retry, and a payload that did
   * start (magic written) clears the latch so a later genuine hang is
   * counted from zero. */
  {
    volatile uint32_t *raw =
      (volatile uint32_t *)(uintptr_t)SF2000_RETAINED_RAW_ADDR;
    volatile uint32_t *trace =
      (volatile uint32_t *)(uintptr_t)SF2000_UNIFROG_TRACE_ADDR;
    const char *retry_path =
      (const char *)(uintptr_t)SF2000_BOOT_RETRY_PATH_ADDR;
    uint32_t attempts = raw[SF2000_RETAINED_UNIFROG_RETRY_SLOT];

    if (attempts != 0u)
      {
        int retry_is_linux =
          sf2000_boot_ends_with_ci(retry_path, ".asd");
        uint32_t started = retry_is_linux
                             ? raw[SF2000_RETAINED_LINUX_STARTED_SLOT]
                             : trace[0];
        uint32_t started_magic = retry_is_linux
                             ? SF2000_LINUX_STARTED_MAGIC
                             : SF2000_UNIFROG_TRACE_MAGIC;

        if (started == started_magic)
          {
            raw[SF2000_RETAINED_UNIFROG_RETRY_SLOT] = 0u;
            sf2000_retained_mark("bootloader-retry-cleared",
                                 SF2000_RETAINED_KIND_BOOT, started);
          }
        else if (attempts >= SF2000_BOOT_RETRY_MAX ||
                 retry_path[0] == '\0')
          {
            raw[SF2000_RETAINED_UNIFROG_RETRY_SLOT] = 0u;
            sf2000_retained_mark("bootloader-retry-exhausted",
                                 SF2000_RETAINED_KIND_BOOT, attempts);
            strcpy(g_boot_status, "Image hung; no more auto-retries");
          }
        else
          {
            sf2000_input_poll(input);
            if (sf2000_input_buttons(input) != 0u)
              {
                raw[SF2000_RETAINED_UNIFROG_RETRY_SLOT] = 0u;
                sf2000_retained_mark("bootloader-retry-cancelled",
                                     SF2000_RETAINED_KIND_BOOT, 1u);
              }
            else
              {
                sf2000_retained_mark("bootloader-retry",
                                     SF2000_RETAINED_KIND_BOOT, attempts);
                strcpy(g_boot_status, "Auto-retrying last image...");
                if (sf2000_boot_image(retry_path, retry_is_linux) == 0)
                  {
                    for (;;)
                      {
                        sf2000_watchdog_pet();
                      }
                  }
                strcpy(g_boot_status, "Auto-retry failed");
              }
          }
      }
  }
  /* When delay=0 the instant-boot check already ran in board init and either
   * handed off (never returns), was cancelled by a held button, refused the
   * default, or failed the handoff.  Do not re-run the countdown auto-boot
   * here in those cases - it would immediately attempt the same image a
   * second time. */
  if (have_config && !g_boot_instant_attempted)
    {
      int default_looks_like_os = 0;

      if (!g_boot_options[0].explore)
        {
          default_looks_like_os = sf2000_boot_image_looks_like_os(
            g_boot_options[0].path,
            sf2000_boot_ends_with_ci(g_boot_options[0].path, ".asd"));
        }
      if (default_looks_like_os &&
          sf2000_boot_countdown(frontend, input, config_delay,
                                g_boot_options[0].text) == 0)
        {
          strcpy(g_boot_status, "Booting default image...");
          sf2000_boot_draw_options(frontend, 0u, 0u);
          if (sf2000_boot_image(
                g_boot_options[0].path,
                sf2000_boot_ends_with_ci(g_boot_options[0].path,
                                         ".asd")) == 0)
            {
              for (;;)
                {
                  sf2000_watchdog_pet();
                }
            }
          strcpy(g_boot_status, "Default image failed");
        }
      else if (!default_looks_like_os)
        {
          /* A stale or misnamed default must not freeze a hands-free boot;
           * refuse it and drop to the option menu where the user can
           * confirm explicitly.  A valid image whose countdown the user
           * aborted falls through to the menu silently. */
          sf2000_retained_mark("bootloader-default-refused",
                               SF2000_RETAINED_KIND_BOOT, 1u);
          boot_diag_flags |= SF2000_RETAINED_BOOT_DIAG_FLAG_REFUSED;
          strcpy(g_boot_status,
                 "Default image is not a recognized OS");
        }
      (void)sf2000_boot_option_menu(frontend, input);
    }

  strcpy(g_boot_status, "Waiting for storage...");
  /* Resolve the first directory before presenting it.  The old sequence
   * painted a placeholder frame and immediately painted the same screen
   * again after the directory scan.  Storage failures still take the same
   * retry path and produce the waiting frame; a healthy card now needs one
   * CPU render, one GE submission and one panel latch to reach the menu. */
  {
    /* Split the menu phase into the directory listing and the first render
     * so a slow cold boot can be attributed to storage or graphics.  The
     * same values go into the durable boot diag record (words 9/10) below,
     * because the ring markers are evicted whenever a large image staging
     * read floods the journal. */
    uint32_t list_start = sf2000_boot_elapsed_ms();

    (void)sf2000_boot_reload(&count);
    menu_list_ms = sf2000_boot_elapsed_ms() - list_start;
    sf2000_retained_mark("bootloader-menu-list-ms",
                         SF2000_RETAINED_KIND_BOOT, menu_list_ms);
  }
  {
    uint32_t draw_start = sf2000_boot_elapsed_ms();

    sf2000_boot_draw(frontend, count, selected, first);
    menu_draw_ms = sf2000_boot_elapsed_ms() - draw_start;
    sf2000_retained_mark("bootloader-menu-draw-ms",
                         SF2000_RETAINED_KIND_BOOT, menu_draw_ms);
  }
  sf2000_retained_mark("bootloader-menu-ready", SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)count);
  {
    uint32_t menu_ms = sf2000_boot_elapsed_ms();

    sf2000_retained_mark("nuttx-boot-ms-menu", SF2000_RETAINED_KIND_BOOT,
                         menu_ms);
    /* Durable record: survives the ring wraps that erase the markers
     * above, so the next boot's log always carries this boot's phase
     * split (ROM+loader CP0 delta, NuttX config/menu elapsed) whether it
     * was a cold power-on or a warm reboot from an OS. */
    sf2000_retained_boot_event(loader_entry_cp0, loader_handoff_cp0,
                               config_ms, menu_ms, sf2000_boot_mount_ms(),
                               ((volatile uint32_t *)(uintptr_t)
                                SF2000_RETAINED_RAW_ADDR)
                               [SF2000_RETAINED_TIMER5_BASE_SLOT],
                               boot_diag_flags, menu_list_ms, menu_draw_ms);
  }

  /* A button still held when the explorer is entered - the A press that
   * selected "explore" in the options menu, or the B press that left it -
   * must not fire an edge on the first frame (which would immediately enter
   * the first directory, e.g. bios/, or bounce back out).  Seeding the
   * edge history with the held buttons resumes edge detection after
   * release, mirroring sf2000_boot_option_menu, and does not affect the
   * repeat or navigation smoothness of fresh presses.  previous_directional
   * stays 0 so a directional held at entry arms the normal 200ms repeat
   * delay instead of stepping immediately. */
  sf2000_input_poll(input);
  previous = sf2000_input_buttons(input);

  for (;;)
    {
      uint32_t current;
      uint32_t pressed;
      uint32_t directional;
      size_t visible = (SF2000_BOOT_STATUS_Y - SF2000_BOOT_LIST_Y) /
                       SF2000_BOOT_ROW_HEIGHT;

      sf2000_watchdog_pet();
      sf2000_input_poll(input);
      current = sf2000_input_buttons(input);
      pressed = current & ~previous;
      directional = current & SF2000_BOOT_DIRECTION_MASK;
      if (directional == 0u)
        repeat_ticks = 0u;
      else if (directional != previous_directional)
        repeat_ticks = SF2000_BOOT_REPEAT_DELAY_TICKS;
      else if (repeat_ticks != 0u)
        repeat_ticks--;
      else
        {
          pressed |= directional;
          repeat_ticks = SF2000_BOOT_REPEAT_INTERVAL_TICKS - 1u;
        }
      previous = current;
      previous_directional = directional;

      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_UP)) != 0u &&
          count != 0u)
        {
          selected = selected == 0u ? count - 1u : selected - 1u;
          sf2000_retained_mark("bootloader-explorer-up",
                               SF2000_RETAINED_KIND_BOOT,
                               (uint32_t)selected);
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_DOWN)) != 0u &&
          count != 0u)
        {
          selected = selected + 1u < count ? selected + 1u : 0u;
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_L)) != 0u &&
          count != 0u)
        {
          selected = selected > visible ? selected - visible : 0u;
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_R)) != 0u &&
          count != 0u)
        {
          selected = selected + visible < count ? selected + visible :
                    count - 1u;
          redraw = 1;
        }
      /* SELECT toggles the selected file's membership in the boot list:
       * the first press adds it, the second removes it.  Every change is
       * persisted to boot.cfg immediately. */
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_SELECT)) != 0u &&
          count != 0u && selected < count)
        {
          if (!sf2000_boot_is_file(&g_boot_entries[selected]))
            {
              strcpy(g_boot_status, "Only files can be in the boot list");
            }
          else
            {
              int toggle_result = sf2000_boot_toggle_option(
                g_boot_entries[selected].name);

              if (toggle_result == 1)
                {
                  sf2000_boot_config_save_status(
                    sf2000_boot_config_save(), "Added to boot list");
                }
              else if (toggle_result == 0)
                {
                  sf2000_boot_config_save_status(
                    sf2000_boot_config_save(), "Removed from boot list");
                }
              else if (toggle_result == -1)
                {
                  strcpy(g_boot_status, "Boot list is full");
                }
              else
                {
                  strcpy(g_boot_status, "Cannot toggle this file");
                }
              sf2000_retained_mark("bootloader-list-toggle",
                                   SF2000_RETAINED_KIND_BOOT,
                                   toggle_result == 1 ? 1u : 0u);
            }
          redraw = 1;
        }
      /* Y cycles the explorer sort mode (dirs-first, name, directory order)
       * and persists it to boot.cfg, keeping the same file under the cursor
       * when the order changes. */
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_Y)) != 0u &&
          count != 0u)
        {
          static const char *const sort_status[SF2000_BOOT_SORT_COUNT] =
            { "Sort: Dirs first", "Sort: Name", "Sort: Directory order" };
          size_t sort_selected = selected;
          int save_result;

          if (sort_selected < count)
            {
              sort_selected = (size_t)-1;
              /* Keep the same file under the cursor when the order changes:
               * remember its name, re-sort, then re-locate it. */
              {
                char selected_name[SF2000_STORAGE_NAME_MAX + 1u];
                size_t i;

                strcpy(selected_name, g_boot_entries[selected].name);
                g_boot_sort_mode =
                  (g_boot_sort_mode + 1u) % SF2000_BOOT_SORT_COUNT;
                sf2000_boot_sort_entries(count);
                for (i = 0u; i < count; i++)
                  {
                    if (strcmp(g_boot_entries[i].name, selected_name) == 0)
                      {
                        sort_selected = i;
                        break;
                      }
                  }
              }
              if (sort_selected != (size_t)-1)
                selected = sort_selected;
            }
          save_result = sf2000_boot_config_save();
          sf2000_boot_config_save_status(save_result,
                                          sort_status[g_boot_sort_mode]);
          sf2000_retained_mark("bootloader-sort-mode",
                               SF2000_RETAINED_KIND_BOOT, g_boot_sort_mode);
          redraw = 1;
        }
      /* START boots the selected file through the vendor fastboot ABI. */
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_START)) != 0u &&
          count != 0u && selected < count)
        {
          if (g_boot_entries[selected].directory)
            {
              strcpy(g_boot_status, "Use A to open folders");
            }
          else if (sf2000_boot_is_file(&g_boot_entries[selected]))
            {
              sf2000_boot_boot_selected(frontend, input, count, selected,
                                        first);
            }
          else
            {
              strcpy(g_boot_status, "Select a regular file");
            }
          /* A nested boot/confirm loop may have consumed input; re-arm the
           * edge history so a B still held from a cancelled confirm cannot
           * fire the explorer's own B handler. */
          sf2000_input_poll(input);
          previous = sf2000_input_buttons(input);
          previous_directional = 0u;
          repeat_ticks = 0u;
          redraw = 1;
        }
      /* B backs out one directory; at the card root it returns to the boot
       * options menu (when one exists) so explorer and boot list form a
       * closed loop. */
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_B)) != 0u)
        {
          if (sf2000_boot_is_root())
            {
              /* The options menu always carries the explorer and power-off
               * sentinels, so B at the card root returns to the boot list
               * even on a card that has no boot.cfg yet. */
              sf2000_retained_mark("bootloader-explorer-config",
                                   SF2000_RETAINED_KIND_BOOT, 1u);
              (void)sf2000_boot_option_menu(frontend, input);
              /* Back from the options menu: re-arm edge detection so
               * the B press that left it cannot bounce the explorer up
               * a directory, and refresh the listing. */
              sf2000_input_poll(input);
              previous = sf2000_input_buttons(input);
              previous_directional = 0u;
              repeat_ticks = 0u;
              (void)sf2000_boot_reload(&count);
              redraw = 1;
            }
          else
            {
              sf2000_boot_parent();
              selected = 0u;
              first = 0u;
              (void)sf2000_boot_reload(&count);
              redraw = 1;
            }
        }
      /* A opens a directory or reads a regular file.  Booting moved to
       * START; reading is bounded by SF2000_BOOT_READER_LIMIT. */
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_A)) != 0u &&
          count != 0u && selected < count)
        {
          sf2000_retained_mark("bootloader-explorer-selected",
                               SF2000_RETAINED_KIND_BOOT,
                               (uint32_t)selected |
                               ((uint32_t)count << 16));
          if (g_boot_entries[selected].directory)
            {
              if (sf2000_boot_append(g_boot_entries[selected].name) == 0)
                {
                  selected = 0u;
                  first = 0u;
                  (void)sf2000_boot_reload(&count);
                  redraw = 1;
                }
            }
          else if (sf2000_boot_is_file(&g_boot_entries[selected]))
            {
              char reader_path[SF2000_BOOT_PATH_MAX];
              uint32_t file_size = g_boot_entries[selected].size;

              if (sf2000_boot_child_path(
                    reader_path, sizeof(reader_path),
                    g_boot_entries[selected].name) == 0)
                {
                  if (file_size > SF2000_BOOT_READER_LIMIT &&
                      !sf2000_boot_reader_confirm(
                        frontend, input, g_boot_entries[selected].name,
                        file_size))
                    {
                      strcpy(g_boot_status, "Read cancelled");
                    }
                  else
                    {
                      sf2000_boot_reader(frontend, input, reader_path,
                                         g_boot_entries[selected].name,
                                         file_size);
                    }
                  /* The reader/confirm consumed input; re-arm the edge
                   * history so a B or A still held from that screen cannot
                   * fire the explorer's own handlers. */
                  sf2000_input_poll(input);
                  previous = sf2000_input_buttons(input);
                  previous_directional = 0u;
                  repeat_ticks = 0u;
                  redraw = 1;
                }
              else
                {
                  strcpy(g_boot_status, "Path too long");
                  redraw = 1;
                }
            }
          else
            {
              strcpy(g_boot_status, "Select a regular file");
              redraw = 1;
            }
        }

      if (count == 0u && storage_retry_ticks == 0u)
        {
          if (sf2000_boot_reload(&count) == 0)
            {
              selected = 0u;
              first = 0u;
              redraw = 1;
            }
          storage_retry_ticks = SF2000_BOOT_STORAGE_RETRY_TICKS;
        }
      if (storage_retry_ticks != 0u)
        storage_retry_ticks--;

      if (selected < first)
        first = selected;
      else if (selected >= first + visible && visible != 0u)
        first = selected - visible + 1u;
      if (redraw)
        {
          sf2000_boot_draw(frontend, count, selected, first);
          redraw = 0;
        }
      up_mdelay(SF2000_BOOT_INPUT_INTERVAL_MS);
    }
}
