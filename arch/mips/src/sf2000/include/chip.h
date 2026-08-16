/* SPDX-License-Identifier: Apache-2.0 */

#ifndef __ARCH_MIPS_SRC_SF2000_INCLUDE_CHIP_H
#define __ARCH_MIPS_SRC_SF2000_INCLUDE_CHIP_H

#include <nuttx/config.h>

/* The HC15xx peripheral bus is physical.  NuttX runs from KSEG0 and must
 * use KSEG1 for uncached device access. */

#define SF2000_KSEG1(addr)       ((uintptr_t)(addr) | 0xa0000000u)
#define SF2000_REG8(addr)        (*(volatile uint8_t *)SF2000_KSEG1(addr))
#define SF2000_REG16(addr)       (*(volatile uint16_t *)SF2000_KSEG1(addr))
#define SF2000_REG32(addr)       (*(volatile uint32_t *)SF2000_KSEG1(addr))

#define SF2000_UART1_PHYS       0x18818600u

#define SF2000_GPIO_R_OUT       0x188000f4u
#define SF2000_GPIO_R_DIR       0x188000f8u
#define SF2000_PINMUX_R05_WORD  0x188004e4u
#define SF2000_BACKLIGHT_BIT    (1u << 5)

#define SF2000_PWM_BASE         0x18818410u
#define SF2000_PWM_CLK_CTRL     (SF2000_PWM_BASE + 0x00u)
#define SF2000_PWM2_COUNTER     (SF2000_PWM_BASE + 0x14u)
#define SF2000_PWM2_CONTROL     (SF2000_PWM_BASE + 0x18u)
#define SF2000_PWM_CLK_ENABLE   (1u << 30)
#define SF2000_PWM_ENABLE       (1u << 31)
#define SF2000_PWM_CHANNEL_ENABLE (1u << 7)
#define SF2000_PWM_CHANNEL_DEFAULT 0x00000090u
#define SF2000_PWM_CLOCK_DEFAULT   0xc0010000u
#define SF2000_PWM_COUNTER_DEFAULT 0x05470547u

#define SF2000_IRQ_STATUS1      0x18800030u
#define SF2000_IRQ_STATUS2      0x18800034u
#define SF2000_IRQ_ENABLE1      0x18800038u
#define SF2000_IRQ_ENABLE2      0x1880003cu
#define SF2000_EIRQ3_LINE       3

#define SF2000_TIMER_BASE       0x18818a00u
#define SF2000_TIMER_STEP       0x10u
#define SF2000_TIMER5           (SF2000_TIMER_BASE + 5 * SF2000_TIMER_STEP)
#define SF2000_TIMER5_IRQ       22
#define SF2000_TIMER_CTRL_EN    (1u << 2)
#define SF2000_TIMER_CTRL_INT   (1u << 3)
#define SF2000_TIMER_CTRL_IEN   (1u << 4)
#define SF2000_TIMER_HZ         1000000u

/* HC15xx SD/MMC host.  The stock loader leaves the card selected and the
 * host clocked; NuttX owns subsequent bounded DMA transactions directly. */
#define SF2000_SDIO_BASE        0x1884c000u
#define SF2000_SDIO_RESP_CTRL   (SF2000_SDIO_BASE + 0x00u)
#define SF2000_SDIO_STATUS      (SF2000_SDIO_BASE + 0x01u)
#define SF2000_SDIO_COMMAND     (SF2000_SDIO_BASE + 0x02u)
#define SF2000_SDIO_ARGUMENT    (SF2000_SDIO_BASE + 0x04u)
#define SF2000_SDIO_BLOCK_SIZE  (SF2000_SDIO_BASE + 0x08u)
#define SF2000_SDIO_BLOCK_COUNT (SF2000_SDIO_BASE + 0x0au)
#define SF2000_SDIO_BUS_WIDTH   (SF2000_SDIO_BASE + 0x0bu)
#define SF2000_SDIO_PIO_CTRL    (SF2000_SDIO_BASE + 0x0eu)
#define SF2000_SDIO_DMA_RD_ADDR (SF2000_SDIO_BASE + 0x20u)
#define SF2000_SDIO_DMA_WR_ADDR (SF2000_SDIO_BASE + 0x24u)
#define SF2000_SDIO_DMA_RD_LEN  (SF2000_SDIO_BASE + 0x28u)
#define SF2000_SDIO_DMA_WR_LEN  (SF2000_SDIO_BASE + 0x2cu)
#define SF2000_SDIO_DMA_CTRL    (SF2000_SDIO_BASE + 0x30u)
#define SF2000_SDIO_CLKDIV_HI   (SF2000_SDIO_BASE + 0x34u)
#define SF2000_SDIO_COUNT_HI    (SF2000_SDIO_BASE + 0x36u)
#define SF2000_SDIO_TIMING      (SF2000_SDIO_BASE + 0x50u)
#define SF2000_SDIO_RESET_GATE  0x18800084u
#define SF2000_SDIO_RESET_BIT   (1u << 18)

