/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_nuttx_frontend.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define SF2000_RGB565_RED_SHIFT 11u
#define SF2000_RGB565_GREEN_SHIFT 5u

static void put_pixel(struct sf2000_frontend_framebuffer *framebuffer,
                      size_t x, size_t y, uint16_t color)
{
  framebuffer->pixels[y * framebuffer->stride_pixels + x] = color;
}

static void fill_rect(struct sf2000_frontend_framebuffer *framebuffer,
                      size_t x, size_t y, size_t width, size_t height,
                      uint16_t color)
{
  size_t row;
  size_t column;

  for (row = y; row < y + height; row++)
    {
      uint16_t *destination = framebuffer->pixels +
        row * framebuffer->stride_pixels + x;

      /* Keep the hot path as a single pointer walk.  The previous version
       * called put_pixel for every pixel; that cost is particularly visible
       * on the first 320x240 explorer frame on a MIPS32r1 CPU.  Bounds are
       * still owned by the callers, as they were before this mechanical
       * rewrite, so the rendered image is unchanged. */
      for (column = x; column < x + width; column++)
        {
          destination[column - x] = color;
        }
    }
}

static void draw_glyph(struct sf2000_frontend_framebuffer *framebuffer,
                       size_t x, size_t y, const uint8_t glyph[7],
                       uint16_t foreground, uint16_t background)
{
  size_t row;
  size_t column;

  for (row = 0; row < 7; row++)
    {
      for (column = 0; column < 5; column++)
        {
          uint16_t color = (glyph[row] & (1u << (4u - column))) != 0 ?
            foreground : background;
          put_pixel(framebuffer, x + column, y + row, color);
        }
    }
}

struct sf2000_frontend_glyph
{
  char character;
  uint8_t rows[7];
};

