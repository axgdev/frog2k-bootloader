/* SPDX-License-Identifier: Apache-2.0 */

#ifndef SF2000_NUTTX_FRONTEND_H
#define SF2000_NUTTX_FRONTEND_H

#include <stddef.h>
#include <stdint.h>

#include "libretro_min.h"

#define SF2000_FRONTEND_WIDTH 320u
#define SF2000_FRONTEND_HEIGHT 240u
#define SF2000_FRONTEND_AUDIO_FRAMES 2048u
#define SF2000_FRONTEND_MAX_VARIABLES 32u

struct sf2000_frontend_framebuffer
{
  uint16_t *pixels;
  size_t width;
  size_t height;
  size_t stride_pixels;
};

typedef void (*sf2000_frontend_present_fn)(void *context,
                                            const uint16_t *pixels,
                                            size_t width,
                                            size_t height,
                                            size_t stride_pixels);

struct sf2000_nuttx_frontend
{
  struct sf2000_frontend_framebuffer framebuffer;
  sf2000_frontend_present_fn present;
  void *present_context;
  uint32_t frame_number;
};

/* OS-facing services.  None of these callbacks expose SF2000 registers or
 * vendor/HCRTOS types; the board adapter owns those details. */
typedef uint64_t (*sf2000_frontend_clock_us_fn)(void *context);
typedef void (*sf2000_frontend_video_fn)(void *context,
                                          const uint16_t *pixels,
                                          size_t width, size_t height,
                                          size_t stride_pixels);
typedef void (*sf2000_frontend_input_poll_fn)(void *context);
typedef size_t (*sf2000_frontend_audio_fn)(void *context,
                                            const int16_t *samples,
                                            size_t frames);
typedef int16_t (*sf2000_frontend_input_fn)(void *context,
                                             unsigned int port,
                                             unsigned int device,
                                             unsigned int index,
                                             unsigned int id);
typedef void (*sf2000_frontend_log_fn)(void *context,
                                        enum retro_log_level level,
                                        const char *message);

struct sf2000_frontend_services
{
  void *context;
  sf2000_frontend_clock_us_fn clock_us;
  sf2000_frontend_video_fn video;
  sf2000_frontend_audio_fn audio;
  sf2000_frontend_input_fn input;
  sf2000_frontend_log_fn log;
  const char *system_directory;
  const char *save_directory;
  sf2000_frontend_input_poll_fn input_poll;
};

struct sf2000_libretro_core_entry
{
  const char *name;
  const char *valid_extensions;
  struct sf2000_libretro_core core;
};

struct sf2000_libretro_session
{
  struct sf2000_nuttx_frontend *output;
  struct sf2000_frontend_services services;
  struct sf2000_libretro_core core;
  struct retro_system_av_info av_info;
  enum retro_pixel_format pixel_format;
  const struct retro_variable *variables;
  bool core_initialized;
  bool game_loaded;
  bool paused;
  bool variable_update;
  uint64_t frame_count;
  uint32_t audio_head;
  uint32_t audio_tail;
  uint32_t audio_frames;
  uint32_t audio_overruns;
  int16_t audio_buffer[SF2000_FRONTEND_AUDIO_FRAMES * 2u];
};

/* Initialize a frontend over caller-owned, uncached framebuffer memory. */
int sf2000_nuttx_frontend_init(struct sf2000_nuttx_frontend *frontend,
                               struct sf2000_frontend_framebuffer framebuffer,
                               sf2000_frontend_present_fn present,
                               void *present_context);

/* Draw the small hardware bring-up screen used before libretro is attached. */
void sf2000_nuttx_frontend_draw_test_pattern(
  struct sf2000_nuttx_frontend *frontend);

/* Small allocation-free text primitives for early-boot applications. */
void sf2000_nuttx_frontend_clear(struct sf2000_nuttx_frontend *frontend,
                                 uint16_t color);
void sf2000_nuttx_frontend_fill(struct sf2000_nuttx_frontend *frontend,
                                size_t x, size_t y, size_t width,
                                size_t height, uint16_t color);
void sf2000_nuttx_frontend_fill_round(
  struct sf2000_nuttx_frontend *frontend, size_t x, size_t y, size_t width,
  size_t height, size_t radius, uint16_t color, uint16_t corner_color);
/* Renders the 5x7 bitmap text at an exact scale_num/scale_den (e.g.
 * 3/2 for 1.5x, 4/2 for 2x, 1/1 for 1x); glyph pixels become integer
 * blocks whose sizes alternate to average the requested fraction. */
void sf2000_nuttx_frontend_draw_text_scaled(
  struct sf2000_nuttx_frontend *frontend, size_t x, size_t y,
  const char *text, uint16_t foreground, uint16_t background,
  size_t max_width, unsigned int scale_num, unsigned int scale_den);
void sf2000_nuttx_frontend_draw_text(
  struct sf2000_nuttx_frontend *frontend, size_t x, size_t y,
  const char *text, uint16_t foreground, uint16_t background,
  size_t max_width);

/* Present one frame and advance the monotonically increasing frame number. */
int sf2000_nuttx_frontend_present(struct sf2000_nuttx_frontend *frontend);

/* RGB565 helpers shared by the NuttX display adapter and tests. */
uint16_t sf2000_frontend_rgb565(uint8_t red, uint8_t green, uint8_t blue);

/* Initialize one statically linked libretro session.  Only one session is
 * supported at a time, matching the device's single game execution path. */
int sf2000_libretro_session_init(
  struct sf2000_libretro_session *session,
  struct sf2000_nuttx_frontend *output,
  struct sf2000_libretro_core core,
  struct sf2000_frontend_services services);

int sf2000_libretro_session_load(
  struct sf2000_libretro_session *session,
  const struct retro_game_info *game);

int sf2000_libretro_session_run(struct sf2000_libretro_session *session);
int sf2000_libretro_session_reset(struct sf2000_libretro_session *session);
void sf2000_libretro_session_pause(struct sf2000_libretro_session *session,
                                   bool paused);
void sf2000_libretro_session_unload(struct sf2000_libretro_session *session);

size_t sf2000_libretro_session_serialize_size(
  const struct sf2000_libretro_session *session);
int sf2000_libretro_session_save_state(
  struct sf2000_libretro_session *session, void *data, size_t size);
int sf2000_libretro_session_load_state(
  struct sf2000_libretro_session *session, const void *data, size_t size);

uint64_t sf2000_libretro_session_frame_count(
  const struct sf2000_libretro_session *session);
uint32_t sf2000_libretro_session_audio_overruns(
  const struct sf2000_libretro_session *session);

/* Select by the final path extension.  If no extension matches and
 * allow_fallback is true, return the first available core so unknown systems
 * remain user-selectable instead of being rejected by the browser. */
const struct sf2000_libretro_core_entry *sf2000_libretro_select_core(
  const struct sf2000_libretro_core_entry *entries, size_t count,
  const char *path, bool allow_fallback);

#endif /* SF2000_NUTTX_FRONTEND_H */