/* System-side HC15xx SDIO ownership contract.  These are separate from the
 * host window above: the native NuttX reader enables the clock, pads, voltage
 * and reset state itself instead of inheriting the stock loader's state. */
#define SF2000_SDIO_SYS_SFCLK    0x1880007cu
#define SF2000_SDIO_SYS_MISC     0x18800094u
#define SF2000_SDIO_SYS_IOVOLT   0x18800184u
#define SF2000_SDIO_SYS_GATE0    0x18800060u
#define SF2000_SDIO_SYS_PINMUX   0x188004a0u
#define SF2000_SDIO_SYS_GATE_BIT 1u
#define SF2000_SDIO_SYS_CLK_MASK (3u << 20)
#define SF2000_SDIO_SYS_CLK_198  (3u << 20)

/* HC15xx WDT0.  The stock loader and Linux port use the same counter and
 * configuration byte.  The counter advances at 27 MHz / 128 and a write to
 * COUNT while CONF is enabled reloads the watchdog. */
#define SF2000_WDT_COUNT        0x18818500u
#define SF2000_WDT_CONF         0x18818504u
#define SF2000_WDT_CONF_ENABLE  0x26u
#define SF2000_WDT_RUNTIME_USEC 8000000u
#define SF2000_WDT_STORAGE_USEC 2000000u
#define SF2000_WDT_TICKS(usec)  (((usec) * 27u) / 128u)
#define SF2000_WDT_RUNTIME_COUNT \
  (0u - SF2000_WDT_TICKS(SF2000_WDT_RUNTIME_USEC))
#define SF2000_WDT_STORAGE_COUNT \
  (0u - SF2000_WDT_TICKS(SF2000_WDT_STORAGE_USEC))
#define SF2000_FRAMEBUFFER      0x00f10000u
#define SF2000_RENDER_FRAMEBUFFER 0x00fa8000u
#define SF2000_FRAMEBUFFER_W    320
#define SF2000_FRAMEBUFFER_H    240
#define SF2000_FRAMEBUFFER_STRIDE 640

/* The vendor GE driver obtains a coherent 0x3c000-byte command arena.  The
 * NuttX image ends at 0x00f00000 and the GMA arena occupies the following
 * megabyte, so keep the GE arena immediately above it.  Both surfaces and
 * this queue are accessed through KSEG1 and are therefore uncached. */
#define SF2000_GE_QUEUE_PHYS    0x01000000u
#define SF2000_GE_QUEUE_BYTES   0x0003c000u
#define SF2000_GE_CONTEXT_BYTES ((8u + 256u) * sizeof(uint32_t))
#define SF2000_GE_QUEUE_MIN     \
  (SF2000_GE_QUEUE_PHYS + SF2000_GE_CONTEXT_BYTES)
#define SF2000_GE_QUEUE_MAX     \
  (SF2000_GE_QUEUE_PHYS + SF2000_GE_QUEUE_BYTES)
#define SF2000_GE_SYS_CLOCK     0x1880007cu
#define SF2000_GE_SYS_CLOCK_MASK (3u << 18)
#define SF2000_GE_SYS_CLOCK_198 (0u << 18)
#define SF2000_GE_SYS_CLOCK_148 (1u << 18)
#define SF2000_GE_SYS_CLOCK_225 (2u << 18)
#define SF2000_GE_SYS_CLOCK_238 (3u << 18)
#define SF2000_GE_MMIO          0x18806000u
#define SF2000_GE_CTRL          (SF2000_GE_MMIO + 0x00u)
#define SF2000_GE_START         (SF2000_GE_MMIO + 0x04u)
#define SF2000_GE_STATUS        (SF2000_GE_MMIO + 0x08u)
#define SF2000_GE_HQ_FIRST      (SF2000_GE_MMIO + 0x10u)
#define SF2000_GE_HQ_LAST       (SF2000_GE_MMIO + 0x14u)
#define SF2000_GE_STATUS_DONE   (1u << 0)
#define SF2000_GE_STATUS_BUSY   (1u << 31)

