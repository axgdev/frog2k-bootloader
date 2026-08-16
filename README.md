# SF2000 family bootloader

This is an independent NuttX bootloader for the SF2000/GB300 family. It
starts a long-filename VFAT explorer and can hand off a selected `.asd` or
`.bin` image directly from RAM, without rebooting through the stock
bootloader. The supported image families include the stock firmware,
`sf2000_linux`, and `sf2000_nuttx`.

The project is self-contained: it fetches its own pinned NuttX + apps
checkouts into `.deps/` (shallow, sparse clones at the `nuttx-13.0.0`
tag — only the MIPS architecture is checked out) and only needs a MIPS
cross toolchain and the usual Unix utilities to build.  Drawing code is
shared from the vendored `frontend/` tree inside this repository.

## Build

A MIPS32 cross compiler is required.  Three ways to provide one (first
match wins):

1. Run `make toolchain` — downloads the statically-linked frog-toolchain
   (GCC 15.2.0, no libc) for arm64 or x86_64 hosts and unpacks it into
   `.deps/toolchain`; the build auto-detects it.
2. Set `TOOLCHAIN_PREFIX` on the command line or in a git-ignored
   `local.mk` (e.g. `TOOLCHAIN_PREFIX := /opt/mipsel/bin/mipsel-mti-elf-`)
   to reuse an existing compiler.
3. Put `mipsel-mti-elf-gcc` on `PATH`.

Then build:

```sh
make deps       # fetch NuttX + apps (sparse, pinned to nuttx-13.0.0)
make toolchain  # optional if a TOOLCHAIN_PREFIX is already set
make -j8 asd
```

`make asd` auto-runs `make deps` if the checkouts are missing.  The
physical artifact is written to:

```text
build/sdcard/bios/bisrv.asd
build/sdcard/bootlog.txt
build/sdcard/nuttx.cfg
build/sdcard/bios/boot.cfg
```

The ASD uses the stock SF2000 LCFG container format and is CRC-checked before
it is produced. The image contains the NuttX explorer and the direct handoff
path.

On the card, `bios/bisrv.asd` must stay in `bios/` (the stock ROM loader
requires that location). OS images can live anywhere, but the recommended,
canonical location is `system/firmware/` (e.g. `system/firmware/unifrog.bin`,
`system/firmware/linux.asd`). The bootloader's own files live in
`system/bootloader/` (`boot.cfg`, `bootlog.txt`).

Non-Linux payloads (UniFrog and the family RTOS images) are handed the card
still selected on the live 25 MHz bus — the same boundary the stock firmware
uses — and UniFrog additionally gets a bounded auto-retry: if it hangs before
its own code runs (recovery watchdog reset), the bootloader boots the same
image again automatically, up to two attempts, then shows the menu. Hold any
button during the retry to cancel it.

`system/bootloader/boot.cfg` is generated with a safe default (`0` only) and
is self-documenting: comment lines start with `#`, the first value is the
countdown spelled `delay=NNN` where `-1` waits for input forever, `0` boots
the default entry instantly (hold a button while powering on to cancel and
open the menu), and `1`--`3600` count down seconds (a bare number is still
accepted for compatibility), `sort=` selects the file-browser order
(`dirs`, `name` or `none`), and every following non-empty line is a
boot-list entry interpreted relative to the SD-card root. The `explore`,
`Menu delay:` and power-off menu entries are added in memory automatically
and must not be listed in the file. A fully-qualified `/media/mmcblk0/...`,
`/media/mmcblk0p1/...`, `/media/mmcblk0p2/...`, or `/mnt/sd/...` path is also
accepted when a different mounted partition is desired. For example:

```text
# Wait ten seconds unless a button is pressed.
delay=10
sf2000_linux.asd
sf2000_nuttx.asd
```

When the first option is a boot image, the countdown starts immediately. Any
button interrupts it and opens the configured option menu. `UP/DOWN` selects,
`L/R` pages, `A` boots the selected configured image, and `B` (or the
`explore` entry) opens the full file browser. A path may also begin with `/`;
it is then interpreted as relative to the card root, while the explicit
`/media/mmcblk0/...` spelling is accepted as well.

## Direct boot contract

Selecting an ASD or BIN stages it through the exact cached fastboot window
`0x87000000..0x87fe0000`, disables interrupts, copies the final handoff
routine into the vendor fastboot-reserved top-of-RAM window, copies the
selected payload through its cached KSEG0 destination, invokes the vendor ROM
cache flush used by Unifrog fastboot, and jumps to `0x80001000`. The final
handoff and its stack (`0x87fff000`) remain in the reserved high-RAM window,
so copying and flushing the selected image cannot overwrite their executing
instructions or return path.

