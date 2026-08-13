/* SPDX-License-Identifier: Apache-2.0 */

#include <nuttx/config.h>
#include <nuttx/arch.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arch/board/board.h>
#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

#include "sf2000_nuttx_frontend.h"
#include "sf2000_board.h"
#include "sf2000_audio.h"
#include "sf2000_input.h"
#include "sf2000_bootloader.h"
#include "sf2000_storage.h"
#include "sf2000_watchdog.h"

#define SF2000_GPIO_INPUT 0x0cu

#ifdef SF2000_HAVE_LINKED_CORE
extern struct sf2000_libretro_core sf2000_frontend_linked_core(void);
#ifndef SF2000_CORE_NAME
#define SF2000_CORE_NAME "libretro"
#endif
#endif

static struct sf2000_nuttx_frontend g_frontend;
static struct sf2000_input g_input;
static struct sf2000_audio g_audio;
#ifdef SF2000_NUTTX_LIBRETRO
static struct sf2000_libretro_session g_libretro_session;
#endif
#ifdef SF2000_HAVE_LINKED_CORE
#define SF2000_BOOT_CONFIG_PATH "/media/mmcblk0/nuttx.cfg"
#define SF2000_CONTENT_MAX_BYTES (8u * 1024u * 1024u)
#if defined(SF2000_NUTTX_LIBRETRO)
static void *g_content_data;
#endif
#endif

#ifdef SF2000_NUTTX_LIBRETRO
static void sf2000_frontend_log(void *context, enum retro_log_level level,
                                const char *message)
{
  (void)context;
  (void)level;
  printf("sf2000-libretro: %s\n", message != NULL ? message : "");
}
#endif

void sf2000_frontend_input_poll(void *context)
{
  struct sf2000_input *input = context != NULL ? context : &g_input;

  sf2000_input_poll(input);
}

int16_t sf2000_frontend_input_state(void *context, unsigned int port,
                                    unsigned int device, unsigned int index,
                                    unsigned int id)
{
  const struct sf2000_input *input = context != NULL ? context : &g_input;

  return sf2000_input_state(input, port, device, index, id);
}

size_t sf2000_frontend_audio_write(void *context, const int16_t *samples,
                                   size_t frames)
{
  struct sf2000_audio *audio = context != NULL ? context : &g_audio;

  return sf2000_audio_write(audio, samples, frames);
}

/* The native HC15 descriptor enables the vendor RGB565 enhancement path.
 * These are the coefficient tables used by the proven Linux frontend; a
 * zero-filled descriptor tail is accepted by QEMU's basic RGB parser but is
 * not a valid physical GMA enhancement transaction. */
static const uint32_t sf2000_gma_scaler_coefficients[32][2] =
  {
    { 0x0088003cu, 0x0000003cu }, { 0x00860036u, 0x00010043u },
    { 0x0085002fu, 0x0002004au }, { 0x00840029u, 0x00030050u },
    { 0x00810023u, 0x00050057u }, { 0x007d001eu, 0x0007005eu },
    { 0x00790019u, 0x000a0064u }, { 0x00740015u, 0x000d006au },
    { 0x00700010u, 0x00100070u }, { 0x006a000du, 0x00150074u },
    { 0x0064000au, 0x00190079u }, { 0x005e0007u, 0x001e007du },
    { 0x00570005u, 0x00230081u }, { 0x00500003u, 0x00290084u },
    { 0x004a0002u, 0x002f0085u }, { 0x00430001u, 0x00360086u },
    { 0x00800080u, 0x00000000u }, { 0x00880075u, 0x00000003u },
    { 0x008e006bu, 0x00000007u }, { 0x00940060u, 0x0000000cu },
    { 0x00990056u, 0x00000011u }, { 0x009c004cu, 0x00000018u },
    { 0x009f0042u, 0x0000001fu }, { 0x00a20038u, 0x00000026u },
    { 0x00a2002fu, 0x0000002fu }, { 0x00a10027u, 0x00000038u },
    { 0x00a0001fu, 0x00000041u }, { 0x009d0018u, 0x0000004bu },
    { 0x00990011u, 0x00000056u }, { 0x0094000cu, 0x00000060u },
    { 0x008e0007u, 0x0000006bu }, { 0x00880003u, 0x00000075u }
  };

static const int32_t sf2000_gma_bt709_coefficients[12] =
  { 93, 314, 32, 0, -52, -173, 225, 0, 225, -204, -21, 0 };

/* Keep two native descriptor slots while the panel is being handed from the
 * bootloader to NuttX.  HC15 fetches a descriptor while the previous frame is
 * active, so replacing that block in place can leave the panel scanning the
 * previous frame even though DMBA and the hardware mirror report success. */
static uint32_t sf2000_gma_active_descriptor;
static unsigned int sf2000_gma_descriptor_slot;
static int sf2000_gma_live_scanout;
static int sf2000_panel_visible;
static const unsigned int sf2000_panel_control_pads[] =
  { 10u, 97u, 7u, 96u, 1u, 2u, 3u, 4u, 5u, 6u,
    105u, 106u, 107u, 108u, 109u, 110u, 98u, 99u, 100u, 101u, 102u };
#define SF2000_PANEL_TE_CONDITIONING_EDGES 4u
#define SF2000_PANEL_TE_CONDITIONING_TIMEOUT_MS 1000u
#define SF2000_PANEL_TE_POLL_US 10u
#define SF2000_PANEL_TE_BIT (1u << 8)
static int sf2000_panel_te_streaming;
static int sf2000_panel_te_busy;
static unsigned int sf2000_panel_te_rearms;
static uint32_t sf2000_panel_id;
static uint8_t sf2000_panel_madctl = 0x70u;
static int sf2000_panel_gb300;

static void sf2000_cpu_publish_frame(const uint16_t *pixels, size_t height,
                                     size_t stride_pixels)
{
  uint16_t *destination =
    (uint16_t *)SF2000_KSEG1(SF2000_FRAMEBUFFER);
  size_t row;

  for (row = 0; row < height; row++)
    {
      memcpy(destination + row * (SF2000_FRAMEBUFFER_STRIDE / sizeof(uint16_t)),
             pixels + row * stride_pixels,
             SF2000_FRAMEBUFFER_W * sizeof(uint16_t));
    }
}

static int sf2000_publish_frame(const uint16_t *pixels, size_t width,
                                size_t height, size_t stride_pixels)
{
  static int first_present_traced;

  if (!first_present_traced)
    {
      first_present_traced = 1;
      sf2000_retained_mark("nuttx-present-enter", SF2000_RETAINED_KIND_BOOT,
                           sf2000_gma_live_scanout ? 1u : 0u);
    }

  if (width != SF2000_FRAMEBUFFER_W || height != SF2000_FRAMEBUFFER_H ||
      stride_pixels < SF2000_FRAMEBUFFER_W || pixels == NULL)
    {
      return -1;
    }

  if (sf2000_ge_copy_frame() == 0)
    {
      return 0;
    }

  /* Keep an explicit, infrequent fallback for boards whose GE clock or
   * command queue is unavailable.  Rendering into the live scanout is never
   * used: this copy completes before the panel can consume the next frame. */
  sf2000_cpu_publish_frame(pixels, height, stride_pixels);
  sf2000_retained_mark("nuttx-ge-cpu-fallback", SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)height);
  return -1;
}

static uint32_t sf2000_pinmux_address(unsigned int pad)
{
  if (pad < 32u)
    {
      return SF2000_PINMUX_L_BASE + pad;
    }
  if (pad < 64u)
    {
      return SF2000_PINMUX_B_BASE + pad - 32u;
    }
  if (pad < 96u)
    {
      return SF2000_PINMUX_R_BASE + pad - 64u;
    }
  return SF2000_PINMUX_T_BASE + pad - 96u;
}

static uint32_t sf2000_gpio_base(unsigned int pad)
{
  if (pad < 32u)
    {
      return SF2000_GPIO_L_BASE;
    }
  if (pad < 64u)
    {
      return SF2000_GPIO_B_BASE;
    }
  if (pad < 96u)
    {
      return SF2000_GPIO_R_BASE;
    }
  return SF2000_GPIO_T_BASE;
}

static void sf2000_pinmux_set(unsigned int pad, unsigned int function)
{
  uint32_t offset = sf2000_pinmux_address(pad);
  uint32_t aligned = offset & ~3u;
  unsigned int shift = (offset & 3u) * 8u;
  /* sf2000_pinmux_address() returns an absolute physical MMIO address. */
  uint32_t value = SF2000_REG32(aligned);

  value &= ~(0xffu << shift);
  value |= (function & 0xffu) << shift;
  SF2000_REG32(aligned) = value;
}

static void sf2000_gpio_set(unsigned int pad, int high)
{
  uint32_t base = sf2000_gpio_base(pad);
  uint32_t bit = 1u << (pad & 31u);
  uint32_t value = SF2000_REG32(base + SF2000_GPIO_OUTPUT);

  if (high)
    {
      value |= bit;
    }
  else
    {
      value &= ~bit;
    }
  SF2000_REG32(base + SF2000_GPIO_OUTPUT) = value;
}

static void sf2000_gpio_output(unsigned int pad)
{
  uint32_t base = sf2000_gpio_base(pad);
  uint32_t bit = 1u << (pad & 31u);

  sf2000_pinmux_set(pad, 0u);
  SF2000_REG32(base + SF2000_GPIO_DIRECTION) |= bit;
}

