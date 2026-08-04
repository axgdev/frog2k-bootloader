/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_bootloader.h"

#include <nuttx/arch.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

#include "libretro_min.h"
#include "sf2000_board.h"
#include "sf2000_input.h"
#include "sf2000_nuttx_frontend.h"
#include "sf2000_storage.h"
#include "sf2000_watchdog.h"

#define SF2000_BOOT_PATH_MAX 512u
#define SF2000_BOOT_ENTRY_CAP 96u
#define SF2000_BOOT_OPTION_CAP 64u
#define SF2000_BOOT_CONFIG_MAX 4096u
#define SF2000_BOOT_OPTION_TEXT_MAX 255u
#define SF2000_BOOT_CONFIG_PATH "/media/mmcblk0/bios/boot.cfg"
#define SF2000_BOOT_ROW_HEIGHT 10u
#define SF2000_BOOT_LIST_Y 30u
#define SF2000_BOOT_STATUS_Y 222u
#define SF2000_BOOT_INPUT_INTERVAL_MS 5u
#define SF2000_BOOT_STORAGE_RETRY_TICKS (1000u / \
                                         SF2000_BOOT_INPUT_INTERVAL_MS)
#define SF2000_BOOT_REPEAT_DELAY_TICKS (200u / \
                                        SF2000_BOOT_INPUT_INTERVAL_MS)
#define SF2000_BOOT_REPEAT_INTERVAL_TICKS (40u / \
                                           SF2000_BOOT_INPUT_INTERVAL_MS)

/* MuFrog uses this high-RAM window for a staged boot image.  It is outside
 * NuttX's configured 15 MiB low-RAM allocator and leaves the handoff code in
 * the final 1 MiB of the window. */
#define SF2000_BOOT_STAGE_PHYS 0x07000000u
#define SF2000_BOOT_HANDOFF_PHYS 0x07f00000u
#define SF2000_BOOT_STAGE_BYTES \
  (SF2000_BOOT_HANDOFF_PHYS - SF2000_BOOT_STAGE_PHYS)
#define SF2000_BOOT_ASD_HEADER 0x200u
#define SF2000_BOOT_ASD_ENTRY_OFFSET 0xe00u
#define SF2000_BOOT_ASD_DEST 0x80000200u
#define SF2000_BOOT_BIN_DEST 0x80001000u
#define SF2000_BOOT_STOCK_RESET_COUNT 0xfffff000u

#define SF2000_BOOT_KEY(id) (1u << (id))
#define SF2000_BOOT_DIRECTION_MASK \
  (SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_UP) | \
   SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_DOWN) | \
   SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_L) | \
   SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_R))

extern const uint8_t sf2000_boot_handoff_start[];
extern const uint8_t sf2000_boot_handoff_end[];

static struct sf2000_storage_entry g_boot_entries[SF2000_BOOT_ENTRY_CAP];
static char g_boot_path[SF2000_BOOT_PATH_MAX];
static char g_boot_status[SF2000_STORAGE_NAME_MAX + 1u];
static char g_boot_config_data[SF2000_BOOT_CONFIG_MAX];

struct sf2000_boot_option
{
  char text[SF2000_BOOT_OPTION_TEXT_MAX + 1u];
  char path[SF2000_BOOT_PATH_MAX];
  uint8_t explore;
};

static struct sf2000_boot_option g_boot_options[SF2000_BOOT_OPTION_CAP];
static size_t g_boot_option_count;

static int sf2000_boot_is_root(void)
{
  return strcmp(g_boot_path, "/media/mmcblk0/") == 0 ||
         strcmp(g_boot_path, "/media/mmcblk0") == 0;
}

static int sf2000_boot_reload(size_t *count)
{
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
  g_boot_status[0] = '\0';
  return 0;
}

