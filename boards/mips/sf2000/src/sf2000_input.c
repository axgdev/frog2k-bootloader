/* SPDX-License-Identifier: Apache-2.0 */

#include "sf2000_input.h"
#include "libretro_min.h"

#include <nuttx/arch.h>
#include <stdint.h>

#include "sf2000_board.h"
#include <arch/chip/chip.h>
#include <arch/chip/retained.h>

#define SF2000_GPIO_INPUT 0x0cu
#define SF2000_PIN_L23    23u
#define SF2000_PIN_L24    24u
#define SF2000_PIN_L25    25u
#define SF2000_PIN_L26    26u
#define SF2000_PIN_L27    27u
#define SF2000_PIN_R07    7u
#define SF2000_PANEL_L_DIRECTION_MASK 0x000004feu
#define SF2000_PANEL_T_DIRECTION_MASK 0x00007e7fu
#define SF2000_KEY_COUNT  12u
#define SF2000_KEY_BITS   16u
#define SF2000_DETECT_POLLS 3u

/* The physical order is R,Y,X,L,A,B,SELECT,START,UP,DOWN,LEFT,RIGHT. */
static const uint8_t g_button_to_retro[SF2000_KEY_COUNT] =
  { 11u, 1u, 9u, 10u, 8u, 0u, 2u, 3u, 4u, 5u, 6u, 7u };

static const uint8_t g_gb300_shift_to_stock[SF2000_KEY_BITS] =
  { 15u, 11u, 10u, 12u, 13u, 14u, 0u, 3u,
    4u, 6u, 7u, 5u, 1u, 2u, 8u, 9u };

static const uint8_t g_stock_to_button[SF2000_KEY_BITS] =
  { 5u, 11u, 0xffu, 6u, 7u, 10u, 8u, 9u,
    0xffu, 0xffu, 1u, 0u, 2u, 3u, 4u, 0xffu };

static uint32_t gpio_base(unsigned int pin)
{
  if (pin < 32u)
    {
      return SF2000_GPIO_L_BASE;
    }
  if (pin < 64u)
    {
      return SF2000_GPIO_B_BASE;
    }
  if (pin < 96u)
    {
      return SF2000_GPIO_R_BASE;
    }
  return SF2000_GPIO_T_BASE;
}

static uint32_t pinmux_address(unsigned int pin)
{
  if (pin < 32u)
    {
      return SF2000_PINMUX_L_BASE + pin;
    }
  if (pin < 64u)
    {
      return SF2000_PINMUX_B_BASE + pin - 32u;
    }
  if (pin < 96u)
    {
      return SF2000_PINMUX_R_BASE + pin - 64u;
    }
  return SF2000_PINMUX_T_BASE + pin - 96u;
}

static void pin_gpio(unsigned int pin, int output)
{
  uint32_t base = gpio_base(pin);
  uint32_t bit = 1u << (pin & 31u);
  uint32_t address = pinmux_address(pin);
  uint32_t aligned = address & ~3u;
  unsigned int shift = (address & 3u) * 8u;
  uint32_t value = SF2000_REG32(aligned);

  value &= ~(0xffu << shift);
  SF2000_REG32(aligned) = value;
  value = SF2000_REG32(base + SF2000_GPIO_DIRECTION);
  if (output)
    {
      value |= bit;
    }
  else
    {
      value &= ~bit;
    }
  SF2000_REG32(base + SF2000_GPIO_DIRECTION) = value;
}