static void sf2000_gpio_input(unsigned int pad)
{
  uint32_t base = sf2000_gpio_base(pad);
  uint32_t bit = 1u << (pad & 31u);

  sf2000_pinmux_set(pad, 0u);
  SF2000_REG32(base + SF2000_GPIO_DIRECTION) &= ~bit;
}

static void sf2000_panel_bus_idle(void)
{
  sf2000_gpio_set(10u, 1);  /* L10: write strobe */
  sf2000_gpio_set(97u, 1);  /* T01: command/data */
  sf2000_gpio_set(7u, 1);   /* L07: pixel clock */
  sf2000_gpio_set(96u, 1);  /* T00: reset/read control */
}

static void sf2000_panel_control_pinmux(void)
{
  unsigned int i;

  SF2000_REG32(SF2000_SYSIO_LCD_SETUP) |= 1u << 16;
  for (i = 0; i < sizeof(sf2000_panel_control_pads) /
                sizeof(sf2000_panel_control_pads[0]); i++)
    {
      sf2000_gpio_output(sf2000_panel_control_pads[i]);
    }
  sf2000_gpio_input(8u);
}

static void sf2000_panel_data_direction(int output)
{
  unsigned int pad;

  for (pad = 2u; pad <= 6u; pad++)
    {
      output ? sf2000_gpio_output(pad) : sf2000_gpio_input(pad);
    }
  for (pad = 105u; pad <= 110u; pad++)
    {
      output ? sf2000_gpio_output(pad) : sf2000_gpio_input(pad);
    }
  for (pad = 98u; pad <= 102u; pad++)
    {
      output ? sf2000_gpio_output(pad) : sf2000_gpio_input(pad);
    }
}

static void sf2000_panel_bus_write(uint16_t value)
{
  uint32_t lout = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_OUTPUT);
  uint32_t tout = SF2000_REG32(SF2000_GPIO_T_BASE + SF2000_GPIO_OUTPUT);

  lout = (lout & ~0x0000007cu) | ((uint32_t)(value & 0x001fu) << 2);
  tout = (tout & ~0x00007e7cu) |
    ((uint32_t)(value & 0x07e0u) << 4) |
    (((uint32_t)value >> 9) & 0x0000007cu);
  SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_OUTPUT) = lout;
  SF2000_REG32(SF2000_GPIO_T_BASE + SF2000_GPIO_OUTPUT) = tout;
}

static void sf2000_panel_write16(int data, uint16_t value)
{
  sf2000_gpio_set(97u, data);
  sf2000_gpio_set(10u, 0);
  sf2000_panel_bus_write(value);
  up_udelay(1);
  sf2000_gpio_set(7u, 0);
  up_udelay(1);
  sf2000_gpio_set(7u, 1);
  sf2000_gpio_set(10u, 1);
  sf2000_gpio_set(97u, 1);
}

static void sf2000_panel_command(uint8_t command)
{
  sf2000_panel_write16(0, command);
}

static void sf2000_panel_data(uint8_t data)
{
  sf2000_panel_write16(1, data);
}

static void sf2000_panel_data16(uint16_t data)
{
  sf2000_panel_write16(1, data);
}

static uint16_t sf2000_panel_read_data(void)
{
  uint32_t lin;
  uint32_t tin;
  uint16_t data;

  sf2000_gpio_set(97u, 1);
  sf2000_gpio_set(10u, 0);
  sf2000_gpio_set(96u, 0);
  up_udelay(1);
  lin = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_INPUT);
  tin = SF2000_REG32(SF2000_GPIO_T_BASE + SF2000_GPIO_INPUT);
  data = (uint16_t)((lin >> 2) & 0x1fu);
  data |= (uint16_t)((tin >> 4) & 0x07e0u);
  data |= (uint16_t)((tin & 0x7cu) << 9);
  sf2000_gpio_set(96u, 1);
  sf2000_gpio_set(10u, 1);
  return data;
}

static void sf2000_panel_read_register(uint8_t command, uint8_t *data,
                                       size_t count)
{
  size_t i;

  sf2000_panel_control_pinmux();
  sf2000_panel_bus_idle();
  sf2000_panel_command(command);
  sf2000_panel_data_direction(0);
  for (i = 0; i < count; i++)
    {
      data[i] = (uint8_t)sf2000_panel_read_data();
    }
  sf2000_panel_data_direction(1);
  sf2000_panel_bus_idle();
}

static uint32_t sf2000_panel_read_id(void)
{
  uint8_t id[4];

  sf2000_panel_read_register(0x04u, id, sizeof(id));
  return ((uint32_t)id[1] << 16) | ((uint32_t)id[2] << 8) | id[3];
}

static void sf2000_panel_set_window(uint16_t width, uint16_t height)
{
  sf2000_panel_command(0x2au);
  sf2000_panel_data(0x00u);
  sf2000_panel_data(0x00u);
  sf2000_panel_data((uint8_t)((width - 1u) >> 8));
  sf2000_panel_data((uint8_t)(width - 1u));
  sf2000_panel_command(0x2bu);
  sf2000_panel_data(0x00u);
  sf2000_panel_data(0x00u);
  sf2000_panel_data((uint8_t)((height - 1u) >> 8));
  sf2000_panel_data((uint8_t)(height - 1u));
}

static void sf2000_panel_window(void)
{
  /* MADCTL.MV rotates the GB300 panel's physical 240x320 GRAM into the same
   * logical 320x240 RGB stream used by the VOU and GMA.  The vendor driver
   * deliberately rearms this logical window on every ownership boundary. */
  sf2000_panel_set_window(320u, 240u);
}

static void sf2000_panel_prepare_gb300(void)
{
  static const uint8_t gamma[][7] =
    {
      { 0xf0u, 0x02u, 0x01u, 0x00u, 0x06u, 0x09u, 0x0cu },
      { 0xf1u, 0x01u, 0x03u, 0x00u, 0x3au, 0x3eu, 0x09u },
      { 0xf2u, 0x0cu, 0x09u, 0x26u, 0x07u, 0x07u, 0x30u },
      { 0xf3u, 0x09u, 0x06u, 0x57u, 0x03u, 0x03u, 0x6bu },
      { 0xf4u, 0x0du, 0x1du, 0x1cu, 0x06u, 0x08u, 0x0fu },
      { 0xf5u, 0x0cu, 0x05u, 0x06u, 0x33u, 0x31u, 0x0fu }
    };
  unsigned int row;
  unsigned int column;

  /* Exact 009306 vendor sequence used by the proven Linux frontend. */
  sf2000_panel_command(0x11u);
  sf2000_panel_command(0xfeu);
  up_mdelay(1);
  sf2000_panel_command(0xefu);
  up_mdelay(1);
  sf2000_panel_command(0x36u);
  sf2000_panel_data(0x28u);
  sf2000_panel_command(0x3au);
  sf2000_panel_data(0x05u);
  sf2000_panel_command(0xa4u);
  sf2000_panel_data(0x44u);
  sf2000_panel_data(0x44u);
  sf2000_panel_command(0xa5u);
  sf2000_panel_data(0x42u);
  sf2000_panel_data(0x42u);
  sf2000_panel_command(0xaau);
  sf2000_panel_data(0x88u);
  sf2000_panel_data(0x88u);
  sf2000_panel_command(0xe8u);
  sf2000_panel_data(0x11u);
  sf2000_panel_data(0x0bu);
  sf2000_panel_command(0xe3u);
  sf2000_panel_data(0x01u);
  sf2000_panel_data(0x10u);
  sf2000_panel_command(0xffu);
  sf2000_panel_data(0x61u);
  sf2000_panel_command(0xacu);
  sf2000_panel_data(0x00u);
  sf2000_panel_command(0xadu);
  sf2000_panel_data(0x33u);
  sf2000_panel_command(0xaeu);
  sf2000_panel_data(0x2bu);
  sf2000_panel_command(0xafu);
  sf2000_panel_data(0x55u);
  sf2000_panel_command(0xa6u);
  sf2000_panel_data(0x25u);
  sf2000_panel_data(0x25u);
  sf2000_panel_command(0xa7u);
  sf2000_panel_data(0x24u);
  sf2000_panel_data(0x24u);
  sf2000_panel_command(0xa8u);
  sf2000_panel_data(0x13u);
  sf2000_panel_data(0x13u);
  sf2000_panel_command(0xa9u);
  sf2000_panel_data(0x25u);
  sf2000_panel_data(0x25u);
  /* The 009306 power-on sequence programs native GRAM geometry first.  Once
   * MADCTL=0x28 is active, subsequent RGB/MCU frames use 320x240. */
  sf2000_panel_set_window(240u, 320u);
  sf2000_panel_command(0x2cu);
  for (row = 0; row < sizeof(gamma) / sizeof(gamma[0]); row++)
    {
      sf2000_panel_command(gamma[row][0]);
      for (column = 1; column < sizeof(gamma[row]); column++)
        {
          sf2000_panel_data(gamma[row][column]);
        }
    }
  sf2000_panel_command(0x11u);
  up_mdelay(99);
  sf2000_panel_window();
  sf2000_panel_command(0x2cu);
  sf2000_panel_command(0x29u);
}

