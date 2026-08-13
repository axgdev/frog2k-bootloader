/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_BOARD_H
#define __BOARDS_MIPS_SF2000_SRC_BOARD_H

#include <stddef.h>
#include <stdint.h>

void sf2000_boardinitialize(void);
void sf2000_panel_service(void);
void sf2000_display_handoff_idle(int is_linux);

void sf2000_delay_stop(void);

int sf2000_ge_initialize(void);
int sf2000_ge_copy_frame(void);
void sf2000_ge_handoff_reset(void);

struct sf2000_input;
struct sf2000_audio;

void sf2000_frontend_input_poll(void *context);
int16_t sf2000_frontend_input_state(void *context, unsigned int port,
                                    unsigned int device, unsigned int index,
                                    unsigned int id);
size_t sf2000_frontend_audio_write(void *context,
                                   const int16_t *samples, size_t frames);

#endif
