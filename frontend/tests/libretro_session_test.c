/* SPDX-License-Identifier: MIT */

#include <assert.h>
#include <string.h>

#include "sf2000_nuttx_frontend.h"

static retro_environment_t fake_environment;
static retro_video_refresh_t fake_video;
static retro_audio_sample_t fake_audio_sample;
static retro_audio_sample_batch_t fake_audio_batch;
static retro_input_poll_t fake_input_poll;
static retro_input_state_t fake_input_state;
static unsigned fake_frame;
static uint16_t fake_pixels[4 * 2] =
  { 0xf800, 0x07e0, 0x001f, 0xffff,
    0xf800, 0x07e0, 0x001f, 0xffff };
static const int16_t fake_audio[4] = { 100, -100, 200, -200 };

static void fake_set_environment(retro_environment_t callback)
{
  enum retro_pixel_format format = RETRO_PIXEL_FORMAT_RGB565;

  fake_environment = callback;
  assert(fake_environment(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format));
}

static void fake_set_video_refresh(retro_video_refresh_t callback)
{
  fake_video = callback;
}

static void fake_set_audio_sample(retro_audio_sample_t callback)
{
  fake_audio_sample = callback;
}

static void fake_set_audio_sample_batch(retro_audio_sample_batch_t callback)
{
  fake_audio_batch = callback;
}

static void fake_set_input_poll(retro_input_poll_t callback)
{
  fake_input_poll = callback;
}

static void fake_set_input_state(retro_input_state_t callback)
{
  fake_input_state = callback;
}

static void fake_init(void)
{
}

static void fake_deinit(void)
{
}

static unsigned int fake_api_version(void)
{
  return RETRO_API_VERSION;
}

static void fake_get_system_av_info(struct retro_system_av_info *info)
{
  memset(info, 0, sizeof(*info));
  info->geometry.base_width = 4;
  info->geometry.base_height = 2;
  info->geometry.max_width = 4;
  info->geometry.max_height = 2;
  info->timing.fps = 60.0;
  info->timing.sample_rate = 32000.0;
}

static bool fake_load_game(const struct retro_game_info *game)
{
  return game != NULL && game->data != NULL && game->size == 4;
}

static void fake_unload_game(void)
{
}

static void fake_run(void)
{
  assert(fake_input_poll != NULL && fake_input_state != NULL);
  fake_input_poll();
  assert(fake_input_state(0, RETRO_DEVICE_JOYPAD, 0,
                          RETRO_DEVICE_ID_JOYPAD_A) == 1);
  assert(fake_video != NULL && fake_audio_batch != NULL);
  fake_video(fake_pixels, 4, 2, 4u * sizeof(uint16_t));
  assert(fake_audio_batch(fake_audio, 2) == 2);
  fake_frame++;
}

static void fake_reset(void)
{
  fake_frame = 0;
}

static size_t fake_serialize_size(void)
{
  return sizeof(fake_frame);
}

static bool fake_serialize(void *data, size_t size)
{
  if (data == NULL || size < sizeof(fake_frame))
    {
      return false;
    }
  memcpy(data, &fake_frame, sizeof(fake_frame));
  return true;
}

static bool fake_unserialize(const void *data, size_t size)
{
  if (data == NULL || size < sizeof(fake_frame))
    {
      return false;
    }
  memcpy(&fake_frame, data, sizeof(fake_frame));
  return true;
}

struct output_state
{
  unsigned calls;
  const uint16_t *pixels;
};

static void record_output(void *context, const uint16_t *pixels,
                          size_t width, size_t height, size_t stride)
{
  struct output_state *state = context;

  assert(width == 8 && height == 4 && stride == 8);
  state->calls++;
  state->pixels = pixels;
}

struct platform_state
{
  unsigned input_polls;
  unsigned input_calls;
  unsigned audio_frames;
};

static void record_input_poll(void *context)
{
  struct platform_state *state = context;

  state->input_polls++;
}

static size_t record_audio(void *context, const int16_t *samples,
                           size_t frames)
{
  struct platform_state *state = context;

  assert(samples[0] == 100 && samples[1] == -100);
  state->audio_frames += (unsigned)frames;
  return frames;
}

static int16_t record_input(void *context, unsigned int port,
                            unsigned int device, unsigned int index,
                            unsigned int id)
{
  struct platform_state *state = context;

  assert(port == 0 && device == RETRO_DEVICE_JOYPAD && index == 0 &&
         id == RETRO_DEVICE_ID_JOYPAD_A);
  state->input_calls++;
  return 1;
}

int main(void)
{
  uint16_t framebuffer[8 * 4];
  unsigned char content[4] = { 0, 1, 2, 3 };
  unsigned char state_data[sizeof(fake_frame)];
  struct output_state output_state = { 0 };
  struct platform_state platform_state = { 0 };
  struct sf2000_nuttx_frontend output;
  struct sf2000_libretro_session session;
  struct retro_game_info game = { "test.rom", content, sizeof(content), NULL };
  struct sf2000_libretro_core core =
    {
      fake_set_environment, fake_set_video_refresh, fake_set_audio_sample,
      fake_set_audio_sample_batch, fake_set_input_poll, fake_set_input_state,
      fake_init, fake_deinit, fake_api_version, NULL, fake_get_system_av_info,
      fake_load_game, fake_unload_game, fake_run, fake_reset, NULL,
      fake_serialize_size, fake_serialize, fake_unserialize, NULL, NULL
    };
  struct sf2000_frontend_services services =
    { &platform_state, NULL, NULL, record_audio, record_input, NULL,
      "/system", "/saves", record_input_poll };
  struct sf2000_libretro_core_entry entries[] =
    { { "nes", "nes|fds", core }, { "gba", "gba|zip", core } };

  assert(sf2000_libretro_select_core(entries, 2, "game.NES", false) ==
         &entries[0]);
  assert(sf2000_libretro_select_core(entries, 2, "game.unknown", false) ==
         NULL);
  assert(sf2000_libretro_select_core(entries, 2, "game.unknown", true) ==
         &entries[0]);
  assert(sf2000_nuttx_frontend_init(
           &output, (struct sf2000_frontend_framebuffer)
           { framebuffer, 8, 4, 8 }, record_output, &output_state) == 0);
  assert(sf2000_libretro_session_init(&session, &output, core, services) == 0);
  assert(sf2000_libretro_session_load(&session, &game) == 0);
  assert(sf2000_libretro_session_run(&session) == 0);
  assert(output_state.calls == 1 && output_state.pixels == framebuffer);
  assert(framebuffer[0] == 0xf800 && framebuffer[7] == 0xffff);
  assert(platform_state.input_polls == 1 &&
         platform_state.input_calls == 1 && platform_state.audio_frames == 2);
  assert(sf2000_libretro_session_frame_count(&session) == 1);
  assert(sf2000_libretro_session_serialize_size(&session) == sizeof(fake_frame));
  assert(sf2000_libretro_session_save_state(&session, state_data,
                                             sizeof(state_data)) == 0);
  assert(sf2000_libretro_session_reset(&session) == 0 && fake_frame == 0);
  assert(sf2000_libretro_session_load_state(&session, state_data,
                                             sizeof(state_data)) == 0);
  assert(fake_frame == 1);
  assert(fake_audio_sample != NULL);
  sf2000_libretro_session_unload(&session);
  return 0;
}