static void sf2000_panel_prepare(void)
{
  sf2000_panel_control_pinmux();

  /* L08 is the panel TE input.  Return it to GPIO input before the final
   * RGB pad mux; the Linux path does this explicitly and the panel can keep
   * the inherited alternate function across a quick power cycle. */
  sf2000_gpio_input(8u);
  sf2000_panel_bus_idle();

  /* Use the reset widths from the proven SF2000 Linux panel path.  The
   * controller can retain an incomplete RGB/MCU transaction across a quick
   * power cycle, and the short reset pulse previously left that state active
   * on some physical panels. */
  sf2000_gpio_set(1u, 1);
  up_mdelay(500);
  sf2000_gpio_set(1u, 0);
  up_mdelay(500);
  sf2000_gpio_set(1u, 1);
  up_mdelay(500);

  sf2000_panel_id = sf2000_panel_read_id();
  sf2000_panel_gb300 = sf2000_panel_id == 0x009306u ||
                       sf2000_panel_id == 0x009307u;
  sf2000_panel_madctl = sf2000_panel_gb300 ? 0x28u : 0x70u;
  sf2000_retained_mark("nuttx-device-panel", SF2000_RETAINED_KIND_BOOT,
                       sf2000_panel_id);
  sf2000_retained_mark("nuttx-panel-madctl", SF2000_RETAINED_KIND_BOOT,
                       sf2000_panel_madctl);
  if (sf2000_panel_gb300)
    {
      sf2000_panel_prepare_gb300();
      return;
    }

  sf2000_panel_command(0x11u);
  up_mdelay(120);
  sf2000_panel_command(0x36u);
  sf2000_panel_data(sf2000_panel_madctl);
  sf2000_panel_command(0x35u);
  sf2000_panel_data(0x00u);
  sf2000_panel_command(0x3au);
  sf2000_panel_data(0x55u);
  sf2000_panel_command(0xb1u);
  sf2000_panel_data(0x40u);
  sf2000_panel_data(0x04u);
  sf2000_panel_data(0x14u);
  sf2000_panel_command(0xb2u);
  sf2000_panel_data(0x0cu);
  sf2000_panel_data(0x0cu);
  sf2000_panel_data(0x00u);
  sf2000_panel_data(0x33u);
  sf2000_panel_data(0x33u);
  sf2000_panel_command(0xb7u);
  sf2000_panel_data(0x71u);
  sf2000_panel_command(0xbbu);
  sf2000_panel_data(0x3bu);
  sf2000_panel_command(0xc0u);
  sf2000_panel_data(0x2cu);
  sf2000_panel_command(0xc2u);
  sf2000_panel_data(0x01u);
  sf2000_panel_command(0xc3u);
  sf2000_panel_data(0x13u);
  sf2000_panel_command(0xc4u);
  sf2000_panel_data(0x20u);
  sf2000_panel_command(0xc6u);
  sf2000_panel_data(0x0fu);
  sf2000_panel_command(0xd0u);
  sf2000_panel_data(0xa4u);
  sf2000_panel_data(0xa1u);
  sf2000_panel_command(0xd6u);
  sf2000_panel_data(0xa1u);
  sf2000_panel_command(0xe0u);
  sf2000_panel_data(0xd0u);
  sf2000_panel_data(0x06u);
  sf2000_panel_data(0x06u);
  sf2000_panel_data(0x0eu);
  sf2000_panel_data(0x0du);
  sf2000_panel_data(0x06u);
  sf2000_panel_data(0x2fu);
  sf2000_panel_data(0x3au);
  sf2000_panel_data(0x47u);
  sf2000_panel_data(0x08u);
  sf2000_panel_data(0x15u);
  sf2000_panel_data(0x14u);
  sf2000_panel_data(0x2cu);
  sf2000_panel_data(0x33u);
  sf2000_panel_command(0xe1u);
  sf2000_panel_data(0xd0u);
  sf2000_panel_data(0x06u);
  sf2000_panel_data(0x06u);
  sf2000_panel_data(0x0eu);
  sf2000_panel_data(0x0du);
  sf2000_panel_data(0x06u);
  sf2000_panel_data(0x2fu);
  sf2000_panel_data(0x3bu);
  sf2000_panel_data(0x47u);
  sf2000_panel_data(0x08u);
  sf2000_panel_data(0x15u);
  sf2000_panel_data(0x14u);
  sf2000_panel_data(0x2cu);
  sf2000_panel_data(0x33u);
  sf2000_panel_command(0x21u);
  sf2000_panel_window();
  sf2000_panel_command(0x29u);
}

static void sf2000_panel_push_frame(
  const struct sf2000_frontend_framebuffer *framebuffer)
{
  unsigned int x;
  unsigned int y;

  if (!framebuffer || !framebuffer->pixels)
    {
      return;
    }

  /* Prime the panel's MCU GRAM before changing ownership of the shared
   * 8080/RGB pads.  This is a one-time handoff requirement, not the normal
   * rendering path.  Use a full 16-bit bus write for every RGB565 pixel;
   * sending only the low byte makes the panel accept the transaction while
   * leaving its GRAM contents and address state undefined. */
  sf2000_panel_window();
  sf2000_panel_command(0x2cu);
  for (y = 0; y < framebuffer->height; y++)
    {
      const uint16_t *row = framebuffer->pixels +
        y * framebuffer->stride_pixels;

      for (x = 0; x < framebuffer->width; x++)
        {
          sf2000_panel_data16(row[x]);
        }
    }
  sf2000_panel_bus_idle();
}

static void sf2000_panel_rgb_output_mux_enable(void)
{
  uint32_t value;

  SF2000_REG32(SF2000_SYSIO_CLOCK_GATE1) |= (1u << 9) | (1u << 10);
  value = SF2000_REG32(SF2000_SYSIO_VIDEO_SRC0);
  SF2000_REG32(SF2000_SYSIO_VIDEO_SRC0) = value & ~((3u << 4) | (3u << 20));
  value = SF2000_REG32(SF2000_SYSIO_VIDEO_SRC1);
  SF2000_REG32(SF2000_SYSIO_VIDEO_SRC1) =
    value & ~((3u << 0) | (3u << 4) | (0xfu << 12) |
              (3u << 16) | (3u << 18));
  value = SF2000_REG32(SF2000_SYSIO_VIDEO_SRC2);
  SF2000_REG32(SF2000_SYSIO_VIDEO_SRC2) = value & ~0x70000777u;
}

static void sf2000_panel_rgb_pad_mux(void)
{
  /* L07 is the RGB clock; the remaining RGB data/control pads are mux 6. */

  SF2000_REG32(SF2000_PINMUX_L_BASE + 0x04u) = 0xb6060606u;
  SF2000_REG32(SF2000_PINMUX_L_BASE + 0x00u) =
    (SF2000_REG32(SF2000_PINMUX_L_BASE + 0x00u) & 0x0000ffffu) |
    0x06060000u;
  SF2000_REG32(SF2000_PINMUX_T_BASE + 0x08u) =
    (SF2000_REG32(SF2000_PINMUX_T_BASE + 0x08u) & 0x000000ffu) |
    0x06060600u;
  SF2000_REG32(SF2000_PINMUX_T_BASE + 0x0cu) =
    (SF2000_REG32(SF2000_PINMUX_T_BASE + 0x0cu) & 0xff000000u) |
    0x00060606u;
  SF2000_REG32(SF2000_PINMUX_T_BASE + 0x00u) =
    (SF2000_REG32(SF2000_PINMUX_T_BASE + 0x00u) & 0x0000ffffu) |
    0x06060000u;
  SF2000_REG32(SF2000_PINMUX_T_BASE + 0x04u) =
    (SF2000_REG32(SF2000_PINMUX_T_BASE + 0x04u) & 0xff000000u) |
    0x00060606u;
  SF2000_REG32(SF2000_PINMUX_L_BASE + 0x08u) =
    (SF2000_REG32(SF2000_PINMUX_L_BASE + 0x08u) & 0xff0000ffu) |
    0x00060600u;
}

static unsigned int sf2000_panel_te_level(void)
{
  return (SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_INPUT) &
          SF2000_PANEL_TE_BIT) != 0u;
}

static void sf2000_panel_te_start(void)
{
  uint32_t value;

  /* The ST7789 TE output is a narrow pulse.  MuFrog does not poll its
   * electrical level: it enables the HC15 GPIO rising-edge latch and handles
   * the latched edge.  Do the same here without enabling the aggregate CPU
   * IRQ, because this one-time handoff runs before NuttX initializes its
   * interrupt controller. */
  SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_INTERRUPT_STATUS) =
    SF2000_PANEL_TE_BIT;
  value = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_FALLING_ENABLE);
  SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_FALLING_ENABLE) =
    value & ~SF2000_PANEL_TE_BIT;
  value = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_RISING_ENABLE);
  SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_RISING_ENABLE) =
    value | SF2000_PANEL_TE_BIT;
  value = SF2000_REG32(SF2000_GPIO_L_BASE +
                       SF2000_GPIO_INTERRUPT_ENABLE);
  SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_INTERRUPT_ENABLE) =
    value | SF2000_PANEL_TE_BIT;
  sf2000_panel_te_rearms = 0u;
  sf2000_panel_te_streaming = 1;
  sf2000_retained_mark("nuttx-panel-te-start", SF2000_RETAINED_KIND_BOOT,
                       0x80000000u | sf2000_panel_te_level());
  sf2000_retained_mark("nuttx-panel-te-latch", SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_GPIO_L_BASE +
                                    SF2000_GPIO_RISING_ENABLE) &
                         SF2000_PANEL_TE_BIT);
}

