/* SPDX-License-Identifier: Apache-2.0 */

#include <nuttx/config.h>
#include <stdint.h>
#include <nuttx/serial/uart_16550.h>

#include "mips_internal.h"
#include "sf2000_build_id.h"
#include <arch/board/board.h>
#include <arch/chip/cp0.h>
#include <arch/chip/retained.h>

/*
 * The SF2000 boot ROM leaves CP0 EBase at 0x81002000 and the silicon ignores
 * attempts to move it.  The image itself is linked at 0x80001000, so its
 * exception-vector sections are not at the address used by the CPU.  Copy
 * the complete vector window to the ROM-selected EBase before enabling any
 * interrupt or making the first scheduler syscall.
 */
#define SF2000_VECTOR_SOURCE 0x80001180u
#define SF2000_VECTOR_OFFSET 0x180u
#define SF2000_VECTOR_BYTES  0x400u
#define SF2000_ROM_EBASE     0x81002000u
#define SF2000_KSEG0_BASE    0x80000000u
#define SF2000_KSEG1_BASE    0xa0000000u
#define SF2000_KSEG_MASK     0x1fffffffu

static void sf2000_install_exception_vectors(void)
{
  uintptr_t ebase = cp0_getebase() & ~(uintptr_t)0xfffu;
  uintptr_t physical;
  uintptr_t cached_base;
  volatile uint32_t *source;
  volatile uint32_t *destination;
  unsigned int i;

  /* Keep QEMU/direct boot and the physical ROM contract deterministic if a
   * reset path reports an uninitialised EBase value. */
  if (ebase == 0)
    {
      ebase = SF2000_ROM_EBASE;
    }

  physical = ebase & SF2000_KSEG_MASK;
  cached_base = physical | SF2000_KSEG0_BASE;

  /* The vector destination can have a stale dirty KSEG0 alias left by the
   * boot ROM.  Invalidate that alias before writing through KSEG1; otherwise
   * a later writeback can silently put the old vector bytes back over the
   * freshly installed handler.  Read the source through KSEG1 as well so the
   * copy does not depend on the ROM's cache state. */
  source = (volatile uint32_t *)
    ((SF2000_VECTOR_SOURCE & SF2000_KSEG_MASK) | SF2000_KSEG1_BASE);
  destination = (volatile uint32_t *)
    (physical | SF2000_KSEG1_BASE | SF2000_VECTOR_OFFSET);

  for (i = 0; i < SF2000_VECTOR_BYTES; i += 16)
    {
      uintptr_t address = cached_base + SF2000_VECTOR_OFFSET + i;

      __asm__ volatile ("cache 0x11, 0(%0)"
                        : : "r"(address) : "memory");
    }

  for (i = 0; i < SF2000_VECTOR_BYTES / sizeof(uint32_t); i++)
    {
      destination[i] = source[i];
    }

  __asm__ volatile ("sync" : : : "memory");

  /* Make the copied handlers visible to instruction fetches without relying
   * on a R2-only synci.  Use hit-invalidate operations on the KSEG0 alias;
   * importantly, do not write back a dirty data line after the KSEG1 copy. */
  for (i = 0; i < SF2000_VECTOR_BYTES; i += 16)
    {
      uintptr_t address = cached_base + SF2000_VECTOR_OFFSET + i;

      __asm__ volatile ("cache 0x10, 0(%0)"
                        :
                        : "r"(address)
                        : "memory");
    }

  __asm__ volatile ("sync" : : : "memory");
  sf2000_retained_mark("nuttx-vector-base", SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)ebase);
  sf2000_retained_mark("nuttx-vector-write", SF2000_RETAINED_KIND_BOOT,
                       (uint32_t)destination);
  sf2000_retained_mark("nuttx-vectors-installed", SF2000_RETAINED_KIND_BOOT,
                       SF2000_VECTOR_BYTES);
}

void sf2000_lowinit(void)
{
  sf2000_retained_init();
  sf2000_retained_raw_mark(0x10u, SF2000_UART1_PHYS);
  sf2000_retained_mark("nuttx-lowinit", SF2000_RETAINED_KIND_BOOT, 1u);
  sf2000_retained_mark("nuttx-build-" SF2000_BUILD_ID,
                       SF2000_RETAINED_KIND_BOOT, 1u);
  sf2000_install_exception_vectors();
#ifdef USE_EARLYSERIALINIT
  u16550_earlyserialinit();
#endif
  sf2000_boardinitialize();
  sf2000_retained_mark("nuttx-lowinit-done", SF2000_RETAINED_KIND_BOOT, 1u);
}

uart_datawidth_t uart_getreg(struct u16550_s *priv, unsigned int offset)
{
  return *(volatile uart_datawidth_t *)(priv->uartbase + offset);
}

void uart_putreg(struct u16550_s *priv, unsigned int offset,
                 uart_datawidth_t value)
{
  *(volatile uart_datawidth_t *)(priv->uartbase + offset) = value;
}

void mips_serialinit(void)
{
  u16550_serialinit();
}
