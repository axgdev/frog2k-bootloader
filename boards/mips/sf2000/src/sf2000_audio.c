/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_audio.h"

#include <nuttx/arch.h>
#include <stdint.h>
#include <string.h>

#include <arch/chip/chip.h>

#define SF2000_AUDIO_RATE              32000u
#define SF2000_AUDIO_GUARD_BYTES       64u
#define SF2000_AUDIO_DMA_MONO_S16      0x09100000u
#define SF2000_AUDIO_DMA_STEREO_S16    0x0b110000u
#define SF2000_AUDIO_DMA_CONFIG_MASK   0x0f330000u
#define SF2000_AUDIO_DAC_DEFAULT       0x4200039eu
#define SF2000_AUDIO_I2S_CONFIG_BASE   0x0000ff01u
#define SF2000_AUDIO_I2S_UNDERRUN_FADE (1u << 6)
#define SF2000_AUDIO_VOLUME            0xcbu
#define SF2000_AUDIO_DMA_ENABLE        (1u << 27)

static void sf2000_audio_amp(struct sf2000_audio *audio, int enabled)
{
  uint32_t value;

  if (audio->gb300)
    {
      /* GB300 uses active-low L15 and keeps SF2000 R07 deasserted. */
      SF2000_REG8(SF2000_PINMUX_L_BASE + 15u) = 0;
      value = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_DIRECTION);
      SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_DIRECTION) =
        value | (1u << 15);
      value = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_OUTPUT);
      SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_OUTPUT) = enabled ?
        value & ~(1u << 15) : value | (1u << 15);
      SF2000_REG8(SF2000_PINMUX_R_BASE + 7u) = 0;
      value = SF2000_REG32(SF2000_GPIO_R_BASE + SF2000_GPIO_OUTPUT);
      SF2000_REG32(SF2000_GPIO_R_BASE + SF2000_GPIO_OUTPUT) =
        value | (1u << 7);
    }
  else
    {
      /* SF2000 uses active-low R07. */
      SF2000_REG8(SF2000_PINMUX_R_BASE + 7u) = 0;
      value = SF2000_REG32(SF2000_GPIO_R_BASE + SF2000_GPIO_DIRECTION);
      SF2000_REG32(SF2000_GPIO_R_BASE + SF2000_GPIO_DIRECTION) =
        value | (1u << 7);
      value = SF2000_REG32(SF2000_GPIO_R_BASE + SF2000_GPIO_OUTPUT);
      SF2000_REG32(SF2000_GPIO_R_BASE + SF2000_GPIO_OUTPUT) = enabled ?
        value & ~(1u << 7) : value | (1u << 7);
    }
}

static void sf2000_audio_configure(struct sf2000_audio *audio)
{
  uint32_t value;
  uint32_t format = audio->gb300 ? SF2000_AUDIO_DMA_STEREO_S16 :
                                   SF2000_AUDIO_DMA_MONO_S16;

  /* Reset the audio PLL at the ownership edge.  This matters after a Linux
   * or stock-firmware handoff, where SND0 can retain a running clock. */
  value = SF2000_REG32(SF2000_AUDIO_SYS_APLL_RESET);
  SF2000_REG32(SF2000_AUDIO_SYS_APLL_RESET) = value | (1u << 5);
  up_mdelay(1);
  SF2000_REG32(SF2000_AUDIO_SYS_APLL_RESET) = value & ~(1u << 5);
  SF2000_REG32(SF2000_AUDIO_SYS_PLL) = 0x0c000120u;
  SF2000_REG32(SF2000_AUDIO_SYS_GATE) |= 1u << 14;

  value = SF2000_REG32(SF2000_AUDIO_DAC_BASE);
  value &= ~(1u << 10);
  value |= (1u << 9) | (1u << 8);
  value &= ~((1u << 14) | (1u << 15) | (1u << 22) | (1u << 17) |
             (1u << 20) | (0xfu << 24) | (7u << 28));
  value |= (1u << 23) | (1u << 18) | (1u << 25) | (1u << 30);
  value &= ~((1u << 23) | (1u << 18));
  SF2000_REG32(SF2000_AUDIO_DAC_BASE) = value;

  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_DMA_BASE) =
    (uint32_t)((uintptr_t)audio->buffer & 0x1fffffffu);
  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_DMA_SIZE) = format;
  SF2000_REG16(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_DMA_SIZE) =
    SF2000_AUDIO_BUFFER_BYTES / 16u;
  SF2000_REG16(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_PERIOD) = 1024u;
  SF2000_REG16(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_DMA_POS) = 0;
  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_I2S_CTL) =
    SF2000_AUDIO_I2S_CONFIG_BASE |
    (audio->gb300 ? 0u : SF2000_AUDIO_I2S_UNDERRUN_FADE);
  SF2000_REG8(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_FADE + 2u) =
    SF2000_AUDIO_VOLUME;
  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_CTL04) =
    (1u << 0) | (1u << 8);
  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_CTL08) |= 1u;
  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_CTL0C) |= 1u;
  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_CTL50) |=
    1u << 29;
  sf2000_audio_amp(audio, 1);
  audio->configured = 1;
}

