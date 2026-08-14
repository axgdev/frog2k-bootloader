############################################################################

-include $(TOPDIR)/Make.defs

FRONTEND_DIR ?= $(TOPDIR)/../sf2000_nuttx_frontend
FRONTEND_DIR := $(abspath $(FRONTEND_DIR))
CFLAGS += -I$(FRONTEND_DIR)/include

ifneq ($(strip $(SF2000_NUTTX_QEMU)),)
CFLAGS += -DSF2000_NUTTX_QEMU
endif

CFLAGS += -DSF2000_NUTTX_BOOTLOADER

ifneq ($(strip $(SF2000_NUTTX_STORAGE_TEST)),)
CFLAGS += -DSF2000_NUTTX_STORAGE_TEST
endif

ifneq ($(filter 1 y yes,$(SF2000_NUTTX_STORAGE_NATIVE)),)
CFLAGS += -DSF2000_NUTTX_STORAGE_NATIVE
endif

ifneq ($(filter 1 y yes,$(SF2000_NUTTX_STORAGE_COMPARE)),)
CFLAGS += -DSF2000_NUTTX_STORAGE_COMPARE
endif

ifneq ($(filter 1 y yes,$(SF2000_NUTTX_STORAGE_PROBE)),)
CFLAGS += -DSF2000_NUTTX_STORAGE_PROBE
endif
ifneq ($(filter 1 y yes,$(SF2000_UNIFROG_HANDOFF_CLOCKON)),)
CFLAGS += -DSF2000_UNIFROG_HANDOFF_CLOCKON
endif
ifneq ($(filter 1 y yes,$(SF2000_UNIFROG_HANDOFF_LEAVE)),)
CFLAGS += -DSF2000_UNIFROG_HANDOFF_LEAVE
endif

CSRCS = sf2000_board.c sf2000_ge.c sf2000_audio.c sf2000_input.c sf2000_watchdog.c sf2000_sdio.c sf2000_storage.c sf2000_delay.c \
	sf2000_bootloader.c \
	sf2000_nuttx_frontend.c

ASRCS = sf2000_boot_handoff.S sf2000_stock_disk.S

# NuttX's dependency generator expects each board source to be addressable
# by a local filename. Stage a generated copy for the build; the frontend
# remains a single authoritative source file owned by the sibling project.
sf2000_nuttx_frontend.c: $(FRONTEND_DIR)/src/sf2000_nuttx_frontend.c
	$(Q) cp -f $< $@

include $(TOPDIR)/boards/Board.mk

clean::
	$(Q) rm -f sf2000_nuttx_frontend.c