static void gpio_set(unsigned int pin, int high)
{
  uint32_t base = gpio_base(pin);
  uint32_t bit = 1u << (pin & 31u);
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

static int gpio_get(unsigned int pin)
{
  uint32_t base = gpio_base(pin);

  return (SF2000_REG32(base + SF2000_GPIO_INPUT) >> (pin & 31u)) & 1u;
}

static uint32_t scan_sf2000(void)
{
  uint32_t result = 0;
  unsigned int i;

  pin_gpio(SF2000_PIN_L24, 1);
  gpio_set(SF2000_PIN_L24, 1);
  pin_gpio(SF2000_PIN_L23, 1);
  gpio_set(SF2000_PIN_L23, 0);
  up_udelay(20);
  pin_gpio(SF2000_PIN_L23, 0);
  up_udelay(20);

  for (i = 0; i < SF2000_KEY_COUNT; i++)
    {
      if (!gpio_get(SF2000_PIN_L23))
        {
          result |= 1u << i;
        }
      gpio_set(SF2000_PIN_L24, 0);
      up_udelay(10);
      gpio_set(SF2000_PIN_L24, 1);
      up_udelay(10);
    }
  return result;
}

static uint32_t scan_gb300(void)
{
  uint32_t result = 0;
  unsigned int i;

  pin_gpio(SF2000_PIN_L26, 1);
  pin_gpio(SF2000_PIN_L27, 1);
  pin_gpio(SF2000_PIN_L25, 1);
  gpio_set(SF2000_PIN_L27, 0);
  gpio_set(SF2000_PIN_L25, 0);
  gpio_set(SF2000_PIN_L26, 0);
  up_udelay(20);
  pin_gpio(SF2000_PIN_L27, 0);
  pin_gpio(SF2000_PIN_L25, 0);
  up_udelay(20);

  for (i = 0; i < SF2000_KEY_BITS; i++)
    {
      if (!gpio_get(SF2000_PIN_L27) || !gpio_get(SF2000_PIN_L25))
        {
          result |= 1u << g_gb300_shift_to_stock[i];
        }
      gpio_set(SF2000_PIN_L26, 0);
      up_udelay(10);
      gpio_set(SF2000_PIN_L26, 1);
      up_udelay(10);
    }
  return result;
}

static uint32_t normalize_buttons(uint32_t raw)
{
  uint32_t keys = 0;
  unsigned int i;

  for (i = 0; i < SF2000_KEY_COUNT; i++)
    {
      if ((raw & (1u << i)) != 0)
        {
          keys |= 1u << g_button_to_retro[i];
        }
    }
  return keys;
}

static uint32_t normalize_gb300(uint32_t raw)
{
  uint32_t keys = 0;
  unsigned int bit;

  for (bit = 0; bit < SF2000_KEY_BITS; bit++)
    {
      uint8_t button = g_stock_to_button[bit];

      if (button != 0xffu && (raw & (1u << bit)) != 0)
        {
          keys |= 1u << g_button_to_retro[button];
        }
    }
  return keys;
}

void sf2000_input_initialize(struct sf2000_input *input)
{
  unsigned int i;

  if (input == NULL)
    {
      return;
    }
  input->keys = 0;
  input->gpio_l_input =
    SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_INPUT);
  input->gpio_r_input =
    SF2000_REG32(SF2000_GPIO_R_BASE + SF2000_GPIO_INPUT);
  input->sf2000_and = (1u << SF2000_KEY_COUNT) - 1u;
  input->sf2000_or = 0;
  input->gb300_and = (1u << SF2000_KEY_BITS) - 1u;
  input->gb300_or = 0;
  input->sf2000_score = 0;
  input->gb300_score = 0;

  /* A panel ID cannot identify a screen-swapped unit.  Probe both physical
   * keypad buses before assigning their pins, using the same three-sample
   * fingerprint as the Linux frontend and MuFrog fastboot. */
  for (i = 0; i < SF2000_DETECT_POLLS; i++)
    {
      uint32_t raw = scan_sf2000();

      input->sf2000_and &= raw;
      input->sf2000_or |= raw;
    }
  for (i = 0; i < SF2000_DETECT_POLLS; i++)
    {
      uint32_t raw = scan_gb300();

      input->gb300_and &= raw;
      input->gb300_or |= raw;
    }

  if (input->gb300_and == ((1u << SF2000_KEY_BITS) - 1u) &&
      input->gb300_or == ((1u << SF2000_KEY_BITS) - 1u))
    {
      input->sf2000_score += 2u;
    }
  else if (input->gb300_and == 0u && input->gb300_or == 0u)
    {
      input->gb300_score += 2u;
    }
  else if (input->gb300_or != ((1u << SF2000_KEY_BITS) - 1u))
    {
      input->gb300_score++;
    }

  if ((input->gpio_l_input & (1u << SF2000_PIN_L27)) != 0u)
    {
      input->gb300_score++;
    }
  else
    {
      input->sf2000_score++;
    }
  if ((input->gpio_r_input & (1u << SF2000_PIN_R07)) != 0u)
    {
      input->sf2000_score++;
    }
  else
    {
      input->gb300_score++;
    }

  input->gb300 = input->gb300_score >= 2u &&
                 input->gb300_score >= input->sf2000_score + 2u;
  pin_gpio(SF2000_PIN_L23, 0);
  pin_gpio(SF2000_PIN_L24, 1);
  pin_gpio(SF2000_PIN_L25, 0);
  pin_gpio(SF2000_PIN_L26, 1);
  pin_gpio(SF2000_PIN_L27, 0);
}

