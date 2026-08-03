/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __ARCH_MIPS_SRC_SF2000_INCLUDE_IRQ_H
#define __ARCH_MIPS_SRC_SF2000_INCLUDE_IRQ_H

#include <stdint.h>
#include <nuttx/config.h>
#include <arch/chip/chip.h>

#define IRQ_SWINT0             0
#define IRQ_SWINT1             1
#define SF2000_IRQ_EIRQ3       SF2000_EIRQ3_LINE
#define NR_IRQS                96

#endif