Before jumping, the handoff restores the stock loader's saved `$gp`, preserving
the ambient vendor ABI for images which use ROM entry points before setting up
their own runtime. Physical `logn051` proved that restoring `$gp` alone was not
sufficient: the copied image also needs the vendor fastboot cache protocol
described above. The NuttX storage watchdog is stopped at the same boundary
and the selected OS becomes responsible for arming its own watchdog. The
handoff also stops and acknowledges NuttX's Timer 5 tick and clears both SoC
interrupt-enable banks. Disabling the CPU interrupt bit alone is insufficient:
an incoming RTOS may enable the CPU before it has replaced a stale peripheral
source and handler.

After the vendor data-cache flush returns, the handoff makes the freshly
copied payload visible through its cached aliases with the bounded hit-based
cleanup used by the family fastboot code: each payload line is invalidated
through its KSEG0 alias (`Hit_Invalidate_D`), then the same
range is invalidated in the instruction cache (`Hit_Invalidate_I`).  Only the
payload range is touched, never the handoff routine's own cache sets.  The
retained diagnostics still report `DCBG`/`DCOK` and `ICBG`/`ICOK` around the
two phases, and QEMU rejects a handoff missing any of those boundaries; QEMU's
MIPS TCG treats all `cache` operations as no-ops, so those markers are the
physical-device contract for the payload cleanup rather than an emulated
sweep.

The handoff also records the inherited CP0 status, Cause, EPC, and BadVAddr,
then starts the incoming image with interrupts disabled and empty peripheral
interrupt masks, exactly as an ownership boundary requires. Before the jump it
installs a small MIPS32 retained exception vector at the low general-exception
vector `0x80000180`; the ROM-selected `0x81002180` location is left untouched
because it lives in the ROM window.  If the target faults before it can
initialize its own vectors, the handler records `EXCP`, Cause, EPC, BadVAddr,
Status, SP, and RA in the retained diagnostic block.  The Linux
loader writes `LINX` at `0xa68200c0` as its first instruction-side effect; this
is intentionally separate from the older `JUMP` marker, which only means that
the handoff was about to transfer control.

For an ASD, the 0x200-byte LCFG header is skipped during staging and the
payload is copied to `0x80000200`; this preserves the standard 0xe00-byte
header-to-entry gap and starts execution at `0x80001000`. The direct fastboot
path follows the vendor stage-1 behavior and does not recompute the container
CRC. A raw BIN is copied directly to `0x80001000`. The handoff stub is
position-independent and is copied to the start of the vendor
fastboot-reserved window (`0x87fe0000`, physical `0x07fe0000`) before it
overwrites the running image. This deliberately differs from UniFrog's fixed
stage-1 address at `0x87ff7000`: sharing that address lets stale outgoing
instructions survive in the physical CPU's I-cache when UniFrog installs and
enters its own stage without invalidating that alias.
The complete fastboot chunk is available for large stock ASD files. The
NuttX retained journal and handoff diagnostics therefore live separately at
physical `0x06800000`, `0x06810000`, and `0x06820000`; a large image cannot
overwrite the recovery evidence while it is being read.

Before staging, the bootloader also saves the stock `$gp` and 588-byte FatFs
object at physical `0x06824000`. The handoff restores them after the selected
image has been copied out of the staging window. This matters for stock ASD
images, whose early code can still use the vendor filesystem ABI.

This follows the MuFrog/Unifrog family loader contract. Every regular file is
launchable from the explorer; `.asd` selects the LCFG payload contract and
any other extension is treated as a raw direct-boot image (the usual `.bin`
case). The selected image
must initialize its own stack, GP, caches, hardware, and interrupt state, as
the handoff intentionally does not retain NuttX runtime state.

Both `.asd` and raw files use the in-place direct handoff, so a manually
selected image boots immediately after it has been read; it does not wait for
the configured automatic-boot countdown and does not rewrite the card or
reboot through the stock loader.

## Storage backend and diagnostics

The bootloader always uses the native HC15xx SD/MMC backend: a small,
read-only host driver and a read-only MBR/superfloppy, FAT16/FAT32 and VFAT
long-name reader. It initializes the card itself and reads sectors through
bounded DMA transactions; normal browsing, image staging, and the boot.cfg
write path therefore do not depend on the stock bootloader's FatFs object,
HCRTOS callbacks, or vendor `$gp`. The legacy state-compatible snapshot
backend and the on-device identification probe were removed once the native
driver was proven on hardware (runs 302/305).

