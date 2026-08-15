/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __BOARDS_MIPS_SF2000_SRC_WATCHDOG_H
#define __BOARDS_MIPS_SF2000_SRC_WATCHDOG_H

#include <stdint.h>

void sf2000_watchdog_initialize(void);
void sf2000_watchdog_pet(void);
void sf2000_watchdog_stop(void);
void sf2000_watchdog_handoff_stop(void);
void sf2000_watchdog_recovery_arm(void);
void sf2000_watchdog_storage_begin(uint32_t sector);
void sf2000_watchdog_storage_end(uint32_t sector, int result);
void sf2000_watchdog_storage_tick(void);

#endif