static void sf2000_panel_te_rearm(void)
{
  unsigned int rearm;

  if (!sf2000_panel_te_streaming || sf2000_panel_te_busy)
    {
      return;
    }

  sf2000_panel_te_busy = 1;
  /* Match the proven Linux/MuFrog ownership-edge transaction.  The panel
   * keeps its RGB raster running while the shared 8080 bus is briefly
   * reselected, so RAMWR must be re-armed at each conditioning boundary. */
  sf2000_panel_control_pinmux();
  sf2000_panel_bus_idle();
  sf2000_panel_window();
  sf2000_panel_command(0x2cu);
  sf2000_panel_rgb_pad_mux();
  sf2000_panel_te_streaming = 1;
  sf2000_panel_te_busy = 0;
  rearm = ++sf2000_panel_te_rearms;
  if (rearm <= SF2000_PANEL_TE_CONDITIONING_EDGES)
    {
      sf2000_retained_mark("nuttx-panel-te-rearm",
                           SF2000_RETAINED_KIND_BOOT,
                           (rearm << 16) | sf2000_panel_te_level());
    }
  if (rearm == SF2000_PANEL_TE_CONDITIONING_EDGES)
    {
      /* The four re-arms belong only to the 8080-to-RGB ownership handoff.
       * Once the VOU raster owns the RGB pins, issuing CASET/RASET/RAMWR on
       * every subsequent TE briefly returns the shared bus to MCU ownership.
       * On the physical ST7789 that restarts the RGB address phase and causes
       * the exact moving horizontal/vertical wrap seen in logn029.  The
       * proven Linux/vendor sequence stops the MCU transaction here and lets
       * the RGB timing generator run continuously. */
      sf2000_panel_te_streaming = 0;
      SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_INTERRUPT_ENABLE) &=
        ~SF2000_PANEL_TE_BIT;
      SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_RISING_ENABLE) &=
        ~SF2000_PANEL_TE_BIT;
      SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_INTERRUPT_STATUS) =
        SF2000_PANEL_TE_BIT;
      sf2000_retained_mark("nuttx-panel-te-ready",
                           SF2000_RETAINED_KIND_BOOT, rearm);
    }
}

void sf2000_panel_service(void)
{
  if (!sf2000_panel_te_streaming || sf2000_panel_te_busy)
    {
      return;
    }

  if ((SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_INTERRUPT_STATUS) &
       SF2000_PANEL_TE_BIT) != 0u)
    {
      /* Acknowledge first so a new edge cannot be mistaken for the one whose
       * ownership transaction is currently being serviced. */
      SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_INTERRUPT_STATUS) =
        SF2000_PANEL_TE_BIT;
      sf2000_panel_te_rearm();
    }
}

static int sf2000_panel_condition_rgb(void)
{
  unsigned int elapsed;
  unsigned int sample;

  /* The Linux handoff proves that four TE/RAMWR ownership boundaries are
   * sufficient.  This is only the transition from the bootloader's MCU path
   * to RGB scanout; once complete, ringing DMBA again would reopen the panel
   * address phase and can produce a stable toroidal image offset. */
  for (elapsed = 0;
       elapsed < SF2000_PANEL_TE_CONDITIONING_TIMEOUT_MS;
       elapsed++)
    {
      if (sf2000_panel_te_rearms >= SF2000_PANEL_TE_CONDITIONING_EDGES)
        {
          sf2000_retained_mark("nuttx-panel-te-conditioned",
                               SF2000_RETAINED_KIND_BOOT, elapsed);
          return 0;
        }

      for (sample = 0; sample < 1000u / SF2000_PANEL_TE_POLL_US; sample++)
        {
          sf2000_panel_service();
          if (sf2000_panel_te_rearms >= SF2000_PANEL_TE_CONDITIONING_EDGES)
            {
              break;
            }
          up_udelay(SF2000_PANEL_TE_POLL_US);
        }
    }

  sf2000_retained_mark("nuttx-panel-te-condition-timeout",
                       SF2000_RETAINED_KIND_BOOT,
                       sf2000_panel_te_rearms);
  return -1;
}

static void sf2000_vou_connect_rgb(void)
{
  /* Connect the completed HD raster to the RGB controller only after a real
   * GMA frame has been submitted.  Connecting it during initial VOU setup
   * allows the panel ownership change to race an unlatched descriptor. */
  SF2000_REG32(SF2000_VOU_CTRL) &= ~0x00000100u;
  SF2000_REG32(SF2000_VOU_MODE) =
    (SF2000_REG32(SF2000_VOU_MODE) & ~0xffu) | 0x15u;
  sf2000_retained_raw_mark(0x38u, SF2000_REG32(SF2000_VOU_MODE));
  sf2000_retained_mark("nuttx-vou-connect", SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_VOU_CTRL));
}

static void sf2000_panel_rgb_handoff(void)
{
  /* Match the Linux/vendor H3 handoff exactly.  H3 does not toggle the
   * panel reset after the MCU GRAM prime: that reset can leave a physical
   * ST7789 with its RGB address phase disabled even though the VOU/GMA
   * surfaces are valid.  It idles the 8080 bus, reapplies the RGB timing
   * commands, arms RAMWR, enables the panel, and only then connects RGB. */
  sf2000_panel_control_pinmux();
  sf2000_panel_bus_idle();
  sf2000_panel_command(0x36u);
  sf2000_panel_data(sf2000_panel_madctl);
  sf2000_panel_command(0x35u);
  sf2000_panel_data(0x00u);
  sf2000_panel_command(0x3au);
  sf2000_panel_data(0x55u);
  sf2000_panel_command(0xb1u);
  sf2000_panel_data(0x40u);
  sf2000_panel_data(0x04u);
  sf2000_panel_data(0x14u);
  sf2000_panel_window();
  sf2000_panel_command(0x2cu);
  sf2000_panel_command(0x29u);
  sf2000_vou_connect_rgb();
  sf2000_panel_rgb_pad_mux();
  sf2000_retained_raw_mark(0x50u, SF2000_REG32(SF2000_SYSIO_RGB_SOURCE));
  sf2000_retained_mark("nuttx-panel-rgb", SF2000_RETAINED_KIND_BOOT, 1u);
}

static void sf2000_vou_write(uint32_t offset, uint32_t value)
{
  SF2000_REG32(SF2000_VOU_BASE + offset) = value;
}

