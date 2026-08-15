/* SPDX-License-Identifier: MIT */

#ifndef SF2000_NUTTX_LIBRETRO_MIN_H
#define SF2000_NUTTX_LIBRETRO_MIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RETRO_API_VERSION 1u
#define RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY 9u
#define RETRO_ENVIRONMENT_SET_PIXEL_FORMAT 10u
#define RETRO_ENVIRONMENT_GET_CAN_DUPE 3u
#define RETRO_ENVIRONMENT_GET_VARIABLE 15u
#define RETRO_ENVIRONMENT_SET_VARIABLES 16u
#define RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE 17u
#define RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY 31u
#define RETRO_ENVIRONMENT_SET_GEOMETRY 37u
#define RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER (40u | 0x10000u)
#define RETRO_ENVIRONMENT_GET_LOG_INTERFACE 27u
#define RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION 52u
#define RETRO_ENVIRONMENT_SET_CORE_OPTIONS 53u
#define RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL 54u
#define RETRO_ENVIRONMENT_GET_TARGET_SAMPLE_RATE (81u | 0x10000u)

#define RETRO_DEVICE_JOYPAD 1u
#define RETRO_DEVICE_ID_JOYPAD_B 0u
#define RETRO_DEVICE_ID_JOYPAD_Y 1u
#define RETRO_DEVICE_ID_JOYPAD_SELECT 2u
#define RETRO_DEVICE_ID_JOYPAD_START 3u
#define RETRO_DEVICE_ID_JOYPAD_UP 4u
#define RETRO_DEVICE_ID_JOYPAD_DOWN 5u
#define RETRO_DEVICE_ID_JOYPAD_LEFT 6u
#define RETRO_DEVICE_ID_JOYPAD_RIGHT 7u
#define RETRO_DEVICE_ID_JOYPAD_A 8u
#define RETRO_DEVICE_ID_JOYPAD_X 9u
#define RETRO_DEVICE_ID_JOYPAD_L 10u
#define RETRO_DEVICE_ID_JOYPAD_R 11u

enum retro_pixel_format
  {
    RETRO_PIXEL_FORMAT_0RGB1555 = 0,
    RETRO_PIXEL_FORMAT_XRGB8888 = 1,
    RETRO_PIXEL_FORMAT_RGB565 = 2
  };

enum retro_log_level
  {
    RETRO_LOG_DEBUG,
    RETRO_LOG_INFO,
    RETRO_LOG_WARN,
    RETRO_LOG_ERROR,
    RETRO_LOG_DUMMY = INT32_MAX
  };

struct retro_game_geometry
  {
    unsigned int base_width;
    unsigned int base_height;
    unsigned int max_width;
    unsigned int max_height;
    float aspect_ratio;
  };

struct retro_system_timing
  {
    double fps;
    double sample_rate;
  };

struct retro_system_av_info
  {
    struct retro_game_geometry geometry;
    struct retro_system_timing timing;
  };

struct retro_system_info
  {
    const char *library_name;
    const char *library_version;
    const char *valid_extensions;
    bool need_fullpath;
    bool block_extract;
  };

struct retro_game_info
  {
    const char *path;
    const void *data;
    size_t size;
    const char *meta;
  };

struct retro_variable
  {
    const char *key;
    const char *value;
  };

struct retro_log_callback;
typedef void (*retro_log_printf_t)(enum retro_log_level level,
                                   const char *format, ...);

struct retro_log_callback
  {
    retro_log_printf_t log;
  };

typedef bool (*retro_environment_t)(unsigned int command, void *data);
typedef void (*retro_video_refresh_t)(const void *data, unsigned int width,
                                      unsigned int height, size_t pitch);
typedef void (*retro_audio_sample_t)(int16_t left, int16_t right);
typedef size_t (*retro_audio_sample_batch_t)(const int16_t *data,
                                              size_t frames);
typedef void (*retro_input_poll_t)(void);
typedef int16_t (*retro_input_state_t)(unsigned int port,
                                       unsigned int device,
                                       unsigned int index,
                                       unsigned int id);

#define RETRO_HW_FRAME_BUFFER_VALID ((void *)(intptr_t)-1)

/* The table is filled by a statically linked core adapter.  Optional entries
 * may be NULL; the session checks them before using them. */
struct sf2000_libretro_core
  {
    void (*set_environment)(retro_environment_t callback);
    void (*set_video_refresh)(retro_video_refresh_t callback);
    void (*set_audio_sample)(retro_audio_sample_t callback);
    void (*set_audio_sample_batch)(retro_audio_sample_batch_t callback);
    void (*set_input_poll)(retro_input_poll_t callback);
    void (*set_input_state)(retro_input_state_t callback);
    void (*init)(void);
    void (*deinit)(void);
    unsigned int (*api_version)(void);
    void (*get_system_info)(struct retro_system_info *info);
    void (*get_system_av_info)(struct retro_system_av_info *info);
    bool (*load_game)(const struct retro_game_info *game);
    void (*unload_game)(void);
    void (*run)(void);
    void (*reset)(void);
    unsigned int (*get_region)(void);
    size_t (*serialize_size)(void);
    bool (*serialize)(void *data, size_t size);
    bool (*unserialize)(const void *data, size_t size);
    void *(*get_memory_data)(unsigned int id);
    size_t (*get_memory_size)(unsigned int id);
  };

#endif /* SF2000_NUTTX_LIBRETRO_MIN_H */