An optional diagnostic build with `SF2000_NUTTX_STORAGE_COMPARE=1` compares
the first eight native sector reads with the ROM `disk_read` entry using the
saved vendor `$gp`. The retained log records
`nuttx-storage-native-word`, `nuttx-storage-stock-word`, and
`nuttx-storage-compare` (`1` means the full 512-byte sectors match, `2` means
a mismatch, and `0` means the stock call failed). This mode is
intentionally opt-in because it calls an opaque vendor routine and adds
latency; it is not the production default.

The backend and comparison mode are included in the build stamp. The QEMU
checks cover both FAT16 and FAT32, long names, a one-shot SD stall and the
optional stock-sector comparison:

```sh
make -j8 qemu-stock-chain-smoke
make -j8 qemu-stock-chain-smoke-fat16
make -j8 qemu-stock-chain-compare-smoke
```

The native code and its fixed 64 KiB sector cache are sized for the
bootloader's constrained memory budget; the native controller/parser adds
only a small code/data increment over the legacy build. The final production
artifact is always built with `SF2000_NUTTX_STORAGE_COMPARE=0`.

## QEMU checks

`make qemu-smoke` checks the panel, GMA, explorer, and deferred backlight
sequence. `make qemu-family-smoke` checks all four board/panel combinations,
and `make qemu-family-input-smoke` checks the input routes.

`make qemu-loader-smoke` exercises the embedded loader relocation and cache
handoff. `make qemu-linux-handoff-smoke` boots the real `sf2000_linux` ASD from
the NuttX menu and proves that its loader reaches the Linux kernel jump.
`make qemu-unifrog-handoff-smoke` boots both the packaged UniFrog ASD and the
raw UniFrog firmware, and proves that each mounts storage and reaches the
UniFrog frontend with the outgoing NuttX watchdog disabled, Timer 5 stopped,
and both interrupt banks masked. Set `UNIFROG_ASD` and
`UNIFROG_BIN` when the images are not in the default UniFrog build locations.
`make qemu-stock-chain-smoke` exercises the generated stock-loader /
FAT32 chain and the raw-sector VFAT reader, including long names.
`make qemu-boot-config-smoke` checks the countdown, any-button interruption,
configured menu, automatic `explore` entry, and long-name browser fallback.

QEMU's stock-storage chain exercises file selection through the same raw FAT32
reader used on hardware. The boot-handoff oracle also checks the staged source
range and the reserved high-RAM handoff window, in addition to comparing the
copied entry words after the vendor cache-flush call. Physical testing remains
necessary to confirm cache behavior. The build and `make elf-audit` validate
the ASD container, MIPS32 entry point, and absence of MIPS32r2-only
instructions.

## Physical test

Copy `build/sdcard/bios/bisrv.asd` to `BIOS/bisrv.asd` on the SD card. Keep the
original card backed up. The explorer controls are:

```text
UP/DOWN  select (UP at the first entry wraps to the bottom)
L/R      page by one screen
A        enter a directory or boot a selected regular file
B        return to the parent directory
```

The panel backlight is held off until the first valid GE frame. This avoids
both the SF2000 uninitialized-GRAM artifact and the GB300 white power-on
flash. After entering a directory, select a known-good `bisrv.asd`, raw
NuttX/Linux `.bin`, or other family image and press A. The browser reads
normal long filenames and treats every regular file as a possible boot image.

If the screen stays blank, power-cycle quickly and inspect the recovered
`bootlog.txt`; the retained journal records `bootloader-explorer-start`,
`bootloader-image-open`, `bootloader-image-size`, `bootloader-asd-prefix`, and
`bootloader-image-ready` markers. It also records
`bootloader-vendor-state-saved` and, on a failed read,
`bootloader-vendor-state-restored`. The ASD
staging step creates a 262,144-byte `bootlog.txt`; copy it to
the SD root unchanged when using retained-log recovery.  The name is distinct
from `log.txt` so the NuttX bootloader recovery never collides with the
`sf2000_linux` loader, which uses `log.txt` for its own retained recovery.
For UniFrog v0.5.2, the next boot also copies its retained exception record and
named boot-trace events into `bootlog.txt`; this identifies the last completed
stage even when UniFrog did not mount the card or reset its own `log.txt`.

## HCRTOS boundary

This project does not require HCRTOS. NuttX owns hardware setup and the
frontend adapter supplies display, audio, input, storage, and timing. The
direct handoff uses the documented family memory/cache contract rather than
calling HCRTOS code.
