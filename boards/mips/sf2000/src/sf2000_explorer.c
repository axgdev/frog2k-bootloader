/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_explorer.h"

#include <nuttx/arch.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <arch/chip/retained.h>

#include "libretro_min.h"
#include "sf2000_board.h"
#include "sf2000_input.h"
#include "sf2000_nuttx_frontend.h"
#include "sf2000_storage.h"
#include "sf2000_watchdog.h"

#define SF2000_EXPLORER_PATH_MAX 512u
#define SF2000_EXPLORER_ENTRY_CAP 96u
#define SF2000_EXPLORER_ROW_HEIGHT 10u
#define SF2000_EXPLORER_LIST_Y 30u
#define SF2000_EXPLORER_STATUS_Y 222u
#define SF2000_EXPLORER_INPUT_INTERVAL_MS 5u
#define SF2000_EXPLORER_STORAGE_RETRY_TICKS (1000u / \
                                             SF2000_EXPLORER_INPUT_INTERVAL_MS)
#define SF2000_EXPLORER_REPEAT_DELAY_TICKS (200u / \
                                            SF2000_EXPLORER_INPUT_INTERVAL_MS)
#define SF2000_EXPLORER_REPEAT_INTERVAL_TICKS (40u / \
                                               SF2000_EXPLORER_INPUT_INTERVAL_MS)

#define SF2000_EXPLORER_KEY(id) (1u << (id))
#define SF2000_EXPLORER_DIRECTION_MASK \
  (SF2000_EXPLORER_KEY(RETRO_DEVICE_ID_JOYPAD_UP) | \
   SF2000_EXPLORER_KEY(RETRO_DEVICE_ID_JOYPAD_DOWN) | \
   SF2000_EXPLORER_KEY(RETRO_DEVICE_ID_JOYPAD_L) | \
   SF2000_EXPLORER_KEY(RETRO_DEVICE_ID_JOYPAD_R))

static struct sf2000_storage_entry g_explorer_entries[
  SF2000_EXPLORER_ENTRY_CAP];
static char g_explorer_path[SF2000_EXPLORER_PATH_MAX];
static char g_explorer_status[SF2000_STORAGE_NAME_MAX + 1u];

static int sf2000_explorer_is_root(void)
{
  return strcmp(g_explorer_path, "/media/mmcblk0/") == 0 ||
         strcmp(g_explorer_path, "/media/mmcblk0") == 0;
}

static int sf2000_explorer_reload(size_t *count)
{
  int result;

  memset(g_explorer_entries, 0, sizeof(g_explorer_entries));
  result = sf2000_storage_list_directory(
    g_explorer_path, g_explorer_entries, SF2000_EXPLORER_ENTRY_CAP, count);
  if (result < 0)
    {
      *count = 0;
      strcpy(g_explorer_status, "Waiting for storage...");
      return -1;
    }
  g_explorer_status[0] = '\0';
  return 0;
}