static const struct sf2000_frontend_glyph sf2000_frontend_glyphs[] =
  {
    { ' ', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } },
    { '!', { 0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04 } },
    { '#', { 0x0a, 0x1f, 0x0a, 0x0a, 0x1f, 0x0a, 0x00 } },
    { '&', { 0x0c, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0d } },
    { '\'', { 0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00 } },
    { '(', { 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02 } },
    { ')', { 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08 } },
    { '+', { 0x00, 0x04, 0x04, 0x1f, 0x04, 0x04, 0x00 } },
    { ',', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x08 } },
    { '-', { 0x00, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00 } },
    { '.', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c } },
    { '/', { 0x01, 0x02, 0x04, 0x04, 0x08, 0x10, 0x10 } },
    { '0', { 0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e } },
    { '1', { 0x04, 0x0c, 0x14, 0x04, 0x04, 0x04, 0x1f } },
    { '2', { 0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f } },
    { '3', { 0x1e, 0x01, 0x01, 0x0e, 0x01, 0x01, 0x1e } },
    { '4', { 0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02 } },
    { '5', { 0x1f, 0x10, 0x10, 0x1e, 0x01, 0x01, 0x1e } },
    { '6', { 0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e } },
    { '7', { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } },
    { '8', { 0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e } },
    { '9', { 0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c } },
    { ':', { 0x00, 0x0c, 0x0c, 0x00, 0x0c, 0x0c, 0x00 } },
    { ';', { 0x00, 0x0c, 0x0c, 0x00, 0x0c, 0x08, 0x10 } },
    { '=', { 0x00, 0x1f, 0x00, 0x1f, 0x00, 0x00, 0x00 } },
    /* Right-pointing chevron used by the bootloader explorer as the
     * directory marker.  Bit 4 is the leftmost column (the renderer tests
     * 1u << (4 - column)), so the vertex on the right is bit 0x02 in the
     * middle row; the first version of this glyph had the vertex on the
     * left and rendered as '<'. */
    { '>', { 0x10, 0x08, 0x04, 0x02, 0x04, 0x08, 0x10 } },
    { '?', { 0x0e, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04 } },
    { '[', { 0x0e, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0e } },
    { ']', { 0x0e, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0e } },
    { '_', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1f } },
    { '@', { 0x0e, 0x11, 0x01, 0x0d, 0x15, 0x15, 0x0e } },
    { 'A', { 0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 } },
    { 'B', { 0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e } },
    { 'C', { 0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e } },
    { 'D', { 0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e } },
    { 'E', { 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f } },
    { 'F', { 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10 } },
    { 'G', { 0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f } },
    { 'H', { 0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 } },
    { 'I', { 0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1f } },
    { 'J', { 0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0c } },
    { 'K', { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 } },
    { 'L', { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f } },
    { 'M', { 0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11 } },
    { 'N', { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 } },
    { 'O', { 0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e } },
    { 'P', { 0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10 } },
    { 'Q', { 0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d } },
    { 'R', { 0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11 } },
    { 'S', { 0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e } },
    { 'T', { 0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } },
    { 'U', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e } },
    { 'V', { 0x11, 0x11, 0x11, 0x11, 0x0a, 0x0a, 0x04 } },
    { 'W', { 0x11, 0x11, 0x11, 0x15, 0x15, 0x1b, 0x11 } },
    { 'X', { 0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11 } },
    { 'Y', { 0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04 } },
    { 'Z', { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f } },
    { 'a', { 0x00, 0x00, 0x0e, 0x01, 0x0f, 0x11, 0x0f } },
    { 'b', { 0x10, 0x10, 0x1e, 0x11, 0x11, 0x11, 0x1e } },
    { 'c', { 0x00, 0x00, 0x0e, 0x11, 0x10, 0x11, 0x0e } },
    { 'd', { 0x01, 0x01, 0x0f, 0x11, 0x11, 0x11, 0x0f } },
    { 'e', { 0x00, 0x00, 0x0e, 0x11, 0x1f, 0x10, 0x0e } },
    { 'f', { 0x06, 0x09, 0x08, 0x1e, 0x08, 0x08, 0x08 } },
    { 'g', { 0x00, 0x00, 0x0f, 0x11, 0x11, 0x0f, 0x01 } },
    { 'h', { 0x10, 0x10, 0x1e, 0x11, 0x11, 0x11, 0x11 } },
    { 'i', { 0x04, 0x00, 0x0c, 0x04, 0x04, 0x04, 0x0e } },
    { 'j', { 0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0c } },
    { 'k', { 0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12 } },
    { 'l', { 0x0c, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e } },
    { 'm', { 0x00, 0x00, 0x1a, 0x15, 0x15, 0x15, 0x15 } },
    { 'n', { 0x00, 0x00, 0x1e, 0x11, 0x11, 0x11, 0x11 } },
    { 'o', { 0x00, 0x00, 0x0e, 0x11, 0x11, 0x11, 0x0e } },
    { 'p', { 0x00, 0x00, 0x1e, 0x11, 0x11, 0x1e, 0x10 } },
    { 'q', { 0x00, 0x00, 0x0f, 0x11, 0x11, 0x0f, 0x01 } },
    { 'r', { 0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10 } },
    { 's', { 0x00, 0x00, 0x0f, 0x10, 0x0e, 0x01, 0x1e } },
    { 't', { 0x08, 0x08, 0x1e, 0x08, 0x08, 0x09, 0x06 } },
    { 'u', { 0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0d } },
    { 'v', { 0x00, 0x00, 0x11, 0x11, 0x0a, 0x0a, 0x04 } },
    { 'w', { 0x00, 0x00, 0x11, 0x15, 0x15, 0x1b, 0x11 } },
    { 'x', { 0x00, 0x00, 0x11, 0x0a, 0x04, 0x0a, 0x11 } },
    { 'y', { 0x00, 0x00, 0x11, 0x11, 0x0f, 0x01, 0x0e } },
    { 'z', { 0x00, 0x00, 0x1f, 0x02, 0x04, 0x08, 0x1f } }
  };

static const uint8_t *sf2000_frontend_glyph(char character)
{
  size_t i;

  for (i = 0; i < sizeof(sf2000_frontend_glyphs) /
                    sizeof(sf2000_frontend_glyphs[0]); i++)
    {
      if (sf2000_frontend_glyphs[i].character == character)
        {
          return sf2000_frontend_glyphs[i].rows;
        }
    }
  return sf2000_frontend_glyphs[25u].rows;
}

