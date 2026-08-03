# SF2000 family bootloader

This is an independent NuttX bootloader for the SF2000/GB300 family. It
starts a long-filename VFAT explorer and can hand off a selected `.asd` or
`.bin` image directly from RAM, without rebooting through the stock
bootloader. The supported image families include the stock firmware,
`sf2000_linux`, and `sf2000_nuttx`.

The project has its own ignored `.deps/nuttx` and `.deps/apps` checkouts. It
does not share generated NuttX board links with the Linux or explorer
projects. Drawing code is shared from `sf2000_nuttx_frontend`.

## Build

Build with the supplied MIPS32r1 toolchain:

```sh
make -j8
```

The physical artifact is written to:

```text
build/sdcard/bios/bisrv.asd
build/sdcard/log.txt
build/sdcard/nuttx.cfg
```

The ASD uses the stock SF2000 LCFG container format and is CRC-checked before
it is produced. The image contains the NuttX explorer and the direct handoff
path.

## Direct boot contract

Selecting an ASD or BIN stages it in uncached high RAM, validates it, disables
interrupts, flushes the destination cache aliases, and jumps to
`0x80001000`.

For an ASD, the 0x200-byte LCFG header is skipped during staging and the
payload is copied to `0x80000200`; this preserves the standard 0xe00-byte
header-to-entry gap and starts execution at `0x80001000`. A raw BIN is copied
directly to `0x80001000`. The handoff stub is position-independent and is
copied above the NuttX allocator before it overwrites the running image.

This follows the MuFrog/Unifrog family loader contract. The selected image
must initialize its own stack, GP, caches, hardware, and interrupt state, as
the handoff intentionally does not retain NuttX runtime state.

## QEMU checks

`make qemu-smoke` checks the panel, GMA, explorer, and deferred backlight
sequence. `make qemu-family-smoke` checks all four board/panel combinations,
and `make qemu-family-input-smoke` checks the input routes.

`make qemu-loader-smoke` exercises the embedded loader relocation and cache
handoff. `make qemu-stock-chain-smoke` exercises the generated stock-loader /
FAT32 chain and the raw-sector VFAT reader, including long names.

QEMU does not currently emulate selecting a file through the physical stock
FatFs ABI, so direct ASD/BIN selection remains a physical test. The build and
`make elf-audit` validate the ASD container, MIPS32 entry point, and absence of
MIPS32r2-only instructions.

## Physical test

Copy `build/sdcard/bios/bisrv.asd` to `BIOS/bisrv.asd` on the SD card. Keep the
original card backed up. The explorer controls are:

```text
UP/DOWN  select (UP at the first entry wraps to the bottom)
L/R      page by one screen
A        enter a directory or boot a selected ASD/BIN
B        return to the parent directory
```

The panel backlight is held off until the first valid GE frame. This avoids
both the SF2000 uninitialized-GRAM artifact and the GB300 white power-on
flash. After entering a directory, select a known-good `bisrv.asd`, raw
NuttX/Linux `.bin`, or other family image and press A. The browser reads
normal long filenames and only treats `.asd` and `.bin` files as bootable.

If the screen stays blank, power-cycle quickly and inspect the recovered
`log.txt`; the retained journal records `bootloader-explorer-start`,
`bootloader-image-open`, `bootloader-image-ready`, and image validation
failures. The ASD staging step creates a 262,144-byte `log.txt`; copy it to
the SD root unchanged when using retained-log recovery.

## HCRTOS boundary

This project does not require HCRTOS. NuttX owns hardware setup and the
frontend adapter supplies display, audio, input, storage, and timing. The
direct handoff uses the documented family memory/cache contract rather than
calling HCRTOS code.