static void sf2000_vou_enable(void)
{
  static const uint32_t vpo_commands[] =
    { 0x00000010u, 0x01000011u, 0x00000012u, 0x00000013u,
      0x00000014u, 0x01000015u, 0x00000016u, 0x01000017u,
      0x00000018u, 0x01000019u };
  static const uint32_t vpo_coefficients[] =
    { 0x00000800u, 0x00000900u, 0x00000a00u, 0x00000b00u,
      0x00000c00u, 0x00000d00u, 0x00000e00u, 0x00000f00u };
  uint32_t clock;
  uint32_t source;
  unsigned int i;

  /* This is the small, deterministic subset of libviddrv's RGB/VPO setup
   * needed to latch the HC15xx raster.  The writes are intentionally kept in
   * their original order: the hardware treats the reset/timing transitions
   * as edges rather than as ordinary register initialization. */
  sf2000_vou_write(0x1ecu, 0x00010000u);
  sf2000_vou_write(0x1e4u, 0x016c6800u);
  sf2000_vou_write(0x1e4u, 0x016ca000u);
  sf2000_vou_write(0x234u, 0xa13c7c00u);
  sf2000_vou_write(0x234u, 0xa13c7b00u);
  sf2000_vou_write(0x190u, 0x00000001u);
  sf2000_vou_write(0x190u, 0x00000001u);
  sf2000_vou_write(0x190u, 0x00800001u);
  sf2000_vou_write(0x190u, 0x00800001u);
  sf2000_vou_write(0x190u, 0x00800001u);
  sf2000_vou_write(0x19cu, 0x00000000u);
  sf2000_vou_write(0x19cu, 0x00000000u);
  sf2000_vou_write(0x190u, 0x00800001u);
  for (i = 0; i < sizeof(vpo_commands) / sizeof(vpo_commands[0]); i++)
    {
      sf2000_vou_write(0x14cu, vpo_commands[i]);
    }
  sf2000_vou_write(0x190u, 0x00800101u);
  sf2000_vou_write(0x1b8u, SF2000_FRAMEBUFFER_W);
  sf2000_vou_write(0x188u, 0x00108080u);
  sf2000_vou_write(0x18cu, 0x00000000u);
  sf2000_vou_write(0x190u, 0x00800101u);
  for (i = 0; i < sizeof(vpo_coefficients) / sizeof(vpo_coefficients[0]);
       i++)
    {
      sf2000_vou_write(0x194u, vpo_coefficients[i]);
      sf2000_vou_write(0x198u, 0x0000000fu);
    }
  sf2000_vou_write(0x194u, 0x00000000u);
  sf2000_vou_write(0x194u, 0x00010000u);
  sf2000_vou_write(0x1dcu, 0x00000000u);
  sf2000_vou_write(0x190u, 0x00800100u);

  sf2000_vou_write(0x000u, 0x00000011u);
  sf2000_vou_write(0x000u, 0x00000001u);
  sf2000_vou_write(0x084u, 0x00127002u);
  sf2000_vou_write(0x084u, 0x00127002u);
  sf2000_vou_write(0x084u, 0x00127102u);
  sf2000_vou_write(0x084u, 0x00127102u);
  sf2000_vou_write(0x080u, 0x00020502u);
  sf2000_vou_write(0x080u, 0x00020102u);
  SF2000_REG32(SF2000_GMA_MMIO + 0x07cu) = 0x00000000u;
  sf2000_vou_write(0x080u, 0x00020102u);
  sf2000_vou_write(0x084u, 0x00127102u);
  SF2000_REG32(SF2000_GMA_MMIO + 0x07cu) = 0x00010000u;
  sf2000_vou_write(0x080u, 0x00030102u);
  sf2000_vou_write(0x084u, 0x00137102u);
  SF2000_REG32(SF2000_GMA_MMIO + 0x07cu) = 0x00010000u;
  sf2000_vou_write(0x080u, 0x00030102u);
  sf2000_vou_write(0x084u, 0x00137102u);
  sf2000_vou_write(0x080u, 0x00030102u);
  sf2000_vou_write(0x084u, 0x00137102u);
  sf2000_vou_write(0x004u, 0x00122914u);
  sf2000_vou_write(0x030u, 0x00000038u);
  sf2000_vou_write(0x030u, 0x000a0038u);
  sf2000_vou_write(0x084u, 0x00137102u);
  sf2000_vou_write(0x084u, 0x00137102u);
  sf2000_vou_write(0x084u, 0x00137102u);
  sf2000_vou_write(0x000u, 0x00000011u);
  sf2000_vou_write(0x064u, 0x0037012au);
  sf2000_vou_write(0x068u, 0x021d0089u);
  sf2000_vou_write(0x06cu, 0x000001cbu);
  sf2000_vou_write(0x080u, 0x00030302u);
  sf2000_vou_write(0x080u, 0x00030702u);
  sf2000_vou_write(0x094u, 0x00000140u);
  sf2000_vou_write(0x080u, 0x00030702u);
  sf2000_vou_write(0x084u, 0x00137102u);

  clock = SF2000_REG32(SF2000_SYSIO_CLOCK_CTRL);
  clock |= 0x00083700u;
  SF2000_REG32(SF2000_SYSIO_CLOCK_CTRL) = clock;
  SF2000_REG32(SF2000_SYSIO_CLOCK_CTRL) = clock & ~(1u << 19);

  source = SF2000_REG32(SF2000_SYSIO_RGB_SOURCE);
  SF2000_REG32(SF2000_SYSIO_RGB_SOURCE) = source & ~0x00000777u;

  sf2000_vou_write(0x00cu, 0x01300378u);
  sf2000_vou_write(0x010u, 0x00040378u);
  sf2000_vou_write(0x040u, 0x00040378u);
  sf2000_vou_write(0x014u, 0x028e000au);
  sf2000_vou_write(0x044u, 0x028e000au);
  sf2000_vou_write(0x018u, 0x00240130u);
  sf2000_vou_write(0x048u, 0x00240130u);
  sf2000_vou_write(0x01cu, 0x07ff07ffu);
  sf2000_vou_write(0x04cu, 0x07ff07ffu);
  sf2000_vou_write(0x020u, 0x00001fffu);
  sf2000_vou_write(0x050u, 0x00001fffu);
  sf2000_vou_write(0x024u, 0x011e002eu);
  sf2000_vou_write(0x054u, 0x011e002eu);
  sf2000_vou_write(0x028u, 0x07ff07ffu);
  sf2000_vou_write(0x058u, 0x07ff07ffu);
  sf2000_vou_write(0x02cu, 0x013007ffu);
  sf2000_vou_write(0x05cu, 0x013007ffu);
  sf2000_vou_write(0x000u, 0x00000015u);
  sf2000_vou_write(0x000u, 0x00000015u);
  sf2000_vou_write(0x1ecu, 0x00050000u);
  sf2000_vou_write(0x1ecu, 0x00050000u);

  sf2000_retained_raw_mark(0x35u, SF2000_REG32(SF2000_VOU_MODE));
  sf2000_retained_mark("nuttx-vou-latched", SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_VOU_TIMING2));
}

static void sf2000_backlight_enable(void)
{
  uint32_t out;
  uint32_t dir;
  uint32_t clock;

  /* R05 is the active-low panel backlight enable. */
  SF2000_REG32(SF2000_PINMUX_R05_WORD) &= ~0x0000ff00u;
  dir = SF2000_REG32(SF2000_GPIO_R_DIR);
  SF2000_REG32(SF2000_GPIO_R_DIR) = dir | SF2000_BACKLIGHT_BIT;
  out = SF2000_REG32(SF2000_GPIO_R_OUT);
  SF2000_REG32(SF2000_GPIO_R_OUT) = out & ~SF2000_BACKLIGHT_BIT;

  /* Keep the panel PWM in the known-good reset/runtime configuration.  The
   * GPIO is the actual enable; PWM2 supplies the observed panel brightness
   * waveform and is also required by the QEMU scanout contract. */
  SF2000_REG32(SF2000_PWM2_COUNTER) = SF2000_PWM_COUNTER_DEFAULT;
  SF2000_REG32(SF2000_PWM2_CONTROL) = SF2000_PWM_CHANNEL_DEFAULT;
  clock = SF2000_REG32(SF2000_PWM_CLK_CTRL);
  SF2000_REG32(SF2000_PWM_CLK_CTRL) =
    clock | SF2000_PWM_CLOCK_DEFAULT;
}

static void sf2000_backlight_disable(void)
{
  uint32_t direction;
  uint32_t output;

  /* R05 is active-low.  Put the output high before selecting GPIO mode so a
   * GB300 panel cannot flash white while its controller is still receiving
   * the initialization sequence. */
  output = SF2000_REG32(SF2000_GPIO_R_OUT);
  SF2000_REG32(SF2000_GPIO_R_OUT) = output | SF2000_BACKLIGHT_BIT;
  direction = SF2000_REG32(SF2000_GPIO_R_DIR);
  SF2000_REG32(SF2000_GPIO_R_DIR) = direction | SF2000_BACKLIGHT_BIT;
  SF2000_REG32(SF2000_PINMUX_R05_WORD) &= ~0x0000ff00u;
}