uint16_t sf2000_frontend_rgb565(uint8_t red, uint8_t green, uint8_t blue)
{
  return (uint16_t)(((uint16_t)(red >> 3) << SF2000_RGB565_RED_SHIFT) |
                    ((uint16_t)(green >> 2) << SF2000_RGB565_GREEN_SHIFT) |
                    (uint16_t)(blue >> 3));
}

int sf2000_nuttx_frontend_init(struct sf2000_nuttx_frontend *frontend,
                               struct sf2000_frontend_framebuffer framebuffer,
                               sf2000_frontend_present_fn present,
                               void *present_context)
{
  if (frontend == NULL || framebuffer.pixels == NULL || present == NULL ||
      framebuffer.width == 0 || framebuffer.height == 0 ||
      framebuffer.stride_pixels < framebuffer.width)
    {
      return -1;
    }

  frontend->framebuffer = framebuffer;
  frontend->present = present;
  frontend->present_context = present_context;
  frontend->frame_number = 0;
  return 0;
}

void sf2000_nuttx_frontend_draw_test_pattern(
  struct sf2000_nuttx_frontend *frontend)
{
  static const uint8_t n_glyph[7] =
    { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 };
  static const uint8_t u_glyph[7] =
    { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04 };
  static const uint8_t t_glyph[7] =
    { 0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 };
  static const uint8_t x_glyph[7] =
    { 0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11 };
  struct sf2000_frontend_framebuffer *framebuffer;
  size_t bar_width;
  size_t bar;
  uint16_t colors[8];

  if (frontend == NULL || frontend->framebuffer.pixels == NULL)
    {
      return;
    }

  framebuffer = &frontend->framebuffer;
  colors[0] = sf2000_frontend_rgb565(255, 0, 0);
  colors[1] = sf2000_frontend_rgb565(255, 128, 0);
  colors[2] = sf2000_frontend_rgb565(255, 255, 0);
  colors[3] = sf2000_frontend_rgb565(0, 255, 0);
  colors[4] = sf2000_frontend_rgb565(0, 255, 255);
  colors[5] = sf2000_frontend_rgb565(0, 0, 255);
  colors[6] = sf2000_frontend_rgb565(128, 0, 255);
  colors[7] = sf2000_frontend_rgb565(255, 255, 255);

  bar_width = framebuffer->width / 8u;
  for (bar = 0; bar < 8; bar++)
    {
      size_t x = bar * bar_width;
      size_t width = bar == 7 ? framebuffer->width - x : bar_width;
      fill_rect(framebuffer, x, 0, width, framebuffer->height, colors[bar]);
    }

  if (framebuffer->width >= 31 && framebuffer->height >= 90)
    {
      size_t x = (framebuffer->width - 29u) / 2u;
      size_t y = (framebuffer->height - 7u) / 2u;
      uint16_t black = sf2000_frontend_rgb565(0, 0, 0);

      fill_rect(framebuffer, x - 1u, y - 1u, 29u, 9u, black);
      draw_glyph(framebuffer, x, y, n_glyph, colors[7], black);
      draw_glyph(framebuffer, x + 6u, y, u_glyph, colors[7], black);
      draw_glyph(framebuffer, x + 12u, y, t_glyph, colors[7], black);
      draw_glyph(framebuffer, x + 18u, y, t_glyph, colors[7], black);
      draw_glyph(framebuffer, x + 24u, y, x_glyph, colors[7], black);
    }
}

void sf2000_nuttx_frontend_clear(struct sf2000_nuttx_frontend *frontend,
                                 uint16_t color)
{
  if (frontend != NULL)
    {
      fill_rect(&frontend->framebuffer, 0u, 0u, frontend->framebuffer.width,
                frontend->framebuffer.height, color);
    }
}

