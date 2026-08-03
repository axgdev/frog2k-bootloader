# SF2000 NuttX

This is a new, independent NuttX port for the SF2000 family.  It is kept
separate from `sf2000_linux` and `sf2000_linux_frontend` so the NuttX work can
evolve without changing the Linux projects.

The default hardware image boots NuttX, initializes the SF2000 UART, timer,
backlight, ST7789 panel and GMA/RGB scanout, then starts a small file explorer.
The explorer reads VFAT directory entries directly through the stock firmware
disk bridge, so it displays real long filenames instead of 8.3 aliases.  A
separate explicit build mode keeps the linked libretro path available for
core development and smoke testing.

## Build

The repository expects the NuttX and NuttX apps sources in `.deps/`.  The
checked-out dependencies are intentionally ignored; pin their revisions when
creating a reproducible release.  Build with the supplied MIPS toolchain:

```sh
make -j8
```

To build the first real-core image, use the already-produced MIPS32r1
ProSystem archive:

```sh
make -C .deps/nuttx clean
make -j8 all \
  LIBRETRO_CORE_ARCHIVE=/path/to/prosystem_libretro_sf2000.a \
  LIBRETRO_CORE_PREFIX=prosystem LIBRETRO_CORE_NAME=ProSystem \
  SF2000_NUTTX_APP=libretro
```

The physical artifact is written to:

```text
build/sdcard/bios/bisrv.asd
build/sdcard/log.txt
build/sdcard/nuttx.cfg
```

The wrapper uses the stock SF2000 ASD LCFG container format and verifies its
CRC before completing.  The ASD contains a freestanding MIPS32r1 loader: it
recovers the previous retained NuttX journal into `log.txt`, resets the
journal, copies a position-independent handoff stub to uncached high RAM,
copies the embedded raw NuttX image to its `0x80001000` entry address, and
enters NuttX.  The handoff clears the call registers and invalidates the
loader's instruction/data-cache aliases before the jump.  The SD staging step
also creates a 262,144-byte `log.txt`; copy that file to the SD-card root
unchanged.  The loader needs the preallocated file to write its sector-level
recovery log.

`make qemu-smoke` boots a direct raw-NuttX ASD because the simulator does not
currently emulate calls into the stock firmware's FatFs routine at
`0x8101f044`; it still builds and CRC-checks the real recovery-loader ASD.
The smoke run checks the NuttX UART heartbeat and verifies that a 320x240
RGB565 GMA descriptor is actually presented.  The build uses `-march=mips32`,
which is the MIPS32r1 baseline required by the device.

`make qemu-loader-smoke` additionally exercises the real loader relocation and
cache handoff.  It omits only the retained-log storage call because QEMU does
not return from the stock firmware's FatFs entry point; the physical ASD uses
the normal recovery path.

`make qemu-stock-chain-smoke`
exercises the complete physical handoff: stock firmware, a generated FAT32
card, the ASD recovery loader, and NuttX. It runs the physical (non-QEMU-stub)
storage bridge and checks that the default explorer adopts the loader's mount,
enumerates a directory, and recovers both a directory and a real VFAT long
filename. The direct QEMU smokes remain useful for display, interrupt, audio
and core testing, but they intentionally do not execute the stock firmware
FatFs ABI.

The default QEMU smoke also checks the libretro contract core, including a
video callback, GE/GMA submission, input polling, SND0 DMA configuration and
the audio callback.  A real-core QEMU boot can be made with the same
`LIBRETRO_CORE_ARCHIVE` variables; QEMU verifies core initialization and the
hardware/session boundary, while the stock-FatFs content load remains a
physical-only operation until an SD controller is modelled.

The same ASD supports four detected hardware combinations without a build-time
selector:

```text
SF2000 board + SF2000 screen
GB300 board + GB300 screen
SF2000 board + GB300 screen
GB300 board + SF2000 screen
```