static void sf2000_gma_submit(void)
{
  uint32_t descriptor_phys;
  volatile uint32_t *descriptor;
  uint32_t control;
  uint32_t mask0;
  uint32_t mask1;
  uint32_t linebuf;
  unsigned int i;
  static int gma_started;

  /* Build the next block away from the descriptor currently scanned by the
   * HC15.  The descriptor and framebuffer are uncached physical RAM, so the
   * GMA can consume them without a cache flush. */
  sf2000_gma_descriptor_slot++;
  if (sf2000_gma_descriptor_slot >= SF2000_GMA_DESCRIPTOR_SLOTS)
    {
      sf2000_gma_descriptor_slot = 0;
    }

  descriptor_phys = SF2000_GMA_DESCRIPTOR +
    sf2000_gma_descriptor_slot * SF2000_GMA_DESCRIPTOR_STRIDE;
  descriptor = (volatile uint32_t *)SF2000_KSEG1(descriptor_phys);

  for (i = 0; i < 160u; i++)
    {
      descriptor[i] = 0;
    }

  descriptor[0] = 0xaa201b61u;
  descriptor[2] = (SF2000_FRAMEBUFFER_W - 1u) << 16;
  descriptor[3] = (SF2000_FRAMEBUFFER_H - 1u) << 16;
  descriptor[4] = (SF2000_FRAMEBUFFER_H << 16) | SF2000_FRAMEBUFFER_W;
  descriptor[5] = 0xffu | (SF2000_FRAMEBUFFER_STRIDE << 16);
  descriptor[7] = SF2000_FRAMEBUFFER;
  for (i = 0; i < 32u; i++)
    {
      descriptor[16u + i * 4u] = sf2000_gma_scaler_coefficients[i][0];
      descriptor[17u + i * 4u] = sf2000_gma_scaler_coefficients[i][1];
    }
  for (i = 0; i < 12u; i++)
    {
      descriptor[144u + i] = (uint32_t)sf2000_gma_bt709_coefficients[i];
    }

  __asm__ volatile ("sync" : : : "memory");

  /* This gate is part of the Linux bring-up sequence and is harmless when
   * the bootloader has already enabled it. */
  SF2000_REG32(SF2000_SYSIO_CLOCK_GATE) |= 1u << 16;

  /* HC15 commits the two compositor banks as one transaction.  Updating
   * only the primary mask can leave the staging registers readable while
   * the frame-boundary fetcher continues to use the old descriptor. */
  mask0 = SF2000_REG32(SF2000_GMA_MASK);
  mask1 = SF2000_REG32(SF2000_GMA_MASK_ALT);
  linebuf = (SF2000_REG32(SF2000_GMA_LINEBUF) & ~0x1fu) | 0x0au;
  linebuf |= 0x00020000u;
  SF2000_REG32(SF2000_GMA_MASK) = mask0 | 1u;
  SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1 | 1u;
  SF2000_REG32(SF2000_GMA_LINEBUF) = linebuf;
  SF2000_REG32(SF2000_GMA_MASK) = mask0;
  SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1;

  if (!gma_started)
    {
      /* Match the vendor gma_open() transaction: configure both banks while
       * disabled, commit the descriptor separately, then enable layer 0. */
      control = SF2000_REG32(SF2000_GMA_CTL);
      control &= ~((1u << 19) | 1u);
      control |= 1u << 18;
      SF2000_REG32(SF2000_GMA_CTL) = control;
      SF2000_REG32(SF2000_GMA_K) = 0xffu;

      SF2000_REG32(SF2000_GMA_MASK) = mask0 | 1u;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1 | 1u;
      SF2000_REG32(SF2000_GMA_CTL) = control;
      SF2000_REG32(SF2000_GMA_MASK) = mask0;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1;

      SF2000_REG32(SF2000_GMA_CTL_ALT) = control;
      SF2000_REG32(SF2000_GMA_K_ALT) = 0xffu;
      SF2000_REG32(SF2000_GMA_MASK) = mask0 | 1u;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1 | 1u;
      SF2000_REG32(SF2000_GMA_CTL_ALT) = control;
      SF2000_REG32(SF2000_GMA_MASK) = mask0;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1;

      SF2000_REG32(SF2000_GMA_MASK) = mask0 | 1u;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1 | 1u;
      SF2000_REG32(SF2000_GMA_DMBA) = descriptor_phys;
      SF2000_REG32(SF2000_GMA_MASK) = mask0;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1;

      control |= 1u;
      SF2000_REG32(SF2000_GMA_MASK) = mask0 | 1u;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1 | 1u;
      SF2000_REG32(SF2000_GMA_CTL) = control;
      SF2000_REG32(SF2000_GMA_MASK) = mask0;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1;
      gma_started = 1;
    }
  else
    {
      /* Subsequent frames only replace the primary descriptor, but still
       * release both masks together so the HC15 sees a complete update. */
      SF2000_REG32(SF2000_GMA_MASK) = mask0 | 1u;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1 | 1u;
      SF2000_REG32(SF2000_GMA_DMBA) = descriptor_phys;
      SF2000_REG32(SF2000_GMA_MASK) = mask0;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1;
    }

  sf2000_gma_active_descriptor = descriptor_phys;
  sf2000_retained_raw_mark(0x40u, descriptor_phys);
  sf2000_retained_mark("nuttx-gma-submit", SF2000_RETAINED_KIND_BOOT,
                       descriptor_phys);
  sf2000_retained_mark("nuttx-gma-scale", SF2000_RETAINED_KIND_BOOT,
                       descriptor[16]);
  sf2000_retained_mark("nuttx-gma-csc", SF2000_RETAINED_KIND_BOOT,
                       descriptor[144]);
}

static int sf2000_gma_wait_latched(void)
{
  uint32_t control;
  uint32_t dmba;
  unsigned int elapsed;

  /* GMA_CTL/DMBA are staging registers.  The hardware mirrors change only
   * at a VOU frame boundary; switching the panel to RGB before that happens
   * leaves the physical panel on its MCU frame even though all staging
   * registers read back correctly. */
  for (elapsed = 0; elapsed < 200u; elapsed++)
    {
      control = SF2000_REG32(SF2000_GMA_CTL_HW);
      dmba = SF2000_REG32(SF2000_GMA_DMBA_HW);
      if ((control & 1u) != 0 && dmba == sf2000_gma_active_descriptor)
        {
          sf2000_retained_raw_mark(0x42u, dmba);
          sf2000_retained_mark("nuttx-gma-latched",
                               SF2000_RETAINED_KIND_BOOT, dmba);
          sf2000_retained_mark("nuttx-gma-ctl-hw",
                               SF2000_RETAINED_KIND_BOOT, control);
          sf2000_retained_mark("nuttx-gma-dmba-hw",
                               SF2000_RETAINED_KIND_BOOT, dmba);
          return 0;
        }
      up_mdelay(1);
    }

  sf2000_retained_raw_mark(0x43u, dmba);
  sf2000_retained_mark("nuttx-gma-latch-timeout",
                       SF2000_RETAINED_KIND_BOOT, dmba);
  return -1;
}

static void sf2000_present(void *context, const uint16_t *pixels,
                           size_t width, size_t height, size_t stride_pixels)
{
  (void)context;

  if (sf2000_publish_frame(pixels, width, height, stride_pixels) == 0 &&
      !sf2000_panel_visible)
    {
      /* The first successful GE copy is the first known-good image.  Keep the
       * backlight off until this point; this prevents both the SF2000's
       * uninitialized GRAM artifact and the GB300's white power-on flash. */
      sf2000_backlight_enable();
      sf2000_panel_visible = 1;
      sf2000_retained_raw_mark(0x20u, SF2000_PWM_CLOCK_DEFAULT);
      sf2000_retained_mark("nuttx-backlight-on",
                           SF2000_RETAINED_KIND_BOOT, 1u);
    }
  if (width == SF2000_FRAMEBUFFER_W && height == SF2000_FRAMEBUFFER_H &&
      stride_pixels >= SF2000_FRAMEBUFFER_W && !sf2000_gma_live_scanout)
    {
      /* The descriptor names the fixed, atomically published scanout surface.
       * Once it is live, GE frame copies alone update what the panel sees;
       * another DMBA doorbell would unnecessarily restart the RGB handoff. */
      sf2000_gma_submit();
    }
}

void board_autoled_initialize(void)
{
}

void board_autoled_on(int led)
{
  (void)led;
}

void board_autoled_off(int led)
{
  (void)led;
}

static void sf2000_gma_disable_for_handoff(void)
{
  uint32_t control;
  uint32_t control_alt;
  uint32_t mask0;
  uint32_t mask1;
  uint32_t control_hw = 0u;
  unsigned int elapsed;
  unsigned int attempt;

  /* GMA_CTL and GMA_CTL_ALT are staging registers.  The HC15xx compositor
   * applies them at a frame boundary only when the corresponding mask
   * transaction is committed.  A bare control write can therefore leave
   * Linux with a readable disabled staging value while the old descriptor is
   * still live in the hardware raster. */
  control = SF2000_REG32(SF2000_GMA_CTL);
  control_alt = SF2000_REG32(SF2000_GMA_CTL_ALT);
  mask0 = SF2000_REG32(SF2000_GMA_MASK);
  mask1 = SF2000_REG32(SF2000_GMA_MASK_ALT);

  /* The hardware mirror is the ownership oracle; staging readback is not.
   * Repeat the complete transaction if the first frame-boundary window does
   * not show the disable.  Some early silicon revisions expose the mirror
   * late while the raster clock is being stopped, so the bounded retry is
   * safer than either trusting staging readback or halting the boot chain. */
  for (attempt = 0; attempt < 3u; attempt++)
    {
      SF2000_REG32(SF2000_GMA_MASK) = mask0 | 1u;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1 | 1u;
      SF2000_REG32(SF2000_GMA_CTL) = control & ~1u;
      SF2000_REG32(SF2000_GMA_CTL_ALT) = control_alt & ~1u;
      __asm__ volatile ("sync" : : : "memory");
      SF2000_REG32(SF2000_GMA_MASK) = mask0;
      SF2000_REG32(SF2000_GMA_MASK_ALT) = mask1;

      for (elapsed = 0; elapsed < 40u; elapsed++)
        {
          control_hw = SF2000_REG32(SF2000_GMA_CTL_HW);
          if ((control_hw & 1u) == 0u)
            {
              break;
            }
          up_mdelay(1u);
        }

      if ((control_hw & 1u) == 0u)
        {
          break;
        }
    }

  sf2000_retained_raw_mark(0x46u, control_hw);
  sf2000_retained_mark("nuttx-gma-handoff-disabled",
                       SF2000_RETAINED_KIND_BOOT, control_hw);
  if ((control_hw & 1u) != 0u)
    {
      sf2000_retained_mark("nuttx-gma-handoff-timeout",
                           SF2000_RETAINED_KIND_BOOT,
                           (attempt << 16) | elapsed);
    }
}