void sf2000_nuttx_frontend_fill(struct sf2000_nuttx_frontend *frontend,
                                size_t x, size_t y, size_t width,
                                size_t height, uint16_t color)
{
  if (frontend != NULL)
    {
      fill_rect(&frontend->framebuffer, x, y, width, height, color);
    }
}

void sf2000_nuttx_frontend_fill_round(
  struct sf2000_nuttx_frontend *frontend, size_t x, size_t y, size_t width,
  size_t height, size_t radius, uint16_t color, uint16_t corner_color)
{
  struct sf2000_frontend_framebuffer *framebuffer;
  size_t row;

  if (frontend == NULL || width == 0u || height == 0u)
    {
      return;
    }
  if (radius > height / 2u)
    {
      radius = height / 2u;
    }
  if (radius > width / 2u)
    {
      radius = width / 2u;
    }
  framebuffer = &frontend->framebuffer;
  fill_rect(framebuffer, x, y, width, height, color);

  /* Re-paint the four corner steps with the background color so the card
   * reads as a rounded rectangle.  The caller supplies the color behind the
   * card (the screen background) because the framebuffer is not layered. */
  for (row = 0; row < radius; row++)
    {
      size_t corner = radius - 1u - row;

      fill_rect(framebuffer, x, y + row, corner, 1u, corner_color);
      fill_rect(framebuffer, x + width - corner, y + row, corner, 1u,
                corner_color);
      fill_rect(framebuffer, x, y + height - 1u - row, corner, 1u,
                corner_color);
      fill_rect(framebuffer, x + width - corner, y + height - 1u - row,
                corner, 1u, corner_color);
    }
}

void sf2000_nuttx_frontend_draw_text_scaled(
  struct sf2000_nuttx_frontend *frontend, size_t x, size_t y,
  const char *text, uint16_t foreground, uint16_t background,
  size_t max_width, unsigned int scale_num, unsigned int scale_den)
{
  size_t cursor = x;
  size_t glyph_step;

  if (frontend == NULL || text == NULL || scale_num == 0u ||
      scale_den == 0u)
    {
      return;
    }
  glyph_step = 6u * scale_num / scale_den;
  while (*text != '\0' && cursor + glyph_step <= max_width &&
         cursor + glyph_step <= frontend->framebuffer.width)
    {
      unsigned char character = (unsigned char)*text++;
      const uint8_t *glyph;
      size_t row;
      size_t column;

      if ((character & 0xc0u) == 0x80u)
        {
          continue;
        }
      if (character >= 0x80u)
        {
          character = '?';
        }
      glyph = sf2000_frontend_glyph((char)character);
      for (row = 0; row < 7u; row++)
        {
          /* Ceil-difference decomposition: each 5x7 glyph pixel becomes an
           * integer block sized ceil((i+1)*num/den) - ceil(i*num/den).  For
           * 1.5x (3/2) this yields uniform 2px stems with 1px gaps
           * (2,1,2,1,2) instead of the floor variant's ragged alternating
           * 1px/2px blocks, so the scaled glyphs read as clean 2px-wide
           * strokes.  At 1/1 and 4/2 every block is 1px and 2px
           * respectively, so the output is bit-identical to the original
           * put_pixel and 2x paths. */
          size_t y0 = y +
            (row * scale_num + scale_den - 1u) / scale_den;
          size_t y1 = y +
            ((row + 1u) * scale_num + scale_den - 1u) / scale_den;

          for (column = 0; column < 5u; column++)
            {
              size_t x0 = cursor +
                (column * scale_num + scale_den - 1u) / scale_den;
              size_t x1 = cursor +
                ((column + 1u) * scale_num + scale_den - 1u) / scale_den;
              uint16_t color = (glyph[row] & (1u << (4u - column))) != 0 ?
                foreground : background;

              if (x1 > x0 && y1 > y0)
                {
                  fill_rect(&frontend->framebuffer, x0, y0, x1 - x0,
                            y1 - y0, color);
                }
            }
        }
      cursor += glyph_step;
    }
}