static void sf2000_boot_draw(struct sf2000_nuttx_frontend *frontend,
                             size_t count, size_t selected, size_t first)
{
  uint16_t background = sf2000_frontend_rgb565(8u, 13u, 24u);
  uint16_t header = sf2000_frontend_rgb565(24u, 75u, 116u);
  uint16_t selected_background = sf2000_frontend_rgb565(25u, 106u, 150u);
  uint16_t text = sf2000_frontend_rgb565(235u, 240u, 244u);
  uint16_t muted = sf2000_frontend_rgb565(130u, 160u, 180u);
  uint16_t selected_text = sf2000_frontend_rgb565(255u, 255u, 255u);
  size_t visible = (SF2000_BOOT_STATUS_Y - SF2000_BOOT_LIST_Y) /
                   SF2000_BOOT_ROW_HEIGHT;
  size_t row;

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_nuttx_frontend_fill(frontend, 0u, 0u, 320u, 11u, header);
  sf2000_nuttx_frontend_draw_text(frontend, 6u, 2u, "SF2000 EXPLORER",
                                  selected_text, header, 314u);
  sf2000_nuttx_frontend_draw_text(frontend, 6u, 14u, g_boot_path,
                                  muted, background, 314u);

  for (row = 0; row < visible && first + row < count; row++)
    {
      size_t index = first + row;
      size_t y = SF2000_BOOT_LIST_Y + row * SF2000_BOOT_ROW_HEIGHT;
      uint16_t foreground = index == selected ? selected_text : text;
      uint16_t row_background = index == selected ? selected_background :
                                background;
      const char *name = g_boot_entries[index].name;

      sf2000_nuttx_frontend_fill(frontend, 0u, y - 1u, 320u,
                                  SF2000_BOOT_ROW_HEIGHT, row_background);
      sf2000_nuttx_frontend_draw_text(frontend, 3u, y,
                                      index == selected ? ">" : " ",
                                      foreground, row_background, 10u);
      sf2000_nuttx_frontend_draw_text(frontend, 13u, y, name,
                                      foreground, row_background, 314u);
    }

  if (count == 0u)
    {
      sf2000_nuttx_frontend_draw_text(
        frontend, 13u, SF2000_BOOT_LIST_Y,
        g_boot_status[0] != '\0' ? g_boot_status : "Directory empty",
        text, background, 314u);
    }
  if (g_boot_status[0] != '\0' && count != 0u)
    {
      sf2000_nuttx_frontend_draw_text(frontend, 6u, SF2000_BOOT_STATUS_Y,
                                      g_boot_status, muted, background,
                                      314u);
    }
  else
    {
      sf2000_nuttx_frontend_draw_text(
        frontend, 6u, SF2000_BOOT_STATUS_Y,
        "A:open/boot file  B:back  L/R:page", muted, background, 314u);
    }
  (void)sf2000_nuttx_frontend_present(frontend);
}

static void sf2000_boot_draw_options(
  struct sf2000_nuttx_frontend *frontend, size_t selected, size_t first)
{
  uint16_t background = sf2000_frontend_rgb565(8u, 13u, 24u);
  uint16_t header = sf2000_frontend_rgb565(24u, 75u, 116u);
  uint16_t selected_background = sf2000_frontend_rgb565(25u, 106u, 150u);
  uint16_t text = sf2000_frontend_rgb565(235u, 240u, 244u);
  uint16_t muted = sf2000_frontend_rgb565(130u, 160u, 180u);
  uint16_t selected_text = sf2000_frontend_rgb565(255u, 255u, 255u);
  size_t visible = (SF2000_BOOT_STATUS_Y - SF2000_BOOT_LIST_Y) /
                   SF2000_BOOT_ROW_HEIGHT;
  size_t row;

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_nuttx_frontend_fill(frontend, 0u, 0u, 320u, 11u, header);
  sf2000_nuttx_frontend_draw_text(frontend, 6u, 2u, "BOOT OPTIONS",
                                  selected_text, header, 314u);
  sf2000_nuttx_frontend_draw_text(frontend, 6u, 14u,
                                  "/media/mmcblk0/bios/boot.cfg", muted,
                                  background, 314u);
  for (row = 0; row < visible && first + row < g_boot_option_count; row++)
    {
      size_t index = first + row;
      size_t y = SF2000_BOOT_LIST_Y + row * SF2000_BOOT_ROW_HEIGHT;
      uint16_t foreground = index == selected ? selected_text : text;
      uint16_t row_background = index == selected ? selected_background :
                                background;

      sf2000_nuttx_frontend_fill(frontend, 0u, y - 1u, 320u,
                                  SF2000_BOOT_ROW_HEIGHT, row_background);
      sf2000_nuttx_frontend_draw_text(frontend, 3u, y,
                                      index == selected ? ">" : " ",
                                      foreground, row_background, 10u);
      sf2000_nuttx_frontend_draw_text(frontend, 13u, y,
                                      g_boot_options[index].text, foreground,
                                      row_background, 314u);
    }
  if (g_boot_status[0] != '\0')
    {
      sf2000_nuttx_frontend_draw_text(frontend, 6u, SF2000_BOOT_STATUS_Y,
                                      g_boot_status, muted, background,
                                      314u);
    }
  else
    {
      sf2000_nuttx_frontend_draw_text(frontend, 6u, SF2000_BOOT_STATUS_Y,
                                      "A:boot  B:explore  UP/DOWN:move",
                                      muted, background, 314u);
    }
  (void)sf2000_nuttx_frontend_present(frontend);
}

