/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_bootloader.h"

#include <nuttx/arch.h>
#include <stdint.h>
#include <stdio.h>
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
  sf2000_nuttx_frontend_draw_text(frontend, 6u, 2u, "SF2000 BOOTLOADER",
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
        "A:boot ASD/BIN  B:back  L/R:page", muted, background, 314u);
    }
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

static int sf2000_boot_is_image(const struct sf2000_storage_entry *entry)
{
  return entry != NULL && !entry->directory &&
         (sf2000_boot_ends_with_ci(entry->name, ".asd") ||
          sf2000_boot_ends_with_ci(entry->name, ".bin"));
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

  memcpy((void *)SF2000_KSEG1(SF2000_BOOT_HANDOFF_PHYS),
         sf2000_boot_handoff_start, handoff_size);
  __asm__ volatile("sync" : : : "memory");
  sf2000_retained_mark("bootloader-image-ready",
                       SF2000_RETAINED_KIND_BOOT, (uint32_t)payload_size);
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

  strcpy(g_boot_path, "/media/mmcblk0/");
  strcpy(g_boot_status, "Waiting for storage...");
  sf2000_retained_mark("bootloader-explorer-start",
                       SF2000_RETAINED_KIND_BOOT, 1u);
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
          else if (sf2000_boot_is_image(&g_boot_entries[selected]))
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
              strcpy(g_boot_status, "Select an ASD or BIN image");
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