void sf2000_nuttx_frontend_draw_text(
  struct sf2000_nuttx_frontend *frontend, size_t x, size_t y,
  const char *text, uint16_t foreground, uint16_t background,
  size_t max_width)
{
  sf2000_nuttx_frontend_draw_text_scaled(frontend, x, y, text, foreground,
                                         background, max_width, 1u, 1u);
}

int sf2000_nuttx_frontend_present(struct sf2000_nuttx_frontend *frontend)
{
  if (frontend == NULL || frontend->present == NULL)
    {
      return -1;
    }

  frontend->present(frontend->present_context,
                    frontend->framebuffer.pixels,
                    frontend->framebuffer.width,
                    frontend->framebuffer.height,
                    frontend->framebuffer.stride_pixels);
  frontend->frame_number++;
  return 0;
}

static struct sf2000_libretro_session *current_session;

static void session_log(enum retro_log_level level, const char *format, ...)
{
  char message[192];
  va_list ap;

  if (current_session == NULL || current_session->services.log == NULL)
    {
      return;
    }

  va_start(ap, format);
  (void)vsnprintf(message, sizeof(message), format, ap);
  va_end(ap);
  current_session->services.log(current_session->services.context, level,
                                message);
}

static bool session_environment(unsigned int command, void *data)
{
  struct sf2000_libretro_session *session = current_session;

  if (session == NULL)
    {
      return false;
    }

  switch (command)
    {
      case RETRO_ENVIRONMENT_GET_CAN_DUPE:
        if (data != NULL)
          {
            *(bool *)data = true;
            return true;
          }
        break;

      case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
        if (data != NULL && *(const enum retro_pixel_format *)data <=
            RETRO_PIXEL_FORMAT_RGB565)
          {
            session->pixel_format = *(const enum retro_pixel_format *)data;
            return true;
          }
        break;

      case RETRO_ENVIRONMENT_SET_VARIABLES:
        session->variables = (const struct retro_variable *)data;
        session->variable_update = true;
        return true;

      case RETRO_ENVIRONMENT_GET_VARIABLE:
        if (data != NULL)
          {
            struct retro_variable *requested = data;
            const struct retro_variable *variable = session->variables;

            requested->value = NULL;
            while (variable != NULL && variable->key != NULL)
              {
                if (requested->key != NULL &&
                    strcmp(requested->key, variable->key) == 0)
                  {
                    requested->value = variable->value;
                    return true;
                  }
                variable++;
              }
            return true;
          }
        break;

      case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
        if (data != NULL)
          {
            *(bool *)data = session->variable_update;
            session->variable_update = false;
            return true;
          }
        break;

      case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
        if (data != NULL)
          {
            *(const char **)data = session->services.system_directory != NULL ?
              session->services.system_directory : "";
            return true;
          }
        break;

      case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
        if (data != NULL)
          {
            *(const char **)data = session->services.save_directory != NULL ?
              session->services.save_directory : "";
            return true;
          }
        break;

      case RETRO_ENVIRONMENT_SET_GEOMETRY:
        if (data != NULL)
          {
            const struct retro_game_geometry *geometry = data;

            session->av_info.geometry = *geometry;
            return true;
          }
        break;

      case RETRO_ENVIRONMENT_GET_TARGET_SAMPLE_RATE:
        if (data != NULL)
          {
            double rate = session->av_info.timing.sample_rate;

            *(double *)data = rate > 0.0 ? rate : 32000.0;
            return true;
          }
        break;

      case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
        if (data != NULL)
          {
            *(unsigned int *)data = 0;
            return true;
          }
        break;

      case RETRO_ENVIRONMENT_SET_CORE_OPTIONS:
      case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL:
        return true;

      case RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER:
        /* The first NuttX backend owns one immutable output framebuffer. */
        return false;

      case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
        if (data != NULL)
          {
            ((struct retro_log_callback *)data)->log = session_log;
            return true;
          }
        break;

      default:
        break;
    }

  return false;
}

static void session_input_poll(void)
{
  /* The callback has no session argument in the libretro ABI.  Input state
   * remains available through current_session until retro_run returns. */
  if (current_session != NULL &&
      current_session->services.input_poll != NULL)
    {
      current_session->services.input_poll(
        current_session->services.context);
    }
}