Board detection probes the independent L23/L24 and L25/L26/L27 keypad buses;
it selects the keypad mapping and either SF2000 mono/R07 audio or GB300
stereo/L15 audio. Panel detection reads LCD command `0x04` after reset. IDs
`0x009306` and `0x009307` select the GB300 native 240x320 initialization and
`MADCTL=0x28`; its rotated live RGB window remains logical 320x240, like the
SF2000 panel using `MADCTL=0x70`.
Consequently a screen swap changes display setup without changing the chassis
input or amplifier route. `make qemu-family-smoke` verifies all four pairings,
and `make qemu-family-input-smoke` injects a key through both keypad buses.

## Physical bring-up

Copy `build/sdcard/bios/bisrv.asd` to the device's SD card at
`BIOS/bisrv.asd`, preserving the lowercase/uppercase-insensitive path used by
the stock browser.  Keep the original card contents backed up.  On boot the
backlight should turn on and the screen should show the file explorer at the
SD-card root.  If a serial adapter is available, the console is UART1 at
115200 8N1 and reports the NuttX demo task.

The earliest boot path also publishes the retained-RAM progress format.  If
the screen stays blank, power-cycle the device quickly without leaving it
unpowered long enough to erase retained RAM, then inspect the SD root's
`log.txt`.  The ASD loader writes the previous retained entries there before
starting the next image.  Look for entries named
`nuttx-lowinit`, `nuttx-board-init`, `nuttx-backlight-on`,
`nuttx-vou-latched`, `nuttx-pattern-ready`, and `nuttx-gma-submit`; the raw
diagnostic block starts with the `NUTX` tag.  This works even when NuttX never
reaches its UART console or display code.

NuttX does not yet mount the SD card as a native VFS or include a FAT writer,
so it cannot create a direct `lognuttx.txt` file at this checkpoint. The
retained journal is recovered by the ASD loader into the bootloader-owned
`log.txt`. The explorer and content bridge use the stock firmware's synchronous
FatFs disk ABI on physical hardware. The ASD recovery loader has already
mounted the volume, so NuttX adopts that existing mount instead of calling the
vendor `f_mount` entry point a second time. Each operation is serialized with
interrupts disabled for the duration of the ROM call. Direct QEMU deliberately
returns storage unavailable for the raw bridge; `qemu-stock-chain-smoke`
exercises the physical handoff contract.

The default NuttX image starts the explorer and does not run a core or parse
`nuttx.cfg`. Explorer controls are:

```text
UP/DOWN  select (UP at the first entry wraps to the bottom)
L/R      page by one screen
A        enter a directory or select a file
B        return to the parent directory
```

Selecting a file currently records the selection and leaves the explorer in
place; core launching will be added above this stable browser/storage layer.

An explicit libretro image can load one user-selected file from
`build/sdcard/nuttx.cfg`:

```text
content=/media/mmcblk0/ROMS/A7800/Double Dragon (USA).bin
```

The filename is exactly `nuttx.cfg` (with two `x` characters), and the line
must not be commented. Optional single or double quotes around the path are
accepted. The SD path is case-sensitive at the FatFs layer, so the path after
`content=` must match the card's actual name. The frontend accepts the
OS-facing roots `/media/mmcblk0`, `/media/mmcblk0p1`, `/media/mmcblk0p2`, and
`/mnt/sd`; it strips the selected root before calling the stock FatFs ABI.
The fixed config path is `/media/mmcblk0/nuttx.cfg`, because that is the
bootloader handoff volume, not a native NuttX VFS mount.

