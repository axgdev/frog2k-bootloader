/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_INPUT_H
#define __BOARDS_MIPS_SF2000_SRC_INPUT_H

#include <stdint.h>

struct sf2000_input
{
  uint32_t keys;
  uint32_t sf2000_and;
  uint32_t sf2000_or;
  uint32_t gb300_and;
  uint32_t gb300_or;
  uint32_t gpio_l_input;
  uint32_t gpio_r_input;
  uint8_t sf2000_score;
  uint8_t gb300_score;
  uint8_t gb300;
  uint8_t reserved;
};

void sf2000_input_initialize(struct sf2000_input *input);
void sf2000_input_handoff_reset(void);
void sf2000_input_handoff_release_panel(void);
void sf2000_input_poll(struct sf2000_input *input);
uint32_t sf2000_input_buttons(const struct sf2000_input *input);
int16_t sf2000_input_state(const struct sf2000_input *input,
                           unsigned int port, unsigned int device,
                           unsigned int index, unsigned int id);

#endif
