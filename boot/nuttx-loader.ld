/* SPDX-License-Identifier: MIT */

ENTRY(_start)
OUTPUT_FORMAT("elf32-tradlittlemips")

SECTIONS
{
	. = 0x80001000;

	.text : {
		KEEP(*(.text.start))
		*(.text)
		*(.text.*)
		. = ALIGN(16);
	}

	.rodata : {
		*(.rodata)
		*(.rodata.*)
		. = ALIGN(16);
	}

	.data : {
		*(.data)
		*(.data.*)
		*(.sdata)
		*(.sdata.*)
		. = ALIGN(16);
	}

	.bss (NOLOAD) : {
		__bss_start = .;
		*(.bss)
		*(.bss.*)
		*(COMMON)
		. = ALIGN(16);
		__bss_end = .;
	}

	/* The NuttX raw image is copied over its final address range at the end
	 * of the loader.  Keeping it after loader state makes the embedded bytes
	 * available throughout that overlapping move. */
	.payload : {
		nuttx_payload_start = .;
		KEEP(*(.payload))
		. = ALIGN(16);
		nuttx_payload_end = .;
	}

	/DISCARD/ : {
		*(.MIPS.abiflags)
		*(.reginfo)
		*(.pdr)
		*(.eh_frame*)
		*(.comment)
		*(.note*)
	}
}