#define SF2000_GMA_RAM          0x00f00000u
#define SF2000_GMA_DESCRIPTOR   SF2000_GMA_RAM
#define SF2000_GMA_DESCRIPTOR_STRIDE 0x00000280u
#define SF2000_GMA_DESCRIPTOR_SLOTS 2u
#define SF2000_GMA_MMIO         0x18808000u
#define SF2000_GMA_CTL          (SF2000_GMA_MMIO + 0x300u)
#define SF2000_GMA_DMBA         (SF2000_GMA_MMIO + 0x304u)
#define SF2000_GMA_CTL_HW       (SF2000_GMA_MMIO + 0xb00u)
#define SF2000_GMA_DMBA_HW      (SF2000_GMA_MMIO + 0xb04u)
#define SF2000_GMA_K            (SF2000_GMA_MMIO + 0x308u)
#define SF2000_GMA_MASK         (SF2000_GMA_MMIO + 0x350u)
#define SF2000_GMA_LINEBUF      (SF2000_GMA_MMIO + 0x3b8u)
#define SF2000_GMA_CTL_ALT      (SF2000_GMA_MMIO + 0x380u)
#define SF2000_GMA_DMBA_ALT     (SF2000_GMA_MMIO + 0x384u)
#define SF2000_GMA_K_ALT        (SF2000_GMA_MMIO + 0x388u)
#define SF2000_GMA_MASK_ALT     (SF2000_GMA_MMIO + 0x3d0u)
#define SF2000_SYSIO_CLOCK_GATE 0x18800094u
#define SF2000_SYSIO_CLOCK_CTRL 0x18800078u
#define SF2000_SYSIO_RGB_SOURCE 0x188003c8u
#define SF2000_SYSIO_CLOCK_GATE1 0x18800064u
#define SF2000_SYSIO_LCD_SETUP 0x18800094u
#define SF2000_SYSIO_VIDEO_SRC0 0x18800444u
#define SF2000_SYSIO_VIDEO_SRC1 0x18800448u
#define SF2000_SYSIO_VIDEO_SRC2 0x1880044cu
#define SF2000_PINMUX_L_BASE 0x188004a0u
#define SF2000_PINMUX_B_BASE 0x188004c0u
#define SF2000_PINMUX_R_BASE 0x188004e0u
#define SF2000_PINMUX_T_BASE 0x18800500u
#define SF2000_GPIO_L_BASE 0x18800044u
#define SF2000_GPIO_INTERRUPT_ENABLE 0x00u
#define SF2000_GPIO_RISING_ENABLE 0x04u
#define SF2000_GPIO_FALLING_ENABLE 0x08u
#define SF2000_GPIO_B_BASE 0x188000c4u
#define SF2000_GPIO_R_BASE 0x188000e4u
#define SF2000_GPIO_T_BASE 0x18800344u
#define SF2000_GPIO_OUTPUT 0x10u
#define SF2000_GPIO_DIRECTION 0x14u
#define SF2000_GPIO_INTERRUPT_STATUS 0x18u
#define SF2000_AUDIO_I2S_BASE 0x1880a000u
#define SF2000_AUDIO_DAC_BASE 0x1880b000u
#define SF2000_AUDIO_SYS_PLL 0x18800148u
#define SF2000_AUDIO_SYS_APLL_RESET 0x18800080u
#define SF2000_AUDIO_SYS_GATE 0x18800154u
#define SF2000_AUDIO_SND_CTL04 0x04u
#define SF2000_AUDIO_SND_CTL08 0x08u
#define SF2000_AUDIO_SND_CTL0C 0x0cu
#define SF2000_AUDIO_SND_DMA_BASE 0x30u
#define SF2000_AUDIO_SND_DMA_SIZE 0x34u
#define SF2000_AUDIO_SND_DMA_POS 0x38u
#define SF2000_AUDIO_SND_I2S_CTL 0x3cu
#define SF2000_AUDIO_SND_CTL50 0x50u
#define SF2000_AUDIO_SND_PERIOD 0x5cu
#define SF2000_AUDIO_SND_FADE 0x90u
#define SF2000_VOU_BASE         SF2000_GMA_MMIO
#define SF2000_VOU_MODE         (SF2000_VOU_BASE + 0x000u)
#define SF2000_VOU_TIMING0      (SF2000_VOU_BASE + 0x004u)
#define SF2000_VOU_TIMING2      (SF2000_VOU_BASE + 0x00cu)
#define SF2000_VOU_TIMING3      (SF2000_VOU_BASE + 0x080u)
#define SF2000_VOU_CTRL         (SF2000_VOU_BASE + 0x084u)
#define SF2000_VOU_VPO_CTRL     (SF2000_VOU_BASE + 0x190u)
#define SF2000_VOU_VPO_PHASE    (SF2000_VOU_BASE + 0x194u)
#define SF2000_VOU_VPO_COEF     (SF2000_VOU_BASE + 0x198u)
#define SF2000_VOU_VPO_FORMAT   (SF2000_VOU_BASE + 0x19cu)
#define SF2000_VOU_VPO_WIDTH    (SF2000_VOU_BASE + 0x1b8u)
#define SF2000_VOU_VPO_AUX      (SF2000_VOU_BASE + 0x1dcu)
#define SF2000_VOU_RGB_ENABLE   (SF2000_VOU_BASE + 0x1ecu)

#define CHIP_SF2000             1
#define CHIP_NPORTS             0

#endif
