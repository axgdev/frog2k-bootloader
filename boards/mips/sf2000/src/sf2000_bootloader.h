/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_BOOTLOADER_H
#define __BOARDS_MIPS_SF2000_SRC_BOOTLOADER_H

struct sf2000_input;
struct sf2000_nuttx_frontend;

/* Run the boot menu and native browser.  ASD containers and raw images are
 * staged in high RAM and handed off directly without rewriting the card. */
void sf2000_bootloader_run(struct sf2000_nuttx_frontend *frontend,
                           struct sf2000_input *input);

/* delay=0 instant boot: called from board init BEFORE any display/GE/audio
 * bring-up.  Reads boot.cfg; when the configured delay is 0, the first entry
 * is a recognized OS and no button is held, the default image is booted
 * immediately and this never returns.  Returns nonzero when the caller
 * should continue the normal display init + menu flow (no config, nonzero
 * delay, held button, or a failed handoff). */
int sf2000_boot_try_instant(struct sf2000_input *input);

#endif
