# SF2000 NuttX frontend

This project is the portable frontend layer for the sibling
`sf2000_nuttx` NuttX port.  It intentionally has no Linux, HCRTOS or vendor
SDK include paths.  Its framebuffer and present callback are plain C types so
the same library can be used by a NuttX board adapter, a host test, or a later
QEMU harness.

The frontend now includes a complete static-core libretro session bridge:
content is supplied by the board/application, libretro environment/video/
audio/input callbacks are connected, RGB565/0RGB1555/XRGB8888 frames are
converted into the board framebuffer, audio is buffered through a bounded
ring, and serialize/unserialize state operations are exposed.  The bridge is
still deliberately OS-neutral; SD browsing, ZIP extraction, physical input,
audio DMA, and core selection belong in the NuttX adapter.

Run the host test with:

```sh
make check
```

The library is freestanding with respect to the operating system.  A NuttX
build can set `CC` and `CFLAGS` to the target toolchain and use `make` to build
the archive; no HCRTOS source or library is needed.  `make check` includes a
fake static libretro core that exercises the complete session lifecycle,
including video, audio, input, reset, and save-state callbacks.