The retained boot log now records `nuttx-path-in-*` for the exact frontend
path, `nuttx-path-fp-*` for the volume-relative FatFs path, and
`nuttx-path-os-*` for the documented OS-facing root. It also records
`nuttx-storage-mount-*` values for the adopted vendor FatFs volume
(`fs_type`, physical drive, volume ID, cluster size, and geometry). These
entries are recovered into `log.txt` after a quick power-cycle, so a failed
content open can be diagnosed even when NuttX never flushes a live log.
The application also owns the HC15xx hardware watchdog after board
initialization. It is refreshed by the explorer/libretro heartbeat and uses a
shorter two-second guard around each raw vendor sector read. A stuck polling
call therefore resets back into the stock loader instead of leaving the UI
permanently frozen. `nuttx-storage-sector-begin` without a matching
`nuttx-storage-sector-done` identifies the sector that was being read;
`nuttx-watchdog-*` entries distinguish a watchdog recovery from a CPU fault.
The MIPS exception handler remains separate and records `nuttx-exception` and
the exception EPC for synchronous CPU faults.
The usual progress entries remain: `nuttx-demo-start`,
`nuttx-libretro-core-linked`, `nuttx-storage-mount-reuse`,
`nuttx-config-read`, `nuttx-storage-ok`, and `nuttx-libretro-content`. If
loading stops, `nuttx-storage-open`, `nuttx-storage-read`,
`nuttx-content-alloc`, or `nuttx-content-rejected` identifies the failing
stage.

The stock firmware's FatFs ABI has a relevant limitation: it can open the
FAT short (8.3) name but returns `FR_NO_FILE` (`4`) for some VFAT long-name
entries created by desktop tools. It is also not safe to call the vendor
`f_open`/`f_read`/`f_close` state machine from the application after NuttX has
performed raw-sector scans: the physical failure in `logn037.txt` stopped
inside `f_open` with all preceding sector reads complete. NuttX therefore
does not call those vendor file-object routines. It adopts the bootloader's
already-mounted geometry, validates VFAT entries through the raw `disk_read`
ABI, resolves normal long names to their adjacent short entries, follows the
FAT cluster chain, and reads file data into a sector-aligned NuttX-owned
buffer. For example, `A7800/Double Dragon (USA).bin` is resolved internally
to `A7800/DOUBLE~1.BIN`; the user keeps the normal long path in `nuttx.cfg`.
Nested long-name directories and arbitrary collision suffixes are handled by
the same lookup. The retained log records `nuttx-storage-manual-open`,
`nuttx-storage-manual-read`, and `nuttx-storage-manual-ok`; the explorer uses
the same VFAT parser for displayed names. This behavior is covered by the
`qemu-stock-chain-smoke` test using an actual VFAT long-name fixture.

The retained diagnostic addresses also show why this is not a NuttX heap
overwrite: the configured NuttX RAM ends at `0x80f00000`, while the adopted
vendor FatFs object and its buffers are in the separate high-RAM range
reported by `nuttx-storage-fatfs`, `nuttx-storage-mount-lfnbuf`, and
`nuttx-storage-mount-dirbuf`. NuttX owns only its aligned raw-read buffers;
the bootloader retains ownership of the vendor FatFs object and its private
state.

The raw-sector cache used by that parser keeps its metadata separate from its
sector data and aligns every data buffer to 512 bytes. This is part of the
vendor `disk_read` contract: the buffer is consumed by the SD DMA path, so a
struct member at an incidental offset is not safe even when it works in QEMU.
The retained `nuttx-storage-sector-buffer` marker and the stock-chain smoke
test verify this invariant.

The path is passed to `retro_game_info` without another ROM copy.  Sidecar
reads use the bounded read-only `RFILE` compatibility layer.  ZIP member
selection and launching from the explorer remain future frontend layers;
static linking remains necessary on this NOMMU target.

## HCRTOS boundary

This project does not require HCRTOS.  The NuttX port owns hardware setup and
the future NuttX adapter will provide framebuffer, audio, input, storage and
timing services.  Libretro cores are treated as portable code behind that
adapter.  Any source imported from the vendor project must be reviewed for
vendor/HCRTOS dependencies before it is added; no HCRTOS headers or libraries
are used by this tree.
