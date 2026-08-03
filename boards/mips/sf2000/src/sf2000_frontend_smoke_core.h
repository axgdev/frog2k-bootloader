/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_FRONTEND_SMOKE_CORE_H
#define __BOARDS_MIPS_SF2000_SRC_FRONTEND_SMOKE_CORE_H

#include "sf2000_nuttx_frontend.h"

/* A tiny statically linked core used to validate the complete NuttX host
 * boundary before a real emulator archive is selected.  It is intentionally
 * a libretro core, not a second rendering path: QEMU and the physical board
 * therefore exercise exactly the same video/audio/input callbacks that a
 * real core will use. */
struct sf2000_libretro_core sf2000_frontend_smoke_core(void);

#endif
