/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_BOOTLOADER_H
#define __BOARDS_MIPS_SF2000_SRC_BOOTLOADER_H

struct sf2000_input;
struct sf2000_nuttx_frontend;

/* Run the boot menu and native browser.  ASD containers and raw images are
 * staged in high RAM and handed off directly without rewriting the card. */
void sf2000_bootloader_run(struct sf2000_nuttx_frontend *frontend,
                           struct sf2000_input *input);

#endif