static int16_t session_input_state(unsigned int port, unsigned int device,
                                   unsigned int index, unsigned int id)
{
  if (current_session == NULL || current_session->services.input == NULL)
    {
      return 0;
    }

  return current_session->services.input(current_session->services.context,
                                          port, device, index, id);
}

static uint16_t session_rgb565_from_1555(uint16_t pixel)
{
  uint16_t red = (uint16_t)((pixel >> 10) & 0x1fu);
  uint16_t green = (uint16_t)((pixel >> 5) & 0x1fu);
  uint16_t blue = (uint16_t)(pixel & 0x1fu);

  return (uint16_t)((red << 11) | (green << 6) | (blue << 1));
}

static uint16_t session_read_pixel(const uint8_t *source,
                                   enum retro_pixel_format format)
{
  uint32_t pixel;

  if (format == RETRO_PIXEL_FORMAT_RGB565)
    {
      uint16_t value;

      memcpy(&value, source, sizeof(value));
      return value;
    }

  memcpy(&pixel, source, sizeof(pixel));
  if (format == RETRO_PIXEL_FORMAT_0RGB1555)
    {
      return session_rgb565_from_1555((uint16_t)pixel);
    }

  return sf2000_frontend_rgb565((uint8_t)(pixel >> 16),
                                (uint8_t)(pixel >> 8),
                                (uint8_t)pixel);
}

static void session_video(const void *data, unsigned int width,
                          unsigned int height, size_t pitch)
{
  struct sf2000_libretro_session *session = current_session;
  struct sf2000_frontend_framebuffer *framebuffer;
  size_t bytes_per_pixel;
  size_t y;

  if (session == NULL || !session->game_loaded || session->output == NULL ||
      data == NULL || data == RETRO_HW_FRAME_BUFFER_VALID || width == 0 ||
      height == 0)
    {
      return;
    }

  framebuffer = &session->output->framebuffer;
  bytes_per_pixel = session->pixel_format == RETRO_PIXEL_FORMAT_RGB565 ? 2u : 4u;
  if (pitch < (size_t)width * bytes_per_pixel ||
      framebuffer->pixels == NULL || framebuffer->width == 0 ||
      framebuffer->height == 0 || framebuffer->stride_pixels <
      framebuffer->width)
    {
      session_log(RETRO_LOG_ERROR, "libretro: invalid video callback %ux%u pitch=%u",
                  width, height, (unsigned int)pitch);
      return;
    }

  for (y = 0; y < framebuffer->height; y++)
    {
      size_t source_y = (y * height) / framebuffer->height;
      const uint8_t *row = (const uint8_t *)data + source_y * pitch;
      size_t x;

      for (x = 0; x < framebuffer->width; x++)
        {
          size_t source_x = (x * width) / framebuffer->width;
          const uint8_t *source = row + source_x * bytes_per_pixel;

          framebuffer->pixels[y * framebuffer->stride_pixels + x] =
            session_read_pixel(source, session->pixel_format);
        }
    }

  if (session->output->present != NULL)
    {
      (void)sf2000_nuttx_frontend_present(session->output);
    }
  else if (session->services.video != NULL)
    {
      session->services.video(session->services.context,
                              framebuffer->pixels, framebuffer->width,
                              framebuffer->height, framebuffer->stride_pixels);
    }
}

static void session_audio_push(const int16_t *samples, size_t frames)
{
  struct sf2000_libretro_session *session = current_session;
  size_t i;

  if (session == NULL || samples == NULL)
    {
      return;
    }

  for (i = 0; i < frames; i++)
    {
      if (session->audio_frames == SF2000_FRONTEND_AUDIO_FRAMES)
        {
          session->audio_tail = (session->audio_tail + 1u) %
            SF2000_FRONTEND_AUDIO_FRAMES;
          session->audio_frames--;
          session->audio_overruns++;
        }

      session->audio_buffer[session->audio_head * 2u] = samples[i * 2u];
      session->audio_buffer[session->audio_head * 2u + 1u] = samples[i * 2u + 1u];
      session->audio_head = (session->audio_head + 1u) %
        SF2000_FRONTEND_AUDIO_FRAMES;
      session->audio_frames++;
    }
}

