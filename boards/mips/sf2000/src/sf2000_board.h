/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_BOARD_H
#define __BOARDS_MIPS_SF2000_SRC_BOARD_H

#include <stddef.h>
#include <stdint.h>

void sf2000_boardinitialize(void);
void sf2000_panel_service(void);
void sf2000_display_handoff_idle(int is_linux);

int sf2000_ge_initialize(void);
int sf2000_ge_copy_frame(void);
void sf2000_ge_handoff_reset(void);

#endif
