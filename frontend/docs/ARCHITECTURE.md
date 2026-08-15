# Frontend architecture

The port is split into three layers:

1. Portable frontend and libretro orchestration.  This layer owns the static
   core callback table, libretro environment/video/audio/input bridge,
   RGB565 conversion, bounded audio buffering, save-state calls, pause/reset,
   and frame accounting.  It must use only standard C, the libretro ABI and
   interfaces declared by this project.
2. NuttX adapter.  This layer maps those interfaces to NuttX VFS, tasks,
   timers, input devices, audio and the SF2000 GE/display driver.
3. SF2000 board support.  This layer owns MMIO registers, cache/DMA rules,
   IRQs, the ASD entry contract and board-specific display/audio setup.

The source includes a complete single-session libretro lifecycle and a host
test core.  It does not include HCRTOS headers, libraries or ABI assumptions.
The board still has to provide a content browser and statically link concrete
core archives through the `sf2000_libretro_core` function table.

## HCRTOS independence

The historical vendor project is useful as a source of hardware facts and
occasionally as a source for emulator-core ports, but it is not a build
dependency here.  A core that includes HCRTOS APIs is not portable merely
because its emulator algorithm is portable; such code must be split or
replaced with a libretro/platform adapter.  New source is accepted only when
the dependency boundary is explicit and can be built from NuttX plus the
declared core sources.

## Libretro path

The session is initialized with one statically linked core table and a board
service table.  The board service table is the only place that knows how to
mount SD storage, drive the GE/audio DMA hardware, read buttons, or sleep on a
monotonic clock.  Real cores can therefore be staged one at a time without
changing the libretro host or adding vendor headers to it.

The QEMU NuttX smoke validates the display, SND0 audio, input polling and
contract-core callback lifecycle.  The board adapter also has a physical
stock-FatFs read bridge and a bounded read-only `RFILE` compatibility layer for
sidecars.  The remaining product-level work is a directory browser, ZIP member
selection and a build matrix of independently linked core images; static
linking remains necessary on this NOMMU target.