static void session_audio_sample(int16_t left, int16_t right)
{
  const int16_t samples[2] = { left, right };

  session_audio_push(samples, 1u);
}

static size_t session_audio_batch(const int16_t *samples, size_t frames)
{
  session_audio_push(samples, frames);
  return frames;
}

static void session_audio_flush(struct sf2000_libretro_session *session)
{
  while (session->audio_frames != 0)
    {
      size_t contiguous = SF2000_FRONTEND_AUDIO_FRAMES - session->audio_tail;
      size_t accepted;

      if (contiguous > session->audio_frames)
        {
          contiguous = session->audio_frames;
        }

      if (session->services.audio == NULL)
        {
          accepted = contiguous;
        }
      else
        {
          accepted = session->services.audio(
            session->services.context,
            &session->audio_buffer[session->audio_tail * 2u], contiguous);
          if (accepted > contiguous)
            {
              accepted = contiguous;
            }
        }

      if (accepted == 0)
        {
          break;
        }
      session->audio_tail = (session->audio_tail + (uint32_t)accepted) %
        SF2000_FRONTEND_AUDIO_FRAMES;
      session->audio_frames -= (uint32_t)accepted;
    }
}

static bool session_core_is_valid(struct sf2000_libretro_core core)
{
  return core.set_environment != NULL && core.set_video_refresh != NULL &&
    core.set_audio_sample != NULL && core.set_audio_sample_batch != NULL &&
    core.set_input_poll != NULL && core.set_input_state != NULL &&
    core.init != NULL && core.deinit != NULL && core.get_system_av_info != NULL &&
    core.load_game != NULL && core.unload_game != NULL && core.run != NULL;
}

int sf2000_libretro_session_init(
  struct sf2000_libretro_session *session,
  struct sf2000_nuttx_frontend *output,
  struct sf2000_libretro_core core,
  struct sf2000_frontend_services services)
{
  if (session == NULL || output == NULL || !session_core_is_valid(core))
    {
      return -1;
    }

  memset(session, 0, sizeof(*session));
  session->output = output;
  session->services = services;
  session->core = core;
  session->pixel_format = RETRO_PIXEL_FORMAT_RGB565;
  current_session = session;

  core.set_environment(session_environment);
  core.set_video_refresh(session_video);
  core.set_audio_sample(session_audio_sample);
  core.set_audio_sample_batch(session_audio_batch);
  core.set_input_poll(session_input_poll);
  core.set_input_state(session_input_state);
  core.init();
  session->core_initialized = true;
  core.get_system_av_info(&session->av_info);
  if (core.api_version != NULL && core.api_version() < RETRO_API_VERSION)
    {
      session_log(RETRO_LOG_ERROR, "libretro: unsupported API version");
      sf2000_libretro_session_unload(session);
      return -1;
    }
  return 0;
}

int sf2000_libretro_session_load(
  struct sf2000_libretro_session *session,
  const struct retro_game_info *game)
{
  if (session == NULL || !session->core_initialized ||
      session->game_loaded || game == NULL)
    {
      return -1;
    }

  if (!session->core.load_game(game))
    {
      return -1;
    }
  session->game_loaded = true;
  return 0;
}

int sf2000_libretro_session_run(struct sf2000_libretro_session *session)
{
  if (session == NULL || !session->game_loaded)
    {
      return -1;
    }
  if (session->paused)
    {
      return 0;
    }

  current_session = session;
  session->core.run();
  session_audio_flush(session);
  session->frame_count++;
  return 0;
}

int sf2000_libretro_session_reset(struct sf2000_libretro_session *session)
{
  if (session == NULL || !session->game_loaded || session->core.reset == NULL)
    {
      return -1;
    }

  session->core.reset();
  return 0;
}

void sf2000_libretro_session_pause(struct sf2000_libretro_session *session,
                                   bool paused)
{
  if (session != NULL)
    {
      session->paused = paused;
    }
}