static void sf2000_boot_draw_countdown(
  struct sf2000_nuttx_frontend *frontend, unsigned int seconds,
  const char *option)
{
  uint16_t background = sf2000_frontend_rgb565(8u, 13u, 24u);
  uint16_t header = sf2000_frontend_rgb565(24u, 75u, 116u);
  uint16_t text = sf2000_frontend_rgb565(235u, 240u, 244u);
  uint16_t selected_text = sf2000_frontend_rgb565(255u, 255u, 255u);
  char message[SF2000_BOOT_PATH_MAX + 32u];

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_nuttx_frontend_fill(frontend, 0u, 0u, 320u, 11u, header);
  sf2000_nuttx_frontend_draw_text(frontend, 6u, 2u, "BOOT OPTIONS",
                                  selected_text, header, 314u);
  snprintf(message, sizeof(message), "Booting %.285s", option);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 70u, message, text,
                                  background, 314u);
  snprintf(message, sizeof(message), "in %u seconds", seconds);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 100u, message, text,
                                  background, 314u);
  sf2000_nuttx_frontend_draw_text(frontend, 13u, 140u,
                                  "Press any button to interrupt", text,
                                  background, 314u);
  (void)sf2000_nuttx_frontend_present(frontend);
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

static int sf2000_boot_config_finish(void)
{
  size_t i;

  /* Keep exactly one explorer entry, and make it the final menu item even
   * when a hand-edited file placed it earlier in the list. */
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
  return sf2000_boot_config_add("explore");
}

