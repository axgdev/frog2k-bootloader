/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_AUDIO_H
#define __BOARDS_MIPS_SF2000_SRC_AUDIO_H

#include <stddef.h>
#include <stdint.h>

#define SF2000_AUDIO_BUFFER_BYTES 32768u

struct sf2000_audio
{
  uint8_t gb300;
  uint8_t configured;
  uint16_t reserved;
  uint32_t write_offset;
  uint32_t underruns;
  uint8_t buffer[SF2000_AUDIO_BUFFER_BYTES] __attribute__((aligned(16)));
};

void sf2000_audio_initialize(struct sf2000_audio *audio, int gb300);
size_t sf2000_audio_write(struct sf2000_audio *audio,
                           const int16_t *samples, size_t frames);
void sf2000_audio_stop(struct sf2000_audio *audio);

#endif