static uint32_t sf2000_audio_consumer(const struct sf2000_audio *audio)
{
  uint32_t position = SF2000_REG32(
    SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_DMA_POS);
  uint32_t offset = ((position >> 16) & 0xffffu) * 16u;

  return offset % SF2000_AUDIO_BUFFER_BYTES;
}

static void sf2000_audio_copy_wrapped(uint8_t *destination, size_t offset,
                                      const void *source, size_t bytes)
{
  size_t first = SF2000_AUDIO_BUFFER_BYTES - offset;

  if (first > bytes)
    {
      first = bytes;
    }
  memcpy(destination + offset, source, first);
  if (first != bytes)
    {
      memcpy(destination, (const uint8_t *)source + first, bytes - first);
    }
}

void sf2000_audio_initialize(struct sf2000_audio *audio, int gb300)
{
  if (audio == NULL)
    {
      return;
    }
  memset(audio, 0, sizeof(*audio));
  audio->gb300 = gb300 != 0;
  sf2000_audio_amp(audio, 0);
}

size_t sf2000_audio_write(struct sf2000_audio *audio,
                           const int16_t *samples, size_t frames)
{
  uint32_t consumer;
  uint32_t used;
  uint32_t available;
  size_t frame_bytes;
  size_t accepted;
  size_t i;
  uint8_t *destination;

  if (audio == NULL || samples == NULL || frames == 0)
    {
      return 0;
    }
  if (!audio->configured)
    {
      sf2000_audio_configure(audio);
    }

  frame_bytes = audio->gb300 ? 4u : 2u;
  consumer = sf2000_audio_consumer(audio);
  if (audio->write_offset >= consumer)
    {
      used = audio->write_offset - consumer;
    }
  else
    {
      used = SF2000_AUDIO_BUFFER_BYTES - consumer + audio->write_offset;
    }
  if (used >= SF2000_AUDIO_BUFFER_BYTES - SF2000_AUDIO_GUARD_BYTES)
    {
      available = 0;
    }
  else
    {
      available = SF2000_AUDIO_BUFFER_BYTES - SF2000_AUDIO_GUARD_BYTES -
                  used;
    }
  accepted = available / frame_bytes;
  if (accepted > frames)
    {
      accepted = frames;
    }
  destination = (uint8_t *)SF2000_KSEG1((uintptr_t)audio->buffer);
  for (i = 0; i < accepted; i++)
    {
      size_t offset = audio->write_offset;

      if (audio->gb300)
        {
          sf2000_audio_copy_wrapped(destination, offset, samples + i * 2u,
                                    4u);
        }
      else
        {
          int32_t mixed = (int32_t)samples[i * 2u] + samples[i * 2u + 1u];
          int16_t mono = (int16_t)(mixed / 2);

          sf2000_audio_copy_wrapped(destination, offset, &mono,
                                    sizeof(mono));
        }
      audio->write_offset = (offset + frame_bytes) %
                            SF2000_AUDIO_BUFFER_BYTES;
    }

  if (accepted != 0)
    {
      SF2000_REG16(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_DMA_POS) =
        (uint16_t)(audio->write_offset / 16u);
      SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_CTL04) |=
        1u << 16;
    }
  return accepted;
}

void sf2000_audio_stop(struct sf2000_audio *audio)
{
  if (audio == NULL || !audio->configured)
    {
      return;
    }
  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_CTL50) &=
    ~(1u << 29);
  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_CTL04) &=
    ~(1u << 16);
  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_CTL08) &= ~1u;
  SF2000_REG32(SF2000_AUDIO_I2S_BASE + SF2000_AUDIO_SND_CTL0C) &= ~1u;
  sf2000_audio_amp(audio, 0);
  audio->configured = 0;
}