void sf2000_libretro_session_unload(struct sf2000_libretro_session *session)
{
  if (session == NULL)
    {
      return;
    }

  current_session = session;
  if (session->game_loaded)
    {
      session->core.unload_game();
      session->game_loaded = false;
    }
  if (session->core_initialized)
    {
      session->core.deinit();
      session->core_initialized = false;
    }
  session->audio_head = 0;
  session->audio_tail = 0;
  session->audio_frames = 0;
  if (current_session == session)
    {
      current_session = NULL;
    }
}

size_t sf2000_libretro_session_serialize_size(
  const struct sf2000_libretro_session *session)
{
  if (session == NULL || !session->game_loaded ||
      session->core.serialize_size == NULL)
    {
      return 0;
    }
  return session->core.serialize_size();
}

int sf2000_libretro_session_save_state(
  struct sf2000_libretro_session *session, void *data, size_t size)
{
  size_t required;

  if (session == NULL || data == NULL || session->core.serialize == NULL)
    {
      return -1;
    }
  required = sf2000_libretro_session_serialize_size(session);
  return required != 0 && size >= required && session->core.serialize(data, required)
    ? 0 : -1;
}

int sf2000_libretro_session_load_state(
  struct sf2000_libretro_session *session, const void *data, size_t size)
{
  size_t required;

  if (session == NULL || data == NULL || session->core.unserialize == NULL)
    {
      return -1;
    }
  required = sf2000_libretro_session_serialize_size(session);
  return required != 0 && size >= required && session->core.unserialize(data, required)
    ? 0 : -1;
}

uint64_t sf2000_libretro_session_frame_count(
  const struct sf2000_libretro_session *session)
{
  return session != NULL ? session->frame_count : 0;
}

uint32_t sf2000_libretro_session_audio_overruns(
  const struct sf2000_libretro_session *session)
{
  return session != NULL ? session->audio_overruns : 0;
}

static char frontend_ascii_lower(char value)
{
  return value >= 'A' && value <= 'Z' ? (char)(value + ('a' - 'A')) : value;
}

static bool frontend_extension_matches(const char *extension,
                                       const char *valid_extensions)
{
  const char *cursor = valid_extensions;

  if (extension == NULL || *extension == '\0' || valid_extensions == NULL)
    {
      return false;
    }

  while (*cursor != '\0')
    {
      const char *start;
      const char *end;
      size_t length;
      size_t i;

      while (*cursor == '|' || *cursor == ',' || *cursor == ';' ||
             *cursor == ' ')
        {
          cursor++;
        }
      start = cursor;
      while (*cursor != '\0' && *cursor != '|' && *cursor != ',' &&
             *cursor != ';' && *cursor != ' ')
        {
          cursor++;
        }
      end = cursor;
      length = (size_t)(end - start);
      if (length == strlen(extension))
        {
          for (i = 0; i < length; i++)
            {
              if (frontend_ascii_lower(start[i]) !=
                  frontend_ascii_lower(extension[i]))
                {
                  break;
                }
            }
          if (i == length)
            {
              return true;
            }
        }
    }

  return false;
}

const struct sf2000_libretro_core_entry *sf2000_libretro_select_core(
  const struct sf2000_libretro_core_entry *entries, size_t count,
  const char *path, bool allow_fallback)
{
  const char *last_dot = NULL;
  const char *cursor;
  size_t i;

  if (entries == NULL || count == 0)
    {
      return NULL;
    }

  if (path != NULL)
    {
      for (cursor = path; *cursor != '\0'; cursor++)
        {
          if (*cursor == '.')
            {
              last_dot = cursor;
            }
        }
    }

  if (last_dot != NULL && last_dot[1] != '\0')
    {
      const char *extension = last_dot + 1;

      for (i = 0; i < count; i++)
        {
          if (frontend_extension_matches(extension,
                                         entries[i].valid_extensions))
            {
              return &entries[i];
            }
        }
    }

  return allow_fallback ? &entries[0] : NULL;
}
