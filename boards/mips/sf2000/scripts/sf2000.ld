/* SPDX-License-Identifier: Apache-2.0 */

MEMORY
{
  kseg0_boot (rwx) : ORIGIN = 0x80001000, LENGTH = 0x00000480
  kseg0_genexcpt (rx) : ORIGIN = 0x80001180, LENGTH = 0x80
  kseg0_ebexcpt0 (rx) : ORIGIN = 0x80001200, LENGTH = 0x20
  kseg0_ebexcpt1 (rx) : ORIGIN = 0x80001220, LENGTH = 0x20
  kseg0_ebexcpt2 (rx) : ORIGIN = 0x80001240, LENGTH = 0x20
  kseg0_ebexcpt3 (rx) : ORIGIN = 0x80001260, LENGTH = 0x20
  kseg0_ebexcpt4 (rx) : ORIGIN = 0x80001280, LENGTH = 0x20
  kseg0_ebexcpt5 (rx) : ORIGIN = 0x800012a0, LENGTH = 0x20
  kseg0_ebexcpt6 (rx) : ORIGIN = 0x800012c0, LENGTH = 0x20
  kseg0_ebexcpt7 (rx) : ORIGIN = 0x800012e0, LENGTH = 0x20
  kseg0_bevexcpt (rx) : ORIGIN = 0x80001380, LENGTH = 0x80
  kseg0_intexcpt (rx) : ORIGIN = 0x80001400, LENGTH = 0x180
  kseg0_program (rwx) : ORIGIN = 0x80001580, LENGTH = 0x00eef000
}

OUTPUT_FORMAT("elf32-tradlittlemips")
OUTPUT_ARCH(mips)
ENTRY(__start)

SECTIONS
{
  .start :
  {
    _stext = ABSOLUTE(.);
    KEEP(*(.start))
  } > kseg0_boot

  .gen_excpt : { KEEP(*(.gen_excpt)) } > kseg0_genexcpt

  .ebase_excpt : { KEEP(*(.ebase_excpt)) } > kseg0_ebexcpt0
  .ebase_excpt1 : { KEEP(*(.ebase_excpt1)) } > kseg0_ebexcpt1
  .ebase_excpt2 : { KEEP(*(.ebase_excpt2)) } > kseg0_ebexcpt2
  .ebase_excpt3 : { KEEP(*(.ebase_excpt3)) } > kseg0_ebexcpt3
  .ebase_excpt4 : { KEEP(*(.ebase_excpt4)) } > kseg0_ebexcpt4
  .ebase_excpt5 : { KEEP(*(.ebase_excpt5)) } > kseg0_ebexcpt5
  .ebase_excpt6 : { KEEP(*(.ebase_excpt6)) } > kseg0_ebexcpt6
  .ebase_excpt7 : { KEEP(*(.ebase_excpt7)) } > kseg0_ebexcpt7

  .bev_excpt : { KEEP(*(.bev_excpt)) } > kseg0_bevexcpt
  .int_excpt : { KEEP(*(.int_excpt)) } > kseg0_intexcpt

  .text :
  {
    *(.text .text.* .stub)
    KEEP(*(.text.*personality*))
    *(.rodata .rodata.* .rodata1)
    *(.sdata2 .sdata2.*)
    _etext = ABSOLUTE(.);
  } > kseg0_program

  _data_loaddr = LOADADDR(.data);
  .data :
  {
    _sdata = ABSOLUTE(.);
    *(.data .data.* .data1)
    _edata = ABSOLUTE(.);
  } > kseg0_program

  _gp = ALIGN(16) + 0x7ff0;
  .got : { *(.got.plt) *(.got) } > kseg0_program
  .sdata : { *(.sdata .sdata.*) } > kseg0_program

  .bss :
  {
    _sbss = ABSOLUTE(.);
    *(.sbss .sbss.* .scommon .bss .bss.* COMMON)
    . = ALIGN(8);
    _ebss = ABSOLUTE(.);
  } > kseg0_program

  /DISCARD/ : { *(.note.GNU-stack) *(.comment) }
}