static void sf2000_explorer_draw(struct sf2000_nuttx_frontend *frontend,
                                 size_t count, size_t selected,
                                 size_t first)
{
  uint16_t background = sf2000_frontend_rgb565(8u, 13u, 24u);
  uint16_t header = sf2000_frontend_rgb565(24u, 75u, 116u);
  uint16_t selected_background = sf2000_frontend_rgb565(25u, 106u, 150u);
  uint16_t text = sf2000_frontend_rgb565(235u, 240u, 244u);
  uint16_t muted = sf2000_frontend_rgb565(130u, 160u, 180u);
  uint16_t selected_text = sf2000_frontend_rgb565(255u, 255u, 255u);
  size_t visible = (SF2000_EXPLORER_STATUS_Y - SF2000_EXPLORER_LIST_Y) /
                   SF2000_EXPLORER_ROW_HEIGHT;
  size_t row;

  sf2000_nuttx_frontend_clear(frontend, background);
  sf2000_nuttx_frontend_fill(frontend, 0u, 0u, 320u, 11u, header);
  sf2000_nuttx_frontend_draw_text(frontend, 6u, 2u, "NUTTX FILE EXPLORER",
                                  selected_text, header, 314u);
  sf2000_nuttx_frontend_draw_text(frontend, 6u, 14u, g_explorer_path,
                                  muted, background, 314u);

  for (row = 0; row < visible && first + row < count; row++)
    {
      size_t index = first + row;
      size_t y = SF2000_EXPLORER_LIST_Y + row * SF2000_EXPLORER_ROW_HEIGHT;
      uint16_t foreground = index == selected ? selected_text : text;
      uint16_t row_background = index == selected ? selected_background :
                                background;

      sf2000_nuttx_frontend_fill(frontend, 0u, y - 1u, 320u,
                                  SF2000_EXPLORER_ROW_HEIGHT,
                                  row_background);
      sf2000_nuttx_frontend_draw_text(frontend, 3u, y,
                                      index == selected ? ">" : " ",
                                      foreground, row_background, 10u);
      sf2000_nuttx_frontend_draw_text(
        frontend, 13u, y, g_explorer_entries[index].name, foreground,
        row_background, 314u);
    }

  if (count == 0u)
    {
      sf2000_nuttx_frontend_draw_text(frontend, 13u, SF2000_EXPLORER_LIST_Y,
                                      g_explorer_status[0] != '\0' ?
                                      g_explorer_status : "Directory empty",
                                      text, background, 314u);
    }
  if (g_explorer_status[0] != '\0' && count != 0u)
    {
      sf2000_nuttx_frontend_draw_text(frontend, 6u, SF2000_EXPLORER_STATUS_Y,
                                      g_explorer_status, muted, background,
                                      314u);
    }
  else
    {
      sf2000_nuttx_frontend_draw_text(
        frontend, 6u, SF2000_EXPLORER_STATUS_Y,
        "A:open  B:back  UP/DOWN:move  L/R:page", muted, background, 314u);
    }
  (void)sf2000_nuttx_frontend_present(frontend);
}

static int sf2000_explorer_append(const char *name)
{
  size_t length = strlen(g_explorer_path);
  size_t name_length = strlen(name);

  if (length + name_length + 2u > sizeof(g_explorer_path))
    {
      return -1;
    }
  if (length != 0u && g_explorer_path[length - 1u] != '/')
    {
      g_explorer_path[length++] = '/';
    }
  memcpy(g_explorer_path + length, name, name_length + 1u);
  return 0;
}

static void sf2000_explorer_parent(void)
{
  size_t length;

  if (sf2000_explorer_is_root())
    {
      strcpy(g_explorer_status, "Already at card root");
      return;
    }
  length = strlen(g_explorer_path);
  while (length != 0u && g_explorer_path[length - 1u] == '/')
    {
      g_explorer_path[--length] = '\0';
    }
  while (length != 0u && g_explorer_path[length - 1u] != '/')
    {
      g_explorer_path[--length] = '\0';
    }
  if (length == 0u)
    {
      strcpy(g_explorer_path, "/media/mmcblk0/");
    }
  else
    {
      g_explorer_path[length] = '\0';
    }
  g_explorer_status[0] = '\0';
}

void sf2000_explorer_run(struct sf2000_nuttx_frontend *frontend,
                         struct sf2000_input *input)
{
  size_t count = 0;
  size_t selected = 0;
  size_t first = 0;
  uint32_t previous = 0u;
  uint32_t previous_directional = 0u;
  unsigned int repeat_ticks = 0u;
  int redraw = 1;
  unsigned int storage_retry_ticks =
    SF2000_EXPLORER_STORAGE_RETRY_TICKS;

  strcpy(g_explorer_path, "/media/mmcblk0/");
  strcpy(g_explorer_status, "Waiting for storage...");
  sf2000_retained_mark("nuttx-explorer-start", SF2000_RETAINED_KIND_BOOT,
                       1u);
  printf("sf2000-nuttx: file explorer path=%s\n", g_explorer_path);
  /* Enter the application immediately.  The first frame is useful even if
   * the bootloader's card mount has not completed yet; reload below replaces
   * it with the directory as soon as the storage ABI responds. */
  sf2000_explorer_draw(frontend, count, selected, first);
  (void)sf2000_explorer_reload(&count);
  sf2000_explorer_draw(frontend, count, selected, first);

