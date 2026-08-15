# SF2000 Bootloader — User Guide

The SF2000 bootloader replaces the console's stock operating-system loader.
It is a small NuttX application that runs from the SD card, shows a boot
menu, lets you browse the card, and boots Linux, UniFrog, or any other OS
image (`.asd` or `.bin`) you place on the card.

## Card layout

Everything the bootloader owns lives in a dedicated folder so the rest of
the card stays clean:

```
bios/
  bisrv.asd              <- the bootloader itself (the stock ROM loader
                            requires this exact location; do not move it)
system/bootloader/
  boot.cfg               <- your boot list, countdown, and sort preference
  bootlog.txt            <- the boot log (written automatically)
system/firmware/         <- recommended home for OS images (any folder works)
```

- `bisrv.asd` must stay in `bios/` — the stock boot ROM refuses to load it
  from anywhere else.
- **Put your OS images in `system/firmware/`** (e.g.
  `system/firmware/unifrog.bin`, `system/firmware/linux.asd`). This is the
  canonical location the bootloader suggests, but any folder on the card
  works — the explorer and the boot list accept any path.
- `system/bootloader/` is created automatically on the first boot if it is
  missing. Older cards that kept `boot.cfg` in `bios/` keep working: the
  bootloader reads the old file once and saves to the new location on the
  first change.
- The boot log is also written to `system/bootloader/bootlog.txt`. Each
  power cycle the log is carried over and appended to (the “N+1” log), so a
  crash right before a power loss can still be diagnosed.
- Files and folders created by the bootloader keep their full long names
  (VFAT), so `boot.cfg` and `bootlog.txt` look exactly like that on any
  computer.

## Installation

1. Format a microSD card as FAT32.
2. Copy `bios/bisrv.asd` to the card's `bios/` folder.
3. Copy your OS images into `system/firmware/` (the recommended location;
   any folder works).
4. Insert the card and power on. The bootloader starts in a few seconds.

You can delete `system/bootloader/boot.cfg` at any time — the bootloader
recreates it with default settings.

## Screens and controls

### Boot Options menu (shown first)

Lists your configured systems and boots one automatically after the
countdown configured in `boot.cfg`: `delay=60` counts down from 60 seconds,
`delay=0` boots the first entry instantly, and `delay=-1` waits for input
forever.

| Button   | Action                                    |
|----------|-------------------------------------------|
| UP/DOWN  | Select an entry (hold to repeat)          |
| A        | Boot the selected entry                   |
| B        | Open the Explorer                         |
| X / Y    | Move the selected entry up/down (saved immediately) |
| SELECT   | Remove the selected entry (saved immediately) |
| L / R    | Page the list up/down                     |
| LEFT/RIGHT | On the “Menu delay:” entry, change the countdown (saved immediately) |

The `explore` entry opens the file browser. The **Menu delay:** entry shows
the current countdown (`infinite`, `instant`, or seconds) and is adjusted
with the d-pad LEFT/RIGHT. The final entry — `Power off (safe to remove
card)` — flushes the SD card, shows a “safe to remove” screen, and leaves
the card clean; power-cycle the device to restart.

With `delay=0` the default boots immediately, before the display/GE/audio
are even brought up — power on and it goes straight to the configured
system. Hold any button while powering on to cancel the automatic boot and
open the menu instead. A boot that fails or is not a recognized OS falls
back to the menu rather than looping, and a pending UniFrog auto-retry is
always handled by the menu flow.

### Explorer (file browser)

Browse every folder on the card, boot OS images, and read text files.
Folders are listed first (the sort mode is configurable).

| Button   | Action                                     |
|----------|--------------------------------------------|
| UP/DOWN  | Move the cursor (hold to repeat)           |
| A        | Open a folder, or read a text file         |
| B        | Go up one folder; at the card root: back to the Boot Options menu |
| L / R    | Page the listing up/down                   |
| Y        | Cycle the sort mode (dirs-first / name / off) |
| SELECT   | Add the file to the boot list, or remove it if already added |
| START    | Boot the selected file                     |

The bootloader's own working folder (`system/bootloader/`) is hidden from
the Explorer — it is not bootable content.

### Text reader

`A` on a file shows its contents:

- The file's own lines are shown (blank lines and indentation kept).
- **UP/DOWN** scroll vertically; **LEFT/RIGHT** pan horizontally when a
  line is longer than the screen (a `>` marker on the right edge, or `<`
  on the left, shows there is more text in that direction).
- **A** or **B** exits back to the Explorer.
- Files larger than the reader limit (4 KiB) ask for confirmation first and
  then show the beginning with a note saying how much of the file is shown.

## boot.cfg format

The file is plain text and self-documenting; you can edit it on a computer:

```
# sf2000_bootloader configuration
# --------------------------------
# delay=: seconds to wait on the menu before the first boot-list
#         entry starts automatically (0 = boot it instantly,
#         -1 = wait for input forever).
# sort=:  file browser order: dirs (folders first), name
#         (alphabetical) or none (directory order).
# Remaining lines: the boot list, one file path per line, relative
# to the SD card root.  The first entry is the default and boots
# when the timeout expires.  Lines starting with '#' are comments.
# To add a system, just insert its path on its own line, e.g.:
#   games/MyGame.bin
delay=60
sort=dirs
firmware/unifrog.bin
linux.asd
```

Each system line is a path relative to the card root; the first entry is the
default that boots when the timeout expires. `delay=0` boots the default
instantly — skipping the display/GE/audio bring-up entirely, so the system
starts as fast as the card allows (hold a button while powering on to cancel
and open the menu) — and `delay=-1` waits for input forever. The `explore`, `Menu delay:` and
power-off menu entries are added automatically and must **not** be listed
in the file. Changes made from the menus are saved here immediately (with
the comment header regenerated). Older files using a bare-number first line
(`60`) are still read fine.

## Logs and troubleshooting

- `system/bootloader/bootlog.txt` contains the retained diagnostic journal:
  boot progress markers, the loader's N+1 log, and crash recovery
  information. Keep it when reporting an issue.
- **Blank screen, backlight on:** usually a card that was not unmounted
  cleanly. Run `fsck.vfat -a` on the card on a computer, or just re-copy
  the files.
- **fsck says “Dirty bit is set”:** the flag was left by a previous
  read-write mount (for example Linux on the device) that was not unmounted
  cleanly. The bootloader clears it again on a clean boot or after `Power
  off (safe to remove card)`, so prefer shutting down through the menu.
- **No boot menu:** make sure `bios/bisrv.asd` is in `bios/` and the card
  is FAT32.
- **Boots a file you did not mean to boot:** only `.bin`/`.asd` files with
  an OS image signature are booted automatically; other files ask for
  confirmation first.
- **UniFrog occasionally hangs before its logo (backlight on, blank
  screen):** this was a handoff race on the SD controller. The bootloader
  now hands the card over to UniFrog exactly as the stock firmware does
  (card still selected on the live 25 MHz bus), which eliminates the race,
  and it keeps a safety net: if UniFrog still fails to start, the recovery
  watchdog resets the console and the bootloader automatically boots the
  same image once more (up to two attempts, then the menu appears). Hold
  any button during the retry to cancel it and open the menu.

## Notes for developers

- `make` builds the bootloader; `make check` runs the validation suite and
  `make elf-audit` checks the image constraints. QEMU smoke targets simulate
  the full boot chain.
- The storage driver (native SDIO + manual FAT reader/writer) is in
  `boards/mips/sf2000/src/sf2000_sdio.c` / `sf2000_storage.c`.