void sf2000_input_handoff_reset(void)
{
  uint32_t direction;
  uint32_t output;

  /* L24 is the SF2000 keypad clock.  NuttX leaves it as a high output after
   * its last scan, while the vendor/Linux boot path starts with that line
   * released.  Drive it low before changing direction so the handoff cannot
   * leave a live clock edge or a high output latch behind.  Do not reset the
   * whole GPIO bank: L23/L25/L26/L27 have board-specific input-scan roles. */
  direction = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_DIRECTION);
  output = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_OUTPUT);
  sf2000_retained_mark("nuttx-input-handoff-before-dir",
                       SF2000_RETAINED_KIND_BOOT, direction);
  sf2000_retained_mark("nuttx-input-handoff-before-out",
                       SF2000_RETAINED_KIND_BOOT, output);

  gpio_set(SF2000_PIN_L24, 0);
  pin_gpio(SF2000_PIN_L24, 0);

  direction = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_DIRECTION);
  output = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_OUTPUT);
  sf2000_retained_mark("nuttx-input-handoff-reset-dir",
                       SF2000_RETAINED_KIND_BOOT, direction);
  sf2000_retained_mark("nuttx-input-handoff-reset-out",
                       SF2000_RETAINED_KIND_BOOT, output);
  /* A compact machine-checkable postcondition: bit 0 means L24 is still an
   * output, bit 1 means its output latch is still high. */
  sf2000_retained_mark("nuttx-input-handoff-post",
                       SF2000_RETAINED_KIND_BOOT,
                       ((direction & (1u << SF2000_PIN_L24)) != 0u ? 1u : 0u) |
                       ((output & (1u << SF2000_PIN_L24)) != 0u ? 2u : 0u));
}

