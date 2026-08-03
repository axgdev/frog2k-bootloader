/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_frontend_smoke_core.h"

#include <string.h>

#define SMOKE_WIDTH 160u
#define SMOKE_HEIGHT 120u
#define SMOKE_AUDIO_FRAMES 512u

static retro_environment_t smoke_environment;
static retro_video_refresh_t smoke_video;
static retro_audio_sample_t smoke_audio_sample;
static retro_audio_sample_batch_t smoke_audio_batch;
static retro_input_poll_t smoke_input_poll;
static retro_input_state_t smoke_input_state;
static uint16_t smoke_frame[SMOKE_WIDTH * SMOKE_HEIGHT];
static int16_t smoke_audio[SMOKE_AUDIO_FRAMES * 2u];
static unsigned int smoke_frame_number;
static unsigned int smoke_phase;

static void smoke_set_environment(retro_environment_t callback)
{
  smoke_environment = callback;
}

static void smoke_set_video_refresh(retro_video_refresh_t callback)
{
  smoke_video = callback;
}

static void smoke_set_audio_sample(retro_audio_sample_t callback)
{
  smoke_audio_sample = callback;
}

static void smoke_set_audio_sample_batch(retro_audio_sample_batch_t callback)
{
  smoke_audio_batch = callback;
}

static void smoke_set_input_poll(retro_input_poll_t callback)
{
  smoke_input_poll = callback;
}

static void smoke_set_input_state(retro_input_state_t callback)
{
  smoke_input_state = callback;
}

static void smoke_init(void)
{
  enum retro_pixel_format format = RETRO_PIXEL_FORMAT_RGB565;

  smoke_frame_number = 0;
  smoke_phase = 0;
  if (smoke_environment != NULL)
    {
      (void)smoke_environment(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format);
    }
}

static void smoke_deinit(void)
{
}

static unsigned int smoke_api_version(void)
{
  return RETRO_API_VERSION;
}

static void smoke_get_system_info(struct retro_system_info *info)
{
  if (info != NULL)
    {
      memset(info, 0, sizeof(*info));
      info->library_name = "SF2000 NuttX frontend smoke";
      info->library_version = "1";
      info->valid_extensions = "bin|a26";
    }
}

static void smoke_get_system_av_info(struct retro_system_av_info *info)
{
  if (info != NULL)
    {
      memset(info, 0, sizeof(*info));
      info->geometry.base_width = SMOKE_WIDTH;
      info->geometry.base_height = SMOKE_HEIGHT;
      info->geometry.max_width = SMOKE_WIDTH;
      info->geometry.max_height = SMOKE_HEIGHT;
      info->geometry.aspect_ratio = 4.0f / 3.0f;
      info->timing.fps = 60.0;
      info->timing.sample_rate = 32000.0;
    }
}

static bool smoke_load_game(const struct retro_game_info *game)
{
  return game != NULL;
}

static void smoke_unload_game(void)
{
}

static uint16_t smoke_color(unsigned int red, unsigned int green,
                            unsigned int blue)
{
  return (uint16_t)(((red & 0x1fu) << 11) |
                    ((green & 0x3fu) << 5) | (blue & 0x1fu));
}

static void smoke_run(void)
{
  unsigned int y;
  unsigned int x;
  unsigned int i;
  unsigned int button = 0;

  if (smoke_input_poll != NULL)
    {
      smoke_input_poll();
    }
  if (smoke_input_state != NULL)
    {
      button = smoke_input_state(0, RETRO_DEVICE_JOYPAD, 0,
                                 RETRO_DEVICE_ID_JOYPAD_A) != 0;
    }

  for (y = 0; y < SMOKE_HEIGHT; y++)
    {
      for (x = 0; x < SMOKE_WIDTH; x++)
        {
          unsigned int band = ((x + smoke_frame_number) >> 4) & 7u;
          unsigned int red = (band == 0 || band == 1 || band == 7) ?
                             31u : (button ? 8u : 2u);
          unsigned int green = (band == 1 || band == 2 || band == 3) ?
                               63u : (button ? 10u : 3u);
          unsigned int blue = (band >= 4u && band <= 6u) ?
                              31u : (button ? 12u : 2u);

          smoke_frame[y * SMOKE_WIDTH + x] =
            smoke_color(red, green, blue);
        }
    }

  for (i = 0; i < SMOKE_AUDIO_FRAMES; i++)
    {
      unsigned int phase = (smoke_phase + i * 96u) & 0xffffu;
      int32_t value = phase < 32768u ? (int32_t)phase :
                                      (int32_t)phase - 65536;
      int16_t sample = (int16_t)(value / 4);

      smoke_audio[i * 2u] = sample;
      smoke_audio[i * 2u + 1u] = sample;
    }
  smoke_phase = (smoke_phase + SMOKE_AUDIO_FRAMES * 96u) & 0xffffu;

  if (smoke_video != NULL)
    {
      smoke_video(smoke_frame, SMOKE_WIDTH, SMOKE_HEIGHT,
                  SMOKE_WIDTH * sizeof(smoke_frame[0]));
    }
  if (smoke_audio_batch != NULL)
    {
      (void)smoke_audio_batch(smoke_audio, SMOKE_AUDIO_FRAMES);
    }
  else if (smoke_audio_sample != NULL)
    {
      for (i = 0; i < SMOKE_AUDIO_FRAMES; i++)
        {
          smoke_audio_sample(smoke_audio[i * 2u], smoke_audio[i * 2u + 1u]);
        }
    }
  smoke_frame_number++;
}

static void smoke_reset(void)
{
  smoke_frame_number = 0;
  smoke_phase = 0;
}

struct sf2000_libretro_core sf2000_frontend_smoke_core(void)
{
  struct sf2000_libretro_core core =
    {
      smoke_set_environment,
      smoke_set_video_refresh,
      smoke_set_audio_sample,
      smoke_set_audio_sample_batch,
      smoke_set_input_poll,
      smoke_set_input_state,
      smoke_init,
      smoke_deinit,
      smoke_api_version,
      smoke_get_system_info,
      smoke_get_system_av_info,
      smoke_load_game,
      smoke_unload_game,
      smoke_run,
      smoke_reset,
      0,
      0,
      0,
      0,
      0
    };

  return core;
}
