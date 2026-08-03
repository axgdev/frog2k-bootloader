/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_EXPLORER_H
#define __BOARDS_MIPS_SF2000_SRC_EXPLORER_H

struct sf2000_input;
struct sf2000_nuttx_frontend;

/* Run the first native NuttX application.  It deliberately owns no libretro
 * state: selecting a file is observable and safe while the core launcher is
 * still being integrated. */
void sf2000_explorer_run(struct sf2000_nuttx_frontend *frontend,
                         struct sf2000_input *input);

#endif