void sf2000_display_handoff_idle(int is_linux)
{
  /* Release the NuttX keypad clock before Linux reuses the same GPIO bank.
   * This is intentionally separate from display quiescing: L24 is the only
   * direction bit that differs between the direct vendor boot and the
   * bootloader path in run 123/run 124. */
  sf2000_input_handoff_reset();

  /*
   * Linux handoff is different from the normal frontend return: the panel
   * RGB pads are about to be released, so never leave the VOU clock/data
   * source driving a live raster into pads that are becoming GPIO inputs.
   * Runs 155..167 showed the resulting frequency-like scrambled pixels even
   * after Linux replayed every panel command and reset the GMA descriptor.
   * Stop the RGB output before changing pad ownership; SYS_LCD_SETUP remains
   * set as the handoff discriminator and Linux will establish the stream
   * again after its panel/GMA transaction.
   */
  if (is_linux)
    {
      SF2000_REG32(SF2000_VOU_RGB_ENABLE) = 0u;
      __asm__ volatile ("sync" : : : "memory");
      /* Allow the output gate to cross a complete panel timing interval
       * before any RGB pad becomes GPIO.  There is no reliable public frame
       * counter on all HC15 revisions; the existing 2 ms handoff barrier is
       * the conservative vendor timing used elsewhere in this path. */
      up_mdelay(2u);
    }

  /* The direct handoff leaves the selected image to own the hardware, so the
   * NuttX-owned scanout and blitter must be quiesced first.  The GMA engine
   * continuously scans its descriptor and framebuffer; leaving it live lets
   * it keep reading low RAM while the incoming image is copied and started.
   * Match the vendor power path: disable layer 0 on both compositor banks,
   * then publish a finished GE command context so the blitter drains. */
  sf2000_gma_disable_for_handoff();

  if (is_linux)
    {
      /* Release only after VOU and GMA are quiet. */
      sf2000_input_handoff_release_panel();
    }

  /* Reset and release the GE command domain.  The handoff routine clears
   * both NuttX's retained software queue and the hardware producer/consumer
   * registers, cycles the active-low clock gate, and leaves the clock in its
   * cold-boot enabled state.  The incoming image must publish its own queue;
   * VOU/RGB timing and panel pinmux remain untouched here. */
  sf2000_ge_handoff_reset();

  /* Give the reset and any in-flight bus transaction a frame boundary before
   * the incoming image owns the memory bus. */
  up_mdelay(2u);

  sf2000_retained_mark("nuttx-display-handoff-idle",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_GMA_CTL));

  /* Persistent companion to the Linux screen daemon's disp-state kmsg
   * records: the exact GMA/VOU/SYSIO state the incoming image inherits when
   * it starts.  Comparing these with the direct-boot baseline isolates
   * handoff-only display corruption that QEMU cannot reproduce. */
  sf2000_retained_mark("nuttx-handoff-gma-ctl-hw",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_GMA_CTL_HW));
  sf2000_retained_mark("nuttx-handoff-gma-dmba-hw",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_GMA_DMBA_HW));
  sf2000_retained_mark("nuttx-handoff-vou-mode",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_VOU_MODE));
  sf2000_retained_mark("nuttx-handoff-vou-ctrl",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_VOU_CTRL));
  sf2000_retained_mark("nuttx-handoff-sys-clk",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_SYSIO_CLOCK_CTRL));
  sf2000_retained_mark("nuttx-handoff-rgb-source",
                       SF2000_RETAINED_KIND_BOOT,
                       SF2000_REG32(SF2000_SYSIO_RGB_SOURCE));
}


void sf2000_boardinitialize(void)
{
  struct sf2000_frontend_framebuffer framebuffer =
    { (uint16_t *)SF2000_KSEG1(SF2000_RENDER_FRAMEBUFFER),
      SF2000_FRAMEBUFFER_W,
      SF2000_FRAMEBUFFER_H,
      SF2000_FRAMEBUFFER_STRIDE / sizeof(uint16_t) };
  struct sf2000_frontend_framebuffer scanout =
    { (uint16_t *)SF2000_KSEG1(SF2000_FRAMEBUFFER),
      SF2000_FRAMEBUFFER_W,
      SF2000_FRAMEBUFFER_H,
      SF2000_FRAMEBUFFER_STRIDE / sizeof(uint16_t) };

  sf2000_gma_live_scanout = 0;
  sf2000_panel_visible = 0;
  /* The stock loader normally leaves the backlight on when it transfers
   * control to NuttX.  Establish that state explicitly so a storage retry or
   * a slow panel probe does not look like a reboot loop.  It is disabled just
   * before panel reset/MCU-GRAM setup below, then enabled after the first
   * verified GE frame; the brief dark interval prevents the panel from
   * displaying an uninitialized scanout surface. */
  sf2000_backlight_enable();
  sf2000_retained_mark("nuttx-backlight-boot",
                       SF2000_RETAINED_KIND_BOOT, 1u);
  sf2000_watchdog_initialize();
  sf2000_retained_mark("nuttx-board-init", SF2000_RETAINED_KIND_BOOT, 1u);
  if (sf2000_ge_initialize() != 0)
    {
      sf2000_retained_mark("nuttx-ge-init-fail", SF2000_RETAINED_KIND_BOOT,
                           0u);
    }
  sf2000_input_initialize(&g_input);
  sf2000_retained_mark("nuttx-device-board", SF2000_RETAINED_KIND_BOOT,
                       g_input.gb300 ? 2u : 1u);
  sf2000_retained_mark("nuttx-board-scores", SF2000_RETAINED_KIND_BOOT,
                       ((uint32_t)g_input.sf2000_score << 16) |
                       g_input.gb300_score);
  sf2000_retained_mark("nuttx-input-route", SF2000_RETAINED_KIND_BOOT,
                       g_input.gb300 ? 2u : 1u);
  sf2000_audio_initialize(&g_audio, g_input.gb300);
  sf2000_retained_mark("nuttx-audio-route", SF2000_RETAINED_KIND_BOOT,
                       g_input.gb300 ? 2u : 1u);
#ifdef SF2000_NUTTX_QEMU
  {
    static const int16_t probe[2] = { 0x0800, -0x0800 };

    (void)sf2000_audio_write(&g_audio, probe, 1u);
    sf2000_retained_mark("nuttx-audio-dma", SF2000_RETAINED_KIND_BOOT,
                         SF2000_REG32(SF2000_AUDIO_I2S_BASE +
                                      SF2000_AUDIO_SND_DMA_SIZE));
    sf2000_retained_mark("nuttx-audio-i2s", SF2000_RETAINED_KIND_BOOT,
                         SF2000_REG32(SF2000_AUDIO_I2S_BASE +
                                      SF2000_AUDIO_SND_I2S_CTL));
    sf2000_audio_stop(&g_audio);
  }
#endif
  sf2000_backlight_disable();
  sf2000_retained_mark("nuttx-backlight-held",
                       SF2000_RETAINED_KIND_BOOT, 0u);
  sf2000_panel_prepare();
  sf2000_retained_mark("nuttx-device-variant", SF2000_RETAINED_KIND_BOOT,
                       (g_input.gb300 ? 2u : 1u) << 16 |
                       (sf2000_panel_gb300 ? 2u : 1u));

  if (sf2000_nuttx_frontend_init(&g_frontend, framebuffer,
                                 sf2000_present, NULL) == 0)
    {
      /* Do not spend startup time painting a temporary CPU-rendered frame.
       * The bootloader-owned scanout is used only for the hidden MCU GRAM
       * prime; the first visible NuttX frame is the explorer itself, drawn
       * after RGB ownership is stable. */
      sf2000_retained_raw_mark(0x30u, SF2000_RENDER_FRAMEBUFFER);
      sf2000_retained_mark("nuttx-framebuffer-ready", SF2000_RETAINED_KIND_BOOT,
                           SF2000_RENDER_FRAMEBUFFER);
      sf2000_retained_raw_mark(0x24u, SF2000_FRAMEBUFFER);
      sf2000_retained_mark("nuttx-panel-prime-begin",
                           SF2000_RETAINED_KIND_BOOT, SF2000_FRAMEBUFFER);
      sf2000_panel_push_frame(&scanout);
      sf2000_retained_mark("nuttx-panel-prime-done",
                           SF2000_RETAINED_KIND_BOOT, SF2000_FRAMEBUFFER);
      sf2000_panel_rgb_output_mux_enable();
      sf2000_vou_enable();
      sf2000_gma_submit();
      if (sf2000_gma_wait_latched() < 0)
        {
          return;
        }
      sf2000_panel_rgb_handoff();
      sf2000_panel_te_start();
      /* Re-ring after the panel ownership transition.  HC15xx latches the
       * descriptor at the doorbell edge; this also makes the first frame
       * deterministic when no TE edge has occurred yet. */
      sf2000_gma_submit();
      if (sf2000_gma_wait_latched() < 0)
        {
          return;
        }      /* Complete the panel's TE/RAMWR ownership conditioning before making
       * the scanout visible.  The explorer resolves its first directory before
       * its first present callback, so a successful panel boundary must expose
       * the primed frame before storage negotiation can stall. */
      if (sf2000_panel_condition_rgb() == 0)
        {
          sf2000_gma_live_scanout = 1;
          sf2000_backlight_enable();
          sf2000_retained_mark("nuttx-backlight-ready",
                               SF2000_RETAINED_KIND_BOOT, 1u);
          sf2000_retained_mark("nuttx-gma-live", SF2000_RETAINED_KIND_BOOT,
                               1u);
        }
      else
        {
          /* Do not illuminate a scanout whose ownership boundary was not
           * proven.  Preserve an explicit terminal marker so a timeout cannot
           * be confused with storage blocking before the first frame. */
          sf2000_retained_mark("nuttx-panel-display-fail",
                               SF2000_RETAINED_KIND_BOOT,
                               sf2000_panel_te_rearms);
        }
      /* The successful branch exposes a valid bootloader-owned scanout before
       * storage negotiation.  The first successful sf2000_present() still
       * publishes the normal verified GE frame and records
       * nuttx-backlight-on. */
      sf2000_retained_mark("nuttx-vou-final-ctrl",
                           SF2000_RETAINED_KIND_BOOT,
                           SF2000_REG32(SF2000_VOU_CTRL));
      sf2000_retained_mark("nuttx-vou-final-mode",
                           SF2000_RETAINED_KIND_BOOT,
                           SF2000_REG32(SF2000_VOU_MODE));
      sf2000_retained_mark("nuttx-rgb-source",
                           SF2000_RETAINED_KIND_BOOT,
                           SF2000_REG32(SF2000_SYSIO_RGB_SOURCE));
      sf2000_retained_mark("nuttx-rgb-src0",
                           SF2000_RETAINED_KIND_BOOT,
                           SF2000_REG32(SF2000_SYSIO_VIDEO_SRC0));
      sf2000_retained_mark("nuttx-rgb-src1",
                           SF2000_RETAINED_KIND_BOOT,
                           SF2000_REG32(SF2000_SYSIO_VIDEO_SRC1));
      sf2000_retained_mark("nuttx-rgb-src2",
                           SF2000_RETAINED_KIND_BOOT,
                           SF2000_REG32(SF2000_SYSIO_VIDEO_SRC2));
      sf2000_retained_mark("nuttx-rgb-pad-clock",
                           SF2000_RETAINED_KIND_BOOT,
                           SF2000_REG32(SF2000_PINMUX_L_BASE + 0x04u));
      sf2000_retained_mark("nuttx-rgb-pad-sync",
                           SF2000_RETAINED_KIND_BOOT,
                           SF2000_REG32(SF2000_PINMUX_L_BASE + 0x08u));
    }

  sf2000_retained_mark("nuttx-board-done", SF2000_RETAINED_KIND_BOOT, 1u);
}