static int sf2000_boot_config_load(unsigned int *delay_seconds)
{
  size_t size = 0u;
  size_t offset = 0u;
  int have_delay = 0;
  char *cursor;

  g_boot_option_count = 0u;
  memset(g_boot_options, 0, sizeof(g_boot_options));
  if (sf2000_storage_read_file(SF2000_BOOT_CONFIG_PATH,
                               g_boot_config_data,
                               sizeof(g_boot_config_data) - 1u,
                               &size) != 0 || size == 0u)
    {
      sf2000_retained_mark("bootloader-config-missing",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      return -1;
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
      if (!have_delay)
        {
          char *end_number;
          unsigned long parsed;

          if (trimmed[0] < '0' || trimmed[0] > '9')
            {
              sf2000_retained_mark("bootloader-config-invalid",
                                   SF2000_RETAINED_KIND_BOOT, 3u);
              return -1;
            }
          parsed = strtoul(trimmed, &end_number, 10);

          end_number = sf2000_boot_trim(end_number);
          if (end_number == trimmed || *end_number != '\0' ||
              parsed > 3600ul)
            {
              sf2000_retained_mark("bootloader-config-invalid",
                                   SF2000_RETAINED_KIND_BOOT, 1u);
              return -1;
            }
          if (delay_seconds != NULL)
            *delay_seconds = (unsigned int)parsed;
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
  sf2000_retained_mark("bootloader-config-options",
                       SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)g_boot_option_count);
  return g_boot_option_count != 0u ? 0 : -1;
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

static uint32_t sf2000_boot_crc32_mpeg2(const uint8_t *data, size_t size)
{
  uint32_t crc = 0xffffffffu;
  size_t i;
  unsigned int bit;

  for (i = 0; i < size; i++)
    {
      crc ^= (uint32_t)data[i] << 24;
      for (bit = 0; bit < 8u; bit++)
        crc = (crc & 0x80000000u) != 0u ?
              (crc << 1) ^ 0x04c11db7u : crc << 1;
    }
  return crc;
}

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

static void sf2000_boot_stock_reset(void)
{
  /* The vendor loader owns the reset entry point.  Arming WDT0 with the
   * short restart count is the same reset mechanism used by the Linux port;
   * unlike a software jump it re-enters the stock SF2000/GB300 loader. */
  sf2000_boot_disable_interrupts();
  sf2000_retained_mark("bootloader-stock-reboot",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_BOOT_STOCK_RESET_COUNT);
  SF2000_REG8(SF2000_WDT_CONF) = 0u;
  SF2000_REG32(SF2000_WDT_COUNT) = SF2000_BOOT_STOCK_RESET_COUNT;
  SF2000_REG8(SF2000_WDT_CONF) = SF2000_WDT_CONF_ENABLE;
  for (;;)
    {
    }
}

typedef void (*sf2000_boot_handoff_fn)(const uint8_t *source,
                                       uint32_t size, uint32_t destination);

static int sf2000_boot_image(const char *path, int is_asd)
{
  uint8_t *stage = (uint8_t *)SF2000_KSEG1(SF2000_BOOT_STAGE_PHYS);
  size_t file_size = 0u;
  size_t payload_size;
  const uint8_t *source;
  uint32_t destination;
  size_t handoff_size = (size_t)(sf2000_boot_handoff_end -
                                 sf2000_boot_handoff_start);
  sf2000_boot_handoff_fn handoff;

  sf2000_retained_mark("bootloader-image-open", SF2000_RETAINED_KIND_BOOT,
                       sf2000_boot_ends_with_ci(path, ".asd") ? 1u : 2u);
  if (sf2000_storage_read_file(path, stage, SF2000_BOOT_STAGE_BYTES,
                               &file_size) != 0 || file_size == 0u)
    {
      strcpy(g_boot_status, "Image read failed");
      sf2000_retained_mark("bootloader-image-read-fail",
                           SF2000_RETAINED_KIND_BOOT, 0u);
      return -1;
    }

  source = stage;
  payload_size = file_size;
  destination = SF2000_BOOT_BIN_DEST;
  if (is_asd)
    {
      uint32_t expected_size;
      uint32_t expected_crc;

      if (file_size <= SF2000_BOOT_ASD_HEADER ||
          memcmp(stage, "LCFG", 4u) != 0)
        {
          strcpy(g_boot_status, "Invalid ASD header");
          return -1;
        }
      payload_size = file_size - SF2000_BOOT_ASD_HEADER;
      expected_size = sf2000_boot_le32(stage + 0x184u);
      expected_crc = sf2000_boot_le32(stage + 0x18cu);
      if (expected_size != payload_size ||
          expected_crc != sf2000_boot_crc32_mpeg2(
            stage + SF2000_BOOT_ASD_HEADER, payload_size))
        {
          strcpy(g_boot_status, "ASD CRC/size check failed");
          sf2000_retained_mark("bootloader-asd-invalid",
                               SF2000_RETAINED_KIND_BOOT,
                               (uint32_t)payload_size);
          return -1;
        }
      source += SF2000_BOOT_ASD_HEADER;
      destination = SF2000_BOOT_ASD_DEST;
    }

  if (payload_size == 0u || payload_size > SF2000_BOOT_STAGE_BYTES ||
      (is_asd && payload_size <= SF2000_BOOT_ASD_ENTRY_OFFSET))
    {
      strcpy(g_boot_status, "Image is too small or too large");
      return -1;
    }
  if (handoff_size == 0u || handoff_size > 0x1000u)
    {
      strcpy(g_boot_status, "Handoff unavailable");
      return -1;
    }

  if (is_asd)
    {
      /* The stock loader accepts only BIOS/bisrv.asd after reset.  Install
       * the selected image into that fixed slot, then let the vendor loader
       * validate and launch it.  This keeps ASD behavior distinct from raw
       * direct-boot images and avoids losing an arbitrary path in reset. */
      if (sf2000_storage_install_stock_asd(stage, file_size) != 0)
        {
          strcpy(g_boot_status, "Cannot install stock ASD");
          sf2000_retained_raw_mark(0x69u, (uint32_t)file_size);
          sf2000_retained_mark("bootloader-stock-asd-install-fail",
                               SF2000_RETAINED_KIND_BOOT,
                               (uint32_t)file_size);
          return -1;
        }
      sf2000_retained_raw_mark(0x6au, (uint32_t)file_size);
      sf2000_boot_stock_reset();
    }

  memcpy((void *)SF2000_KSEG1(SF2000_BOOT_HANDOFF_PHYS),
         sf2000_boot_handoff_start, handoff_size);
  __asm__ volatile("sync" : : : "memory");
  sf2000_retained_mark("bootloader-image-ready",
                       SF2000_RETAINED_KIND_BOOT, (uint32_t)payload_size);
  sf2000_retained_raw_mark(0x66u, (uint32_t)payload_size);
  printf("sf2000-bootloader: handoff %s bytes=%u dest=0x%08x\n",
         path, (unsigned int)payload_size, (unsigned int)destination);
  sf2000_boot_disable_interrupts();
  handoff = (sf2000_boot_handoff_fn)(uintptr_t)
    SF2000_KSEG1(SF2000_BOOT_HANDOFF_PHYS);
  handoff(source, (uint32_t)payload_size, destination);
  for (;;)
    ;
  return -1;
}

static int sf2000_boot_countdown(struct sf2000_nuttx_frontend *frontend,
                                 struct sf2000_input *input,
                                 unsigned int delay_seconds,
                                 const char *option)
{
  unsigned int seconds;
  unsigned int tick;
  uint32_t current;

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

          if (option->explore)
            {
              sf2000_retained_mark("bootloader-config-explore",
                                   SF2000_RETAINED_KIND_BOOT, 2u);
              return 1;
            }
          strcpy(g_boot_status, "Booting configured image...");
          sf2000_boot_draw_options(frontend, selected, first);
          if (sf2000_boot_image(option->path,
                                sf2000_boot_ends_with_ci(option->path,
                                                         ".asd")) != 0)
            {
              strcpy(g_boot_status, "Configured image failed");
              redraw = 1;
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

  strcpy(g_boot_path, "/media/mmcblk0/");
  sf2000_retained_mark("bootloader-explorer-start",
                       SF2000_RETAINED_KIND_BOOT, 1u);

  have_config = sf2000_boot_config_load(&config_delay) == 0;
  if (have_config)
    {
      if (!g_boot_options[0].explore &&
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
      (void)sf2000_boot_option_menu(frontend, input);
    }

  strcpy(g_boot_status, "Waiting for storage...");
  sf2000_boot_draw(frontend, count, selected, first);
  (void)sf2000_boot_reload(&count);
  sf2000_boot_draw(frontend, count, selected, first);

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
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_B)) != 0u)
        {
          sf2000_boot_parent();
          selected = 0u;
          first = 0u;
          (void)sf2000_boot_reload(&count);
          redraw = 1;
        }
      if ((pressed & SF2000_BOOT_KEY(RETRO_DEVICE_ID_JOYPAD_A)) != 0u &&
          count != 0u && selected < count)
        {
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
              char image_path[SF2000_BOOT_PATH_MAX];
              int is_asd = sf2000_boot_ends_with_ci(
                g_boot_entries[selected].name, ".asd");

              if (sf2000_boot_child_path(
                    image_path, sizeof(image_path),
                    g_boot_entries[selected].name) == 0)
                {
                  strcpy(g_boot_status, "Booting image...");
                  sf2000_boot_draw(frontend, count, selected, first);
                  if (sf2000_boot_image(image_path, is_asd) != 0)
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