  for (;;)
    {
      uint32_t current;
      uint32_t pressed;
      uint32_t directional;
      size_t visible = (SF2000_EXPLORER_STATUS_Y - SF2000_EXPLORER_LIST_Y) /
                       SF2000_EXPLORER_ROW_HEIGHT;

      sf2000_watchdog_pet();
      sf2000_input_poll(input);
      current = sf2000_input_buttons(input);
      pressed = current & ~previous;
      directional = current & SF2000_EXPLORER_DIRECTION_MASK;
      if (directional == 0u)
        {
          repeat_ticks = 0u;
        }
      else if (directional != previous_directional)
        {
          repeat_ticks = SF2000_EXPLORER_REPEAT_DELAY_TICKS;
        }
      else if (repeat_ticks != 0u)
        {
          repeat_ticks--;
        }
      else
        {
          /* Repeat only navigation keys.  A/B remain edge-triggered so a
           * held key cannot repeatedly enter directories or select files. */
          pressed |= directional;
          repeat_ticks = SF2000_EXPLORER_REPEAT_INTERVAL_TICKS - 1u;
        }
      previous = current;
      previous_directional = directional;

      if ((pressed & SF2000_EXPLORER_KEY(RETRO_DEVICE_ID_JOYPAD_UP)) != 0u &&
          count != 0u)
        {
          selected = selected == 0u ? count - 1u : selected - 1u;
          redraw = 1;
        }
      if ((pressed & SF2000_EXPLORER_KEY(RETRO_DEVICE_ID_JOYPAD_DOWN)) != 0u &&
          count != 0u)
        {
          selected = selected + 1u < count ? selected + 1u : 0u;
          redraw = 1;
        }
      if ((pressed & SF2000_EXPLORER_KEY(RETRO_DEVICE_ID_JOYPAD_L)) != 0u &&
          count != 0u)
        {
          selected = selected > visible ? selected - visible : 0u;
          redraw = 1;
        }
      if ((pressed & SF2000_EXPLORER_KEY(RETRO_DEVICE_ID_JOYPAD_R)) != 0u &&
          count != 0u)
        {
          selected = selected + visible < count ? selected + visible :
                    count - 1u;
          redraw = 1;
        }
      if ((pressed & SF2000_EXPLORER_KEY(RETRO_DEVICE_ID_JOYPAD_B)) != 0u)
        {
          sf2000_explorer_parent();
          selected = 0u;
          first = 0u;
          (void)sf2000_explorer_reload(&count);
          redraw = 1;
        }
      if ((pressed & SF2000_EXPLORER_KEY(RETRO_DEVICE_ID_JOYPAD_A)) != 0u &&
          count != 0u && selected < count)
        {
          if (g_explorer_entries[selected].directory)
            {
              if (sf2000_explorer_append(g_explorer_entries[selected].name) == 0)
                {
                  sf2000_retained_mark("nuttx-explorer-enter",
                                       SF2000_RETAINED_KIND_BOOT, 1u);
                  selected = 0u;
                  first = 0u;
                  (void)sf2000_explorer_reload(&count);
                  redraw = 1;
                }
            }
          else
            {
              snprintf(g_explorer_status, sizeof(g_explorer_status),
                       "Selected: %.245s",
                       g_explorer_entries[selected].name);
              sf2000_retained_mark("nuttx-explorer-file",
                                   SF2000_RETAINED_KIND_BOOT,
                                   (uint32_t)selected);
              redraw = 1;
            }
        }

      /* The stock loader mounts the card before entering NuttX, but a quick
       * powercycle can leave that one mount attempt temporarily unavailable.
       * Keep the explorer alive and retry the current directory instead of
       * turning a transient card error into a permanent empty screen. */
      if (count == 0u &&
          (strcmp(g_explorer_status, "Waiting for storage...") == 0 ||
           strcmp(g_explorer_status, "SD directory unavailable") == 0) &&
          storage_retry_ticks == 0u)
        {
          if (sf2000_explorer_reload(&count) == 0)
            {
              selected = 0u;
              first = 0u;
              redraw = 1;
            }
          storage_retry_ticks = SF2000_EXPLORER_STORAGE_RETRY_TICKS;
        }
      if (storage_retry_ticks != 0u)
        {
          storage_retry_ticks--;
        }

      if (selected < first)
        {
          first = selected;
        }
      else if (selected >= first + visible && visible != 0u)
        {
          first = selected - visible + 1u;
        }
      if (redraw)
        {
          sf2000_explorer_draw(frontend, count, selected, first);
          redraw = 0;
        }

      up_mdelay(SF2000_EXPLORER_INPUT_INTERVAL_MS);
    }
}
