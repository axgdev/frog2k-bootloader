/* SPDX-License-Identifier: Apache-2.0 */

#include <assert.h>
#include <stddef.h>
#include <stdint.h>

#include "sf2000_nuttx_frontend.h"

struct present_state
{
  unsigned calls;
  size_t width;
  size_t height;
  size_t stride;
  const uint16_t *pixels;
};

static void record_present(void *context, const uint16_t *pixels,
                           size_t width, size_t height, size_t stride)
{
  struct present_state *state = context;

  state->calls++;
  state->pixels = pixels;
  state->width = width;
  state->height = height;
  state->stride = stride;
}

int main(void)
{
  uint16_t pixels[16 * 8];
  struct sf2000_nuttx_frontend frontend;
  struct present_state state = { 0 };
  struct sf2000_frontend_framebuffer framebuffer =
    { pixels, 16, 8, 16 };

  assert(sf2000_frontend_rgb565(255, 0, 0) == 0xf800);
  assert(sf2000_frontend_rgb565(0, 255, 0) == 0x07e0);
  assert(sf2000_frontend_rgb565(0, 0, 255) == 0x001f);
  assert(sf2000_nuttx_frontend_init(&frontend, framebuffer,
                                    record_present, &state) == 0);

  for (size_t i = 0; i < sizeof(pixels) / sizeof(pixels[0]); i++)
    {
      pixels[i] = 0;
    }

  sf2000_nuttx_frontend_draw_test_pattern(&frontend);
  assert(pixels[0] == sf2000_frontend_rgb565(255, 0, 0));
  assert(pixels[15] == sf2000_frontend_rgb565(255, 255, 255));
  assert(sf2000_nuttx_frontend_present(&frontend) == 0);
  assert(state.calls == 1);
  assert(state.width == 16 && state.height == 8 && state.stride == 16);
  assert(frontend.frame_number == 1);
  assert(state.pixels == pixels);
  return 0;
}