int sf2000_nuttx_demo(int argc, char **argv)
{
#ifdef SF2000_NUTTX_BOOTLOADER
  (void)argc;
  (void)argv;
  sf2000_retained_mark("bootloader-demo-start", SF2000_RETAINED_KIND_BOOT,
                       1u);
  printf("sf2000-bootloader: file explorer application\n");
  sf2000_bootloader_run(&g_frontend, &g_input);
  return 0;
#else
#ifndef SF2000_NUTTX_LIBRETRO
  (void)argc;
  (void)argv;
  sf2000_retained_mark("nuttx-demo-start", SF2000_RETAINED_KIND_BOOT, 1u);
  printf("sf2000-nuttx: hello from NuttX\n");
  printf("sf2000-nuttx: file explorer application\n");
  sf2000_explorer_run(&g_frontend, &g_input);
  return 0;
#else
  struct sf2000_frontend_services services =
    {
      NULL,
      NULL,
      NULL,
      sf2000_frontend_audio_write,
      sf2000_frontend_input_state,
      sf2000_frontend_log,
      "/media/mmcblk0/unifrog",
      "/media/mmcblk0/unifrog_data/saves",
      sf2000_frontend_input_poll
    };
  struct sf2000_libretro_core core;

  (void)argc;
  (void)argv;
  sf2000_retained_mark("nuttx-demo-start", SF2000_RETAINED_KIND_BOOT, 1u);
  printf("sf2000-nuttx: hello from NuttX\n");
  printf("sf2000-nuttx: uart=0x%08x timer=0x%08x framebuffer=0x%08x\n",
         SF2000_UART1_PHYS, SF2000_TIMER5, SF2000_FRAMEBUFFER);

#ifdef SF2000_HAVE_LINKED_CORE
  char config[512];
  char content_path[256];
  size_t config_size;
  size_t content_size;
  size_t i;

  core = sf2000_frontend_linked_core();
  if (sf2000_libretro_session_init(&g_libretro_session, &g_frontend, core,
                                   services) == 0)
    {
      sf2000_retained_mark("nuttx-libretro-core-linked",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      printf("sf2000-nuttx: %s core linked\n", SF2000_CORE_NAME);

      memset(config, 0, sizeof(config));
      if (sf2000_storage_read_file(SF2000_BOOT_CONFIG_PATH, config,
                                   sizeof(config) - 1u, &config_size) == 0)
        {
          sf2000_retained_mark("nuttx-config-read",
                               SF2000_RETAINED_KIND_BOOT,
                               (uint32_t)config_size);
          config[config_size] = '\0';
          content_path[0] = '\0';
          for (i = 0; i < config_size; i++)
            {
              size_t start = i;
              size_t length;
              char quote = 0;

              if (i != 0 && config[i - 1u] != '\n')
                {
                  continue;
                }
              while (start < config_size &&
                     (config[start] == ' ' || config[start] == '\t'))
                {
                  start++;
                }
              if (strncmp(config + start, "content=", 8u) != 0)
                {
                  continue;
                }
              start += 8u;
              while (start < config_size &&
                     (config[start] == ' ' || config[start] == '\t'))
                {
                  start++;
                }
              if (start < config_size &&
                  (config[start] == '\'' || config[start] == '"'))
                {
                  quote = config[start++];
                }
              length = 0;
              while (start + length < config_size &&
                     config[start + length] != '\n' &&
                     config[start + length] != '\r' &&
                     config[start + length] != '#' &&
                     (quote == 0 || config[start + length] != quote))
                {
                  length++;
                }
              while (length != 0 &&
                     (config[start + length - 1u] == ' ' ||
                      config[start + length - 1u] == '\t'))
                {
                  length--;
                }
              if (length != 0 && length < sizeof(content_path))
                {
                  memcpy(content_path, config + start, length);
                  content_path[length] = '\0';
                }
              break;
            }

          if (content_path[0] != '\0')
            {
              g_content_data = malloc(SF2000_CONTENT_MAX_BYTES);
              if (g_content_data == NULL)
                {
                  sf2000_retained_mark("nuttx-content-alloc",
                                       SF2000_RETAINED_KIND_BOOT, 0u);
                  printf("sf2000-nuttx: content buffer allocation failed\n");
                }
              else if (sf2000_storage_read_file(content_path, g_content_data,
                                                SF2000_CONTENT_MAX_BYTES,
                                                &content_size) == 0 &&
                       content_size != 0u)
                {
                  struct retro_game_info game =
                    { content_path, g_content_data, content_size, NULL };

                  if (sf2000_libretro_session_load(&g_libretro_session,
                                                   &game) == 0)
                    {
                      sf2000_retained_mark("nuttx-libretro-content",
                                           SF2000_RETAINED_KIND_BOOT,
                                           (uint32_t)content_size);
                      printf("sf2000-nuttx: content loaded %s bytes=%u\n",
                             content_path, (unsigned int)content_size);
                    }
                  else
                    {
                      sf2000_retained_mark("nuttx-content-rejected",
                                           SF2000_RETAINED_KIND_BOOT,
                                           (uint32_t)content_size);
                      printf("sf2000-nuttx: core rejected %s\n",
                             content_path);
                      free(g_content_data);
                      g_content_data = NULL;
                    }
                }
              else
                {
                  sf2000_retained_mark("nuttx-content-unavailable",
                                       SF2000_RETAINED_KIND_BOOT, 0u);
                  printf("sf2000-nuttx: content unavailable %s\n",
                         content_path);
                  free(g_content_data);
                  g_content_data = NULL;
                }
            }
          else
            {
              sf2000_retained_mark("nuttx-config-no-content",
                                   SF2000_RETAINED_KIND_BOOT, 0u);
              printf("sf2000-nuttx: set content= in %s\n",
                     SF2000_BOOT_CONFIG_PATH);
            }
        }
      else
        {
          sf2000_retained_mark("nuttx-config-unavailable",
                               SF2000_RETAINED_KIND_BOOT, 0u);
          printf("sf2000-nuttx: no %s; core idle\n",
                 SF2000_BOOT_CONFIG_PATH);
        }
    }
  else
    {
      printf("sf2000-nuttx: %s core initialization failed\n",
             SF2000_CORE_NAME);
    }
#else
  struct retro_game_info game =
    { "nuttx-frontend-smoke.bin", NULL, 0, NULL };

  core = sf2000_frontend_smoke_core();
  if (sf2000_libretro_session_init(&g_libretro_session, &g_frontend, core,
                                   services) == 0 &&
      sf2000_libretro_session_load(&g_libretro_session, &game) == 0)
    {
      sf2000_retained_mark("nuttx-libretro-ready",
                           SF2000_RETAINED_KIND_BOOT, 1u);
      printf("sf2000-nuttx: libretro smoke core ready\n");
    }
  else
    {
      printf("sf2000-nuttx: libretro smoke core failed\n");
    }
#endif

  for (;;)
    {
      sf2000_watchdog_pet();
      if (g_libretro_session.game_loaded)
        {
          (void)sf2000_libretro_session_run(&g_libretro_session);
        }
      for (unsigned int tick = 0; tick < 16u; tick++)
        {
          sf2000_panel_service();
          up_mdelay(1);
        }
      if (g_libretro_session.game_loaded &&
          sf2000_libretro_session_frame_count(&g_libretro_session) != 0u &&
          (sf2000_libretro_session_frame_count(&g_libretro_session) % 60u) ==
          0u)
        {
          printf("sf2000-nuttx: alive frames=%lu audio-overruns=%u\n",
                 (unsigned long)sf2000_libretro_session_frame_count(
                   &g_libretro_session),
                 (unsigned int)sf2000_libretro_session_audio_overruns(
                   &g_libretro_session));
        }
    }
  return 0;
#endif
#endif
}
