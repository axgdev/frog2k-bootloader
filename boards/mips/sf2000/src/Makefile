############################################################################

-include $(TOPDIR)/Make.defs

FRONTEND_DIR ?= $(TOPDIR)/../sf2000_nuttx_frontend
FRONTEND_DIR := $(abspath $(FRONTEND_DIR))
CFLAGS += -I$(FRONTEND_DIR)/include

ifneq ($(strip $(SF2000_NUTTX_QEMU)),)
CFLAGS += -DSF2000_NUTTX_QEMU
endif

ifneq ($(strip $(SF2000_NUTTX_STORAGE_TEST)),)
CFLAGS += -DSF2000_NUTTX_STORAGE_TEST
endif

ifneq ($(strip $(SF2000_NUTTX_APP)),)
CFLAGS += -DSF2000_NUTTX_$(shell echo $(SF2000_NUTTX_APP) | tr a-z A-Z)
endif

CSRCS = sf2000_board.c sf2000_ge.c sf2000_audio.c sf2000_input.c sf2000_watchdog.c sf2000_sdio.c sf2000_storage.c \
	sf2000_frontend_smoke_core.c sf2000_explorer.c sf2000_nuttx_frontend.c

ifneq ($(strip $(LIBRETRO_CORE_ARCHIVE)),)
CSRCS += sf2000_linked_core_adapter.c
CSRCS += sf2000_libretro_file_stream.c
CFLAGS += -DSF2000_HAVE_LINKED_CORE
CFLAGS += -DSF2000_CORE_PREFIX=$(LIBRETRO_CORE_PREFIX)
CFLAGS += -DSF2000_CORE_NAME=\"$(LIBRETRO_CORE_NAME)\"
endif

# NuttX's dependency generator expects each board source to be addressable
# by a local filename. Stage a generated copy for the build; the frontend
# remains a single authoritative source file owned by the sibling project.
sf2000_nuttx_frontend.c: $(FRONTEND_DIR)/src/sf2000_nuttx_frontend.c
	$(Q) cp -f $< $@

include $(TOPDIR)/boards/Board.mk

clean::
	$(Q) rm -f sf2000_nuttx_frontend.c