void sf2000_input_handoff_release_panel(void)
{
  uint32_t ldirection;
  uint32_t tdirection;
  uint32_t loutput;
  uint32_t toutput;
  unsigned int pin;

  /* Linux starts its panel probe with the MCU bus pins released: compared
   * with direct vendor boot, the only remaining run-125 difference was
   * GPIO-L 0x000004fe and GPIO-T 0x00007e7f.  Release exactly those panel
   * control/data pins (the complete observed L01-L10 delta), preserving L00,
   * keypad, backlight, and unrelated GPIO
   * ownership.  Pull the outputs low before making them inputs, so there is
   * no high-to-floating handoff edge on the shared panel bus. */
  ldirection = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_DIRECTION);
  tdirection = SF2000_REG32(SF2000_GPIO_T_BASE + SF2000_GPIO_DIRECTION);
  loutput = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_OUTPUT);
  toutput = SF2000_REG32(SF2000_GPIO_T_BASE + SF2000_GPIO_OUTPUT);
  sf2000_retained_mark("nuttx-panel-handoff-before-l-dir",
                       SF2000_RETAINED_KIND_BOOT, ldirection);
  sf2000_retained_mark("nuttx-panel-handoff-before-t-dir",
                       SF2000_RETAINED_KIND_BOOT, tdirection);
  sf2000_retained_mark("nuttx-panel-handoff-before-l-out",
                       SF2000_RETAINED_KIND_BOOT, loutput);
  sf2000_retained_mark("nuttx-panel-handoff-before-t-out",
                       SF2000_RETAINED_KIND_BOOT, toutput);

  /*
   * Park the shared bus as a quiet, driven idle instead of disconnecting it.
   * The previous release changed L07 (DOTCLK), RGB data, and sync/control
   * pads to GPIO inputs.  That left the rotated panel's column/data axis
   * floating during the loader-to-Linux interval; a 2 ms VOU delay cannot
   * repair the resulting electrical state.  Linux will explicitly retake
   * these pads, so keep them GPIO-owned but driven at a benign level until
   * that happens.  The latches are cleared before direction changes to avoid
   * a high-to-low edge on the shared bus.
   */
  loutput &= ~SF2000_PANEL_L_DIRECTION_MASK;
  toutput &= ~SF2000_PANEL_T_DIRECTION_MASK;
  /* Park inactive strobes high, deassert panel reset, and keep DOTCLK/data
   * low. L08 is TE (panel output), so its latch is irrelevant while it is
   * left as an input below. */
  loutput |= (1u << 1) | (1u << 10);
  toutput |= (1u << 0) | (1u << 1);
  SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_OUTPUT) = loutput;
  SF2000_REG32(SF2000_GPIO_T_BASE + SF2000_GPIO_OUTPUT) = toutput;

  for (pin = 1u; pin <= 7u; pin++)
    {
      pin_gpio(pin, 1);
    }
  pin_gpio(8u, 0); /* L08: panel TE input */
  for (pin = 9u; pin <= 10u; pin++)
    {
      pin_gpio(pin, 1);
    }
  for (pin = 0u; pin <= 6u; pin++)
    {
      pin_gpio(96u + pin, 1);
    }
  for (pin = 9u; pin <= 14u; pin++)
    {
      pin_gpio(96u + pin, 1);
    }

  ldirection = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_DIRECTION);
  tdirection = SF2000_REG32(SF2000_GPIO_T_BASE + SF2000_GPIO_DIRECTION);
  loutput = SF2000_REG32(SF2000_GPIO_L_BASE + SF2000_GPIO_OUTPUT);
  toutput = SF2000_REG32(SF2000_GPIO_T_BASE + SF2000_GPIO_OUTPUT);
  sf2000_retained_mark("nuttx-panel-handoff-reset-l-dir",
                       SF2000_RETAINED_KIND_BOOT, ldirection);
  sf2000_retained_mark("nuttx-panel-handoff-reset-t-dir",
                       SF2000_RETAINED_KIND_BOOT, tdirection);
  sf2000_retained_mark("nuttx-panel-handoff-reset-l-out",
                       SF2000_RETAINED_KIND_BOOT, loutput);
  sf2000_retained_mark("nuttx-panel-handoff-reset-t-out",
                       SF2000_RETAINED_KIND_BOOT, toutput);
  /* Low 16 bits report residual L direction bits; high 16 bits report
   * residual T direction bits.  L08 deliberately remains set because TE is
   * a panel output and must stay an input; all RGB/data/control pads are
   * driven outputs and reset is deasserted high. */
  sf2000_retained_mark("nuttx-panel-handoff-post",
                       SF2000_RETAINED_KIND_BOOT,
                       (ldirection & SF2000_PANEL_L_DIRECTION_MASK) |
                       ((tdirection & SF2000_PANEL_T_DIRECTION_MASK) << 16));
  sf2000_retained_mark("nuttx-panel-handoff-latch-post",
                       SF2000_RETAINED_KIND_BOOT,
                       (loutput & SF2000_PANEL_L_DIRECTION_MASK) |
                       ((toutput & SF2000_PANEL_T_DIRECTION_MASK) << 16));
  /* Unique provenance marker for the physical test image.  The generic
   * -dirty loader tag cannot identify which uncommitted handoff source was
   * installed; this marker identifies the defined parked-bus contract. */
  sf2000_retained_mark("nuttx-panel-handoff-parked-v1",
                       SF2000_RETAINED_KIND_BOOT, 0x00010001u);
  sf2000_retained_mark("nuttx-panel-handoff-te-post",
                       SF2000_RETAINED_KIND_BOOT,
                       (ldirection >> 8) & 1u);
}

void sf2000_input_poll(struct sf2000_input *input)
{
  uint32_t keys;

  if (input == NULL)
    {
      return;
    }
  keys = input->gb300 ? normalize_gb300(scan_gb300()) :
                        normalize_buttons(scan_sf2000());
  if (keys != input->keys)
    {
      input->keys = keys;
      sf2000_retained_mark("nuttx-input-state", SF2000_RETAINED_KIND_BOOT,
                           keys);
    }
}

uint32_t sf2000_input_buttons(const struct sf2000_input *input)
{
  return input != NULL ? input->keys : 0u;
}

int16_t sf2000_input_state(const struct sf2000_input *input,
                           unsigned int port, unsigned int device,
                           unsigned int index, unsigned int id)
{
  (void)index;
  if (input == NULL || port != 0u || device != RETRO_DEVICE_JOYPAD ||
      id >= 32u)
    {
      return 0;
    }
  return (input->keys & (1u << id)) != 0;
}
