/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_nuttx_frontend.h"

/* The archive is built with its public libretro entry points prefixed at the
 * archive boundary.  Keeping this adapter small means a core never needs to
 * include NuttX or SF2000 headers.  The default is ProSystem for compatibility
 * with the first real-core image; the Makefile can select any archive whose
 * public prefix follows the same convention. */
#ifndef SF2000_CORE_PREFIX
#define SF2000_CORE_PREFIX prosystem
#endif

#define SF2000_CORE_JOIN(a, b) a##b
#define SF2000_CORE_SYMBOL_(prefix, name) SF2000_CORE_JOIN(prefix, _##name)
#define SF2000_CORE_SYMBOL(name) \
  SF2000_CORE_SYMBOL_(SF2000_CORE_PREFIX, name)

extern void SF2000_CORE_SYMBOL(retro_set_environment)(retro_environment_t callback);
extern void SF2000_CORE_SYMBOL(retro_set_video_refresh)(retro_video_refresh_t callback);
extern void SF2000_CORE_SYMBOL(retro_set_audio_sample)(retro_audio_sample_t callback);
extern void SF2000_CORE_SYMBOL(retro_set_audio_sample_batch)(retro_audio_sample_batch_t callback);
extern void SF2000_CORE_SYMBOL(retro_set_input_poll)(retro_input_poll_t callback);
extern void SF2000_CORE_SYMBOL(retro_set_input_state)(retro_input_state_t callback);
extern void SF2000_CORE_SYMBOL(retro_init)(void);
extern void SF2000_CORE_SYMBOL(retro_deinit)(void);
extern unsigned int SF2000_CORE_SYMBOL(retro_api_version)(void);
extern void SF2000_CORE_SYMBOL(retro_get_system_info)(struct retro_system_info *info);
extern void SF2000_CORE_SYMBOL(retro_get_system_av_info)(struct retro_system_av_info *info);
extern bool SF2000_CORE_SYMBOL(retro_load_game)(const struct retro_game_info *game);
extern void SF2000_CORE_SYMBOL(retro_unload_game)(void);
extern void SF2000_CORE_SYMBOL(retro_run)(void);
extern void SF2000_CORE_SYMBOL(retro_reset)(void);
extern unsigned int SF2000_CORE_SYMBOL(retro_get_region)(void);
extern size_t SF2000_CORE_SYMBOL(retro_serialize_size)(void);
extern bool SF2000_CORE_SYMBOL(retro_serialize)(void *data, size_t size);
extern bool SF2000_CORE_SYMBOL(retro_unserialize)(const void *data, size_t size);
extern void *SF2000_CORE_SYMBOL(retro_get_memory_data)(unsigned int id);
extern size_t SF2000_CORE_SYMBOL(retro_get_memory_size)(unsigned int id);

struct sf2000_libretro_core sf2000_frontend_linked_core(void)
{
  struct sf2000_libretro_core core =
    {
      SF2000_CORE_SYMBOL(retro_set_environment),
      SF2000_CORE_SYMBOL(retro_set_video_refresh),
      SF2000_CORE_SYMBOL(retro_set_audio_sample),
      SF2000_CORE_SYMBOL(retro_set_audio_sample_batch),
      SF2000_CORE_SYMBOL(retro_set_input_poll),
      SF2000_CORE_SYMBOL(retro_set_input_state),
      SF2000_CORE_SYMBOL(retro_init),
      SF2000_CORE_SYMBOL(retro_deinit),
      SF2000_CORE_SYMBOL(retro_api_version),
      SF2000_CORE_SYMBOL(retro_get_system_info),
      SF2000_CORE_SYMBOL(retro_get_system_av_info),
      SF2000_CORE_SYMBOL(retro_load_game),
      SF2000_CORE_SYMBOL(retro_unload_game),
      SF2000_CORE_SYMBOL(retro_run),
      SF2000_CORE_SYMBOL(retro_reset),
      SF2000_CORE_SYMBOL(retro_get_region),
      SF2000_CORE_SYMBOL(retro_serialize_size),
      SF2000_CORE_SYMBOL(retro_serialize),
      SF2000_CORE_SYMBOL(retro_unserialize),
      SF2000_CORE_SYMBOL(retro_get_memory_data),
      SF2000_CORE_SYMBOL(retro_get_memory_size)
    };

  return core;
}
