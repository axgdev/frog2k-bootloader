/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_SF2000_SDIO_H
#define __BOARDS_MIPS_SF2000_SRC_SF2000_SDIO_H

#include <stdint.h>

int sf2000_sdio_read(uint8_t drive, void *buffer, uint32_t sector,
                     uint32_t count);

int sf2000_sdio_write(uint8_t drive, const void *buffer, uint32_t sector,
                      uint32_t count);

int sf2000_sdio_reinitialize(void);

void sf2000_sdio_handoff_reset(int is_linux);

#endif
