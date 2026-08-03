# SPDX-License-Identifier: Apache-2.0

PROJECT_DIR := $(CURDIR)
NUTTX_DIR := $(PROJECT_DIR)/.deps/nuttx
DEFCONFIG := $(PROJECT_DIR)/boards/mips/sf2000/configs/demo/defconfig
NUTTX_CONFIG := $(NUTTX_DIR)/.config
BOARD_MAKEDEFS := $(PROJECT_DIR)/boards/mips/sf2000/configs/demo/../../scripts/Make.defs
NUTTX_MAKEDEFS := $(NUTTX_DIR)/Make.defs
TOOLCHAIN := /root/toolchain/mipsel-mti-elf/bin/mipsel-mti-elf-
MIPSCC := $(TOOLCHAIN)gcc
MIPSLIBGCC := $(shell $(MIPSCC) -march=mips32 -mabi=32 -msoft-float \
	-print-libgcc-file-name)
MIPSLIBM := $(shell $(MIPSCC) -march=mips32 -mabi=32 -msoft-float \
	-print-file-name=libm.a)
MIPSLD := $(TOOLCHAIN)ld
OBJCOPY := $(TOOLCHAIN)objcopy
READELF := $(TOOLCHAIN)readelf
OBJDUMP := $(TOOLCHAIN)objdump
HOSTCC ?= cc
JOBS ?= $(shell nproc)
BUILD_DIR := $(PROJECT_DIR)/build
SOURCE_COMMIT := $(shell git -C $(PROJECT_DIR) rev-parse --short=12 HEAD 2>/dev/null || printf '%s' unknown)
SOURCE_DIRTY := $(shell if test -n "$$(git -C $(PROJECT_DIR) status --porcelain --untracked-files=no 2>/dev/null)"; then printf '%s' -dirty; fi)
FRONTEND_DIR ?= $(PROJECT_DIR)/../sf2000_nuttx_frontend
FRONTEND_DIR := $(abspath $(FRONTEND_DIR))
FRONTEND_COMMIT := $(shell git -C $(FRONTEND_DIR) rev-parse --short=12 HEAD 2>/dev/null || printf '%s' unknown)
FRONTEND_DIRTY := $(shell if test -n "$$(git -C $(FRONTEND_DIR) status --porcelain --untracked-files=no 2>/dev/null)"; then printf '%s' -dirty; fi)
PROSYSTEM_CORE_ARCHIVE ?=
LIBRETRO_CORE_ARCHIVE ?= $(PROSYSTEM_CORE_ARCHIVE)
LIBRETRO_CORE_PREFIX ?= prosystem
LIBRETRO_CORE_NAME ?= ProSystem
CORE_STAMP := $(shell if test -n "$(strip $(LIBRETRO_CORE_ARCHIVE))"; then \
	if test -r "$(LIBRETRO_CORE_ARCHIVE)"; then \
		sha256sum "$(LIBRETRO_CORE_ARCHIVE)" | cut -c1-6; \
	else \
		printf '%s' missing; \
	fi; \
else \
	printf '%s' smoke; \
fi)
APP_STAMP := $(if $(strip $(SF2000_NUTTX_APP)),$(strip $(SF2000_NUTTX_APP)),explorer)
BUILD_ID ?= $(SOURCE_COMMIT)-$(APP_STAMP)-$(FRONTEND_COMMIT)-$(CORE_STAMP)$(SOURCE_DIRTY)$(FRONTEND_DIRTY)
BUILD_ID_FILE := $(BUILD_DIR)/nuttx-build-id
BUILD_ID_HEADER := $(BUILD_DIR)/sf2000_build_id.h
NUTTX_PROFILE_FILE := $(BUILD_DIR)/nuttx-build-profile
NUTTX_BUILD_ARGS := EXTRAFLAGS=-I$(BUILD_DIR)
SDCARD_DIR := $(BUILD_DIR)/sdcard
BIOS_DIR := $(SDCARD_DIR)/bios
SDCARD_LOG := $(SDCARD_DIR)/log.txt
SDCARD_CONFIG := $(SDCARD_DIR)/nuttx.cfg
RAW_IMAGE := $(BUILD_DIR)/sf2000-nuttx.bin
ASD_IMAGE := $(BIOS_DIR)/bisrv.asd
ASDPACK := $(BUILD_DIR)/asdpack
QEMU_RAW_IMAGE := $(BUILD_DIR)/qemu/sf2000-nuttx-qemu.bin
QEMU_DIRECT_ASD := $(BUILD_DIR)/qemu/nuttx-direct.asd
LOADER_CFLAGS := -Os -ffreestanding -fno-builtin -nostdlib \
	-march=mips32 -mabi=32 -msoft-float -mno-abicalls -fno-pic \
	-mno-gpopt -G 0 -Wall -Wextra -Werror \
	-DLOADER_BUILD_TAG=\"$(BUILD_ID)\"
LOADER_ENTRY := $(BUILD_DIR)/nuttx-loader-entry.o
LOADER_OBJECT := $(BUILD_DIR)/nuttx-loader.o
LOADER_BLOBS := $(BUILD_DIR)/nuttx-loader-blobs.S
LOADER_BLOBS_OBJECT := $(BUILD_DIR)/nuttx-loader-blobs.o
LOADER_ELF := $(BUILD_DIR)/nuttx-loader.elf
LOADER_BIN := $(BUILD_DIR)/nuttx-loader.bin
QEMU_BIN ?= /tmp/sf2000-qemu/qemu-10.2.2/build/qemu-system-mipsel
QEMU_FIRMWARE ?= /root/sf2000_qemu/firmware/SF2000_XMC_XM25QH40B_4mbit_bugfix.bin
QEMU_LOG := $(BUILD_DIR)/qemu/nuttx-smoke.log
QEMU_CONSOLE := $(BUILD_DIR)/qemu/nuttx-smoke.console
QEMU_LOADER_ENTRY := $(BUILD_DIR)/qemu/nuttx-loader-entry.o
QEMU_LOADER_OBJECT := $(BUILD_DIR)/qemu/nuttx-loader.o
QEMU_LOADER_BLOBS := $(BUILD_DIR)/qemu/nuttx-loader-blobs.S
QEMU_LOADER_BLOBS_OBJECT := $(BUILD_DIR)/qemu/nuttx-loader-blobs.o
QEMU_LOADER_ELF := $(BUILD_DIR)/qemu/nuttx-loader.elf
QEMU_LOADER_BIN := $(BUILD_DIR)/qemu/nuttx-loader.bin
QEMU_LOADER_ASD := $(BUILD_DIR)/qemu/nuttx-loader.asd
QEMU_LOADER_LOG := $(BUILD_DIR)/qemu/nuttx-loader-smoke.log
QEMU_LOADER_CONSOLE := $(BUILD_DIR)/qemu/nuttx-loader-smoke.console
QEMU_CORE_RAW_IMAGE := $(BUILD_DIR)/qemu/sf2000-nuttx-core.bin
QEMU_CORE_ASD := $(BUILD_DIR)/qemu/nuttx-core.asd
QEMU_CORE_LOG := $(BUILD_DIR)/qemu/nuttx-core.log
QEMU_CORE_CONSOLE := $(BUILD_DIR)/qemu/nuttx-core.console
QEMU_STOCK_SD_IMAGE := $(BUILD_DIR)/qemu/nuttx-stock.sd.img
QEMU_STOCK_CHAIN_LOG := $(BUILD_DIR)/qemu/nuttx-stock-chain.log
QEMU_STOCK_CHAIN_CONSOLE := $(BUILD_DIR)/qemu/nuttx-stock-chain.console
QEMU_STOCK_PARTITION_IMAGE := $(QEMU_STOCK_SD_IMAGE)@@1048576
QEMU_MKSD ?= /root/sf2000_qemu/build/mksf2000sd

.PHONY: all config kernel raw loader asd sdcard-log sdcard-config check elf-audit \
	qemu-smoke qemu-family-smoke qemu-family-input-smoke qemu-loader-smoke qemu-core-smoke \
	qemu-stock-chain-smoke clean
.PHONY: FORCE

all: asd sdcard-log sdcard-config

config: $(NUTTX_CONFIG) $(NUTTX_MAKEDEFS)

$(NUTTX_CONFIG): $(DEFCONFIG)
	@mkdir -p $(NUTTX_DIR)
	@if test -r $@ && cmp -s $< $@; then :; else cp $< $@; fi

$(NUTTX_MAKEDEFS): $(BOARD_MAKEDEFS)
	ln -sfn $(BOARD_MAKEDEFS) $@

$(BUILD_ID_FILE): FORCE
	@mkdir -p $(BUILD_DIR)
	@if test -r $@ && test -r $(BUILD_ID_HEADER) && \
		test "$$(cat $@)" = "$(BUILD_ID)"; then :; else \
		printf '%s\n' '$(BUILD_ID)' >$@; \
		printf '%s\n' '/* Generated by the top-level build; do not edit. */' \
			'#define SF2000_BUILD_ID "$(BUILD_ID)"' >$(BUILD_ID_HEADER); \
		$(MAKE) -C $(NUTTX_DIR) clean; \
	fi

kernel: config $(BUILD_ID_FILE)
	@mkdir -p $(BUILD_DIR)
	@if test -r $(NUTTX_PROFILE_FILE) && \
		test "$$(cat $(NUTTX_PROFILE_FILE))" != physical; then \
		$(MAKE) -C $(NUTTX_DIR) clean; \
	fi
	@printf '%s\n' physical >$(NUTTX_PROFILE_FILE)
	$(if $(strip $(LIBRETRO_CORE_ARCHIVE)),\
	$(MAKE) -C $(NUTTX_DIR) FRONTEND_DIR=$(FRONTEND_DIR) \
		$(NUTTX_BUILD_ARGS) \
		LIBRETRO_CORE_ARCHIVE=$(LIBRETRO_CORE_ARCHIVE) \
		LIBRETRO_CORE_PREFIX=$(LIBRETRO_CORE_PREFIX) \
		LIBRETRO_CORE_NAME=$(LIBRETRO_CORE_NAME) \
		SF2000_NUTTX_APP=$(SF2000_NUTTX_APP) \
		SF2000_NUTTX_STORAGE_TEST=$(SF2000_NUTTX_STORAGE_TEST) \
		EXTRA_LIBS="$(MIPSLIBGCC) $(MIPSLIBM) $(LIBRETRO_CORE_ARCHIVE)" -j$(JOBS),\
	$(MAKE) -C $(NUTTX_DIR) FRONTEND_DIR=$(FRONTEND_DIR) \
		$(NUTTX_BUILD_ARGS) \
		LIBRETRO_CORE_ARCHIVE= \
		SF2000_NUTTX_APP=$(SF2000_NUTTX_APP) \
		SF2000_NUTTX_STORAGE_TEST=$(SF2000_NUTTX_STORAGE_TEST) -j$(JOBS))

raw: $(RAW_IMAGE)

$(RAW_IMAGE): kernel
	@mkdir -p $(BUILD_DIR)
	$(OBJCOPY) -O binary $(NUTTX_DIR)/nuttx $(RAW_IMAGE)

$(ASDPACK): tools/asdpack.c
	@mkdir -p $(BUILD_DIR)
	$(HOSTCC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(LOADER_ENTRY): boot/nuttx-loader-entry.S
	@mkdir -p $(BUILD_DIR)
	$(MIPSCC) $(LOADER_CFLAGS) -c $< -o $@

$(LOADER_OBJECT): boot/nuttx-loader.c $(BUILD_ID_FILE)
	@mkdir -p $(BUILD_DIR)
	$(MIPSCC) $(LOADER_CFLAGS) -std=c11 -c $< -o $@

$(LOADER_BLOBS): $(RAW_IMAGE)
	@mkdir -p $(BUILD_DIR)
	@{ \
		printf '%s\n' '.section .payload, "a"' '.balign 16' \
			'.globl nuttx_payload_start' 'nuttx_payload_start:'; \
		printf '.incbin "%s"\n' '$(abspath $(RAW_IMAGE))'; \
		printf '%s\n' '.globl nuttx_payload_end' 'nuttx_payload_end:'; \
	} > $@

$(LOADER_BLOBS_OBJECT): $(LOADER_BLOBS)
	$(MIPSCC) $(LOADER_CFLAGS) -c $< -o $@

$(LOADER_ELF): $(LOADER_ENTRY) $(LOADER_OBJECT) $(LOADER_BLOBS_OBJECT) boot/nuttx-loader.ld
	$(MIPSLD) -EL -T boot/nuttx-loader.ld -o $@ \
		$(LOADER_ENTRY) $(LOADER_OBJECT) $(LOADER_BLOBS_OBJECT)

$(LOADER_BIN): $(LOADER_ELF)
	$(OBJCOPY) -O binary $< $@

loader: $(LOADER_BIN)

$(QEMU_LOADER_ENTRY): boot/nuttx-loader-entry.S
	@mkdir -p $(dir $@)
	$(MIPSCC) $(LOADER_CFLAGS) -c $< -o $@

$(QEMU_LOADER_OBJECT): boot/nuttx-loader.c $(BUILD_ID_FILE)
	@mkdir -p $(dir $@)
	$(MIPSCC) $(LOADER_CFLAGS) -std=c11 \
		-DNUTTX_LOADER_SKIP_STORAGE -Wno-unused-function -c $< -o $@

$(QEMU_LOADER_BLOBS): $(QEMU_RAW_IMAGE)
	@mkdir -p $(dir $@)
	@{ \
		printf '%s\n' '.section .payload, "a"' '.balign 16' \
			'.globl nuttx_payload_start' 'nuttx_payload_start:'; \
		printf '.incbin "%s"\n' '$(abspath $(QEMU_RAW_IMAGE))'; \
		printf '%s\n' '.globl nuttx_payload_end' 'nuttx_payload_end:'; \
	} > $@

$(QEMU_LOADER_BLOBS_OBJECT): $(QEMU_LOADER_BLOBS)
	$(MIPSCC) $(LOADER_CFLAGS) -c $< -o $@

$(QEMU_LOADER_ELF): $(QEMU_LOADER_ENTRY) $(QEMU_LOADER_OBJECT) \
		$(QEMU_LOADER_BLOBS_OBJECT) boot/nuttx-loader.ld
	$(MIPSLD) -EL -T boot/nuttx-loader.ld -o $@ \
		$(QEMU_LOADER_ENTRY) $(QEMU_LOADER_OBJECT) $(QEMU_LOADER_BLOBS_OBJECT)

$(QEMU_LOADER_BIN): $(QEMU_LOADER_ELF)
	$(OBJCOPY) -O binary $< $@

$(QEMU_LOADER_ASD): $(QEMU_LOADER_BIN) $(ASDPACK)
	@mkdir -p $(dir $@)
	$(ASDPACK) $(QEMU_LOADER_BIN) $@
	$(ASDPACK) --check $@

asd: loader $(ASDPACK)
	@mkdir -p $(BIOS_DIR)
	$(ASDPACK) $(LOADER_BIN) $(ASD_IMAGE)
	$(ASDPACK) --check $(ASD_IMAGE)

$(QEMU_RAW_IMAGE): config $(BUILD_ID_FILE)
	@mkdir -p $(BUILD_DIR)
	@if test -r $(NUTTX_PROFILE_FILE) && \
		test "$$(cat $(NUTTX_PROFILE_FILE))" != qemu; then \
		$(MAKE) -C $(NUTTX_DIR) clean; \
	fi
	@printf '%s\n' qemu >$(NUTTX_PROFILE_FILE)
	$(MAKE) -C $(NUTTX_DIR) FRONTEND_DIR=$(FRONTEND_DIR) \
		$(NUTTX_BUILD_ARGS) \
		LIBRETRO_CORE_ARCHIVE= SF2000_NUTTX_QEMU=1 -j$(JOBS)
	@mkdir -p $(dir $@)
	$(OBJCOPY) -O binary $(NUTTX_DIR)/nuttx $@

$(QEMU_DIRECT_ASD): $(QEMU_RAW_IMAGE) $(ASDPACK)
	@mkdir -p $(dir $@)
	$(ASDPACK) $(QEMU_RAW_IMAGE) $@
	$(ASDPACK) --check $@

sdcard-log:
	@mkdir -p $(SDCARD_DIR)
	@if test -f $(SDCARD_LOG) && test "$$(stat -c %s $(SDCARD_LOG))" -eq 262144; then :; else \
		truncate -s 262144 $(SDCARD_LOG); \
	fi

sdcard-config:
	@mkdir -p $(SDCARD_DIR)
	@if test -f $(SDCARD_CONFIG); then :; else \
		{ printf '%s\n' '# NuttX file explorer configuration' \
			'# The default application starts at the SD-card root.' \
			'# content= is used only by an explicit SF2000_NUTTX_APP=libretro build.'; \
		} >$(SDCARD_CONFIG); \
	fi

check: asd sdcard-log sdcard-config
	$(MAKE) -C $(FRONTEND_DIR) -j$(JOBS) check
	$(if $(strip $(LIBRETRO_CORE_ARCHIVE)),\
	$(MAKE) -C $(NUTTX_DIR) FRONTEND_DIR=$(FRONTEND_DIR) \
		$(NUTTX_BUILD_ARGS) \
		LIBRETRO_CORE_ARCHIVE=$(LIBRETRO_CORE_ARCHIVE) \
		LIBRETRO_CORE_PREFIX=$(LIBRETRO_CORE_PREFIX) \
		LIBRETRO_CORE_NAME=$(LIBRETRO_CORE_NAME) \
		SF2000_NUTTX_APP=$(SF2000_NUTTX_APP) \
		EXTRA_LIBS="$(MIPSLIBGCC) $(MIPSLIBM) $(LIBRETRO_CORE_ARCHIVE)" -j$(JOBS),\
	$(MAKE) -C $(NUTTX_DIR) FRONTEND_DIR=$(FRONTEND_DIR) \
		$(NUTTX_BUILD_ARGS) \
		LIBRETRO_CORE_ARCHIVE= \
		SF2000_NUTTX_APP=$(SF2000_NUTTX_APP) -j$(JOBS))
	$(ASDPACK) --check $(ASD_IMAGE)
	strings -a $(ASD_IMAGE) | grep -q 'loader build=$(BUILD_ID)'
	strings -a $(ASD_IMAGE) | grep -q 'nuttx-build-$(BUILD_ID)'

elf-audit: kernel $(LOADER_ELF)
	$(READELF) -h -l $(NUTTX_DIR)/nuttx
	@test "$(shell $(READELF) -h $(NUTTX_DIR)/nuttx | sed -n 's/^  Entry point address: *//p')" = "0x80001000"
	@test "$(shell $(READELF) -h $(NUTTX_DIR)/nuttx | sed -n 's/^  Flags:.*mips32$$/mips32/p')" = "mips32"
	@test "$(shell $(OBJDUMP) -d -j .text $(NUTTX_DIR)/nuttx | grep -Ec '\\b(ext|ins|rotr|seb|seh|wsbh|synci|rdhwr|ehb)\\b')" = "0"
	@test "$(shell $(OBJDUMP) -d -j .text $(LOADER_ELF) | grep -Ec '\\bcache[[:space:]]+0x15,')" = "0"
	@test "$(shell $(READELF) -h $(LOADER_ELF) | sed -n 's/^  Entry point address: *//p')" = "0x80001000"
	@test "$(shell $(READELF) -h $(LOADER_ELF) | sed -n 's/^  Flags:.*mips32$$/mips32/p')" = "mips32"
	@test "$(shell $(OBJDUMP) -d -j .text $(LOADER_ELF) | grep -Ec '\\b(ext|ins|rotr|seb|seh|wsbh|synci|rdhwr|ehb)\\b')" = "0"

qemu-smoke: $(QEMU_DIRECT_ASD) sdcard-log
	@mkdir -p $(BUILD_DIR)/qemu
	SF2000_TRACE_GMA=1 timeout 10s $(QEMU_BIN) -M sf2000 -bios $(QEMU_FIRMWARE) \
		-kernel $(QEMU_DIRECT_ASD) -display none -serial none -monitor none \
		-d guest_errors,unimp -D $(QEMU_LOG) >$(QEMU_CONSOLE) 2>&1 || test $$? -eq 124
	grep -q 'sf2000: loaded ASD' $(QEMU_CONSOLE)
	grep -q 'sf2000: pwm2 backlight selftest ok' $(QEMU_LOG)
	grep -q 'sf2000: panel MCU GRAM prime complete' $(QEMU_LOG)
	grep -q 'sf2000: panel H3 RGB handoff complete' $(QEMU_LOG)
	grep -q 'sf2000: VOU RGB compositor latch complete' $(QEMU_CONSOLE)
	grep -q 'sf2000-nuttx: hello from NuttX' $(QEMU_LOG)
	grep -q 'value=0x81002000 name=nuttx-vector-base' $(QEMU_LOG)
	grep -q 'value=0xa1002180 name=nuttx-vector-write' $(QEMU_LOG)
	grep -q 'name=nuttx-build-' $(QEMU_LOG)
	grep -q 'value=0x00000400 name=nuttx-vectors-installed' $(QEMU_LOG)
	grep -q 'name=nuttx-irq-ready' $(QEMU_LOG)
	grep -q 'sf2000-nuttx: file explorer application' $(QEMU_LOG)
	grep -q 'name=nuttx-explorer-start' $(QEMU_LOG)
	awk '/name=nuttx-panel-te-ready/ { ready=1 } /name=nuttx-explorer-start/ && !ready { bad=1 } END { exit bad || !ready }' $(QEMU_LOG)
	grep -q 'value=0x00000004 name=nuttx-panel-te-ready' $(QEMU_LOG)
	grep -q 'value=0x00000100 name=nuttx-panel-te-latch' $(QEMU_LOG)
	awk '/name=nuttx-gma-live/ { live=1 } live && /gma-doorbell/ { bad=1 } END { exit bad }' $(QEMU_LOG)
	# The bootloader-owned scanout is primed directly; the first fetched
	# descriptor is therefore the same surface at 0xf00000.  The pre-handoff
	# descriptor transaction is still checked by nuttx-gma-submit above.
	grep -Eq 'gma-present dmba=0x00f00000 .*mode=6 rect=0,0 320x240 pitch=640' $(QEMU_LOG)
	grep -q 'value=0x00f00280 name=nuttx-gma-latched' $(QEMU_LOG)
	grep -q 'value=0x00f00000 name=nuttx-gma-latched' $(QEMU_LOG)
	grep -q 'name=nuttx-ge-ready' $(QEMU_LOG)
	grep -q 'value=0x00000001 name=nuttx-ge-frame' $(QEMU_LOG)
	! grep -Eq 'name=nuttx-ge-(copy-fail|cpu-fallback)|GE doorbell while GE clock is gated' $(QEMU_LOG) $(QEMU_CONSOLE)
	grep -q 'sf2000: panel TE/RAMWR rearm complete count=4' $(QEMU_LOG)
	! grep -Eq 'panel TE/RAMWR rearm (continued after conditioning|streaming)' $(QEMU_LOG)
	grep -q 'name=nuttx-panel-te-ready' $(QEMU_LOG)
	grep -q 'value=0x00137002 name=nuttx-vou-final-ctrl' $(QEMU_LOG)
	grep -q 'value=0x00000015 name=nuttx-vou-final-mode' $(QEMU_LOG)
	grep -q 'value=0xb6060606 name=nuttx-rgb-pad-clock' $(QEMU_LOG)
	grep -q 'value=0x01060600 name=nuttx-rgb-pad-sync' $(QEMU_LOG)
	! grep -Eq 'panel TE pad is not GPIO input|RGB pad mux incomplete|VOU raster disconnected|GMA scanout while panel|panel TE/RAMWR rearm continued after conditioning|RGB handoff missing post-prime panel reset|VOU RGB latch before ordered final timing sequence' $(QEMU_LOG)
	! grep -Eq 'audio DMA format selftest failed|audio guest DMA active.*configured=0|unexpected|assert|SF2000: exception' $(QEMU_LOG) $(QEMU_CONSOLE)

qemu-family-smoke: $(QEMU_DIRECT_ASD)
	@mkdir -p $(BUILD_DIR)/qemu
	@set -e; \
	for contract in \
		'sf2000 1 00858552 70 00010001 09100800 0000ff41' \
		'gb300 2 00009306 28 00020002 0b110800 0000ff01' \
		'sf2000-gb300-screen 1 00009306 28 00010002 09100800 0000ff41' \
		'gb300-sf2000-screen 2 00858552 70 00020001 0b110800 0000ff01'; do \
		set -- $$contract; profile=$$1; board=$$2; panel=$$3; madctl=$$4; \
		variant=$$5; dma=$$6; i2s=$$7; \
		log='$(BUILD_DIR)'/qemu/nuttx-$$profile.log; \
		console='$(BUILD_DIR)'/qemu/nuttx-$$profile.console; \
		SF2000_TRACE_GMA=1 timeout 10s '$(QEMU_BIN)' \
			-M sf2000,board-profile=$$profile -bios '$(QEMU_FIRMWARE)' \
			-kernel '$(QEMU_DIRECT_ASD)' -display none -serial none \
			-monitor none -d guest_errors,unimp -D $$log >$$console 2>&1 || \
			test $$? -eq 124; \
		grep -q "value=0x0000000$$board name=nuttx-device-board" $$log; \
		grep -q "value=0x$$panel name=nuttx-device-panel" $$log; \
		grep -q "value=0x000000$$madctl name=nuttx-panel-madctl" $$log; \
		grep -q "value=0x$$variant name=nuttx-device-variant" $$log; \
		grep -q "value=0x0000000$$board name=nuttx-input-route" $$log; \
		grep -q "value=0x0000000$$board name=nuttx-audio-route" $$log; \
		grep -q "value=0x$$dma name=nuttx-audio-dma" $$log; \
		grep -q "value=0x$$i2s name=nuttx-audio-i2s" $$log; \
		grep -q "panel MADCTL=0x$$madctl board=$$profile" $$log; \
		grep -q 'panel MCU GRAM prime complete pixels=76800' $$log; \
		grep -q 'panel H3 RGB handoff complete' $$log; \
		grep -q 'name=nuttx-explorer-start' $$log; \
		! grep -Eq 'audio guest DMA active.*configured=0|panel entered RGB mode before|invalid|unexpected|assert|SF2000: exception' $$log $$console; \
	done

qemu-family-input-smoke: $(QEMU_DIRECT_ASD)
	@mkdir -p $(BUILD_DIR)/qemu
	@set -e; \
	for profile in sf2000 gb300; do \
		log='$(BUILD_DIR)'/qemu/nuttx-input-$$profile.log; \
		console='$(BUILD_DIR)'/qemu/nuttx-input-$$profile.console; \
		(sleep 6; printf 'sendkey down 500\n'; sleep 1; printf 'quit\n') | \
			'$(QEMU_BIN)' -M sf2000,board-profile=$$profile \
			-bios '$(QEMU_FIRMWARE)' -kernel '$(QEMU_DIRECT_ASD)' \
			-display none -serial none -monitor stdio -d guest_errors,unimp \
			-D $$log >$$console 2>&1; \
		grep -q 'value=0x00000020 name=nuttx-input-state' $$log; \
		grep -q 'value=0x00000000 name=nuttx-input-state' $$log; \
		! grep -Eq 'unexpected|assert|SF2000: exception' $$log $$console; \
	done

qemu-loader-smoke: $(QEMU_LOADER_ASD)
	@mkdir -p $(BUILD_DIR)/qemu
	SF2000_TRACE_GMA=1 timeout 10s $(QEMU_BIN) -M sf2000 -bios $(QEMU_FIRMWARE) \
		-kernel $(QEMU_LOADER_ASD) -display none -serial none -monitor none \
		-d guest_errors,unimp -D $(QEMU_LOADER_LOG) >$(QEMU_LOADER_CONSOLE) 2>&1 || test $$? -eq 124
	grep -q 'sf2000: loaded ASD' $(QEMU_LOADER_CONSOLE)
	grep -q 'nuttx-loader: handoff copied' $(QEMU_LOADER_LOG)
	grep -q 'sf2000-nuttx: hello from NuttX' $(QEMU_LOADER_LOG)
	grep -q 'sf2000-nuttx: file explorer application' $(QEMU_LOADER_LOG)
	grep -q 'name=nuttx-explorer-start' $(QEMU_LOADER_LOG)
	awk '/name=nuttx-panel-te-ready/ { ready=1 } /name=nuttx-explorer-start/ && !ready { bad=1 } END { exit bad || !ready }' $(QEMU_LOADER_LOG)
	grep -q 'value=0x00000004 name=nuttx-panel-te-ready' $(QEMU_LOADER_LOG)
	awk '/name=nuttx-gma-live/ { live=1 } live && /gma-doorbell/ { bad=1 } END { exit bad }' $(QEMU_LOADER_LOG)
	! grep -Eq 'VOU RGB latch before ordered final timing sequence|unexpected|assert|SF2000: exception' $(QEMU_LOADER_LOG)

qemu-core-smoke: $(ASDPACK) $(BUILD_ID_FILE)
	@test -n "$(strip $(LIBRETRO_CORE_ARCHIVE))" || \
		{ echo 'set LIBRETRO_CORE_ARCHIVE to a prefixed MIPS32r1 core archive' >&2; exit 2; }
	$(MAKE) -C $(NUTTX_DIR) clean
	$(MAKE) -C $(NUTTX_DIR) FRONTEND_DIR=$(FRONTEND_DIR) \
		$(NUTTX_BUILD_ARGS) \
		LIBRETRO_CORE_ARCHIVE=$(LIBRETRO_CORE_ARCHIVE) \
		LIBRETRO_CORE_PREFIX=$(LIBRETRO_CORE_PREFIX) \
		LIBRETRO_CORE_NAME=$(LIBRETRO_CORE_NAME) \
		SF2000_NUTTX_QEMU=1 \
		SF2000_NUTTX_APP=libretro \
		EXTRA_LIBS="$(MIPSLIBGCC) $(MIPSLIBM) $(LIBRETRO_CORE_ARCHIVE)" -j$(JOBS)
	@mkdir -p $(dir $(QEMU_CORE_RAW_IMAGE))
	$(OBJCOPY) -O binary $(NUTTX_DIR)/nuttx $(QEMU_CORE_RAW_IMAGE)
	$(ASDPACK) $(QEMU_CORE_RAW_IMAGE) $(QEMU_CORE_ASD)
	$(ASDPACK) --check $(QEMU_CORE_ASD)
	SF2000_TRACE_GMA=1 timeout 10s $(QEMU_BIN) -M sf2000 -bios $(QEMU_FIRMWARE) \
		-kernel $(QEMU_CORE_ASD) -display none -serial none -monitor none \
		-d guest_errors,unimp -D $(QEMU_CORE_LOG) >$(QEMU_CORE_CONSOLE) 2>&1 || test $$? -eq 124
	grep -q 'sf2000: loaded ASD' $(QEMU_CORE_CONSOLE)
	grep -q 'sf2000-nuttx: .* core linked' $(QEMU_CORE_LOG)
	grep -q 'name=nuttx-vectors-installed' $(QEMU_CORE_LOG)
	grep -q 'name=nuttx-build-' $(QEMU_CORE_LOG)
	grep -q 'sf2000-nuttx: uart=' $(QEMU_CORE_LOG)
	grep -q 'gma-present dmba=0x00f00000 .*320x240 pitch=640' $(QEMU_CORE_LOG)
	! grep -Eq 'VOU RGB latch before ordered final timing sequence|unexpected|assert|SF2000: exception' $(QEMU_CORE_LOG) $(QEMU_CORE_CONSOLE)

qemu-stock-chain-smoke: FORCE
	@test -x "$(QEMU_MKSD)" || \
		{ echo "missing QEMU SD image helper: $(QEMU_MKSD)" >&2; exit 2; }
	$(MAKE) -C $(NUTTX_DIR) clean
	$(MAKE) SF2000_NUTTX_STORAGE_TEST=1 asd
	@mkdir -p $(BUILD_DIR)/qemu
	$(QEMU_MKSD) $(ASD_IMAGE) $(QEMU_STOCK_SD_IMAGE) fat32
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' testdata/qemu-nuttx.cfg ::NUTTX.CFG
	mmd -i '$(QEMU_STOCK_PARTITION_IMAGE)' ::A7800
	mmd -i '$(QEMU_STOCK_PARTITION_IMAGE)' ::sf2000
	mlabel -i '$(QEMU_STOCK_PARTITION_IMAGE)' ::sf2000
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' testdata/qemu-nuttx.cfg '::sf2000/NUTTX.CFG'
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' $(ASD_IMAGE) '::A7800/Double Dragon (USA).bin'
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' $(ASD_IMAGE) '::Double Dragon (USA).bin'
	SF2000_SDIO_STALL_ONCE_LBA=0x1a20 \
		timeout 25s $(QEMU_BIN) -M sf2000 \
		-bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(QEMU_STOCK_SD_IMAGE),format=raw \
		-display none -serial none -monitor none \
		-d guest_errors,unimp -D $(QEMU_STOCK_CHAIN_LOG) \
		>$(QEMU_STOCK_CHAIN_CONSOLE) 2>&1 || test $$? -eq 124
	grep -q 'sf2000: loaded' $(QEMU_STOCK_CHAIN_CONSOLE)
	grep -q 'name=nuttx-explorer-start' $(QEMU_STOCK_CHAIN_LOG)
	awk '/name=nuttx-panel-te-ready/ { ready=1 } /name=nuttx-explorer-start/ && !ready { bad=1 } END { exit bad || !ready }' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000004 name=nuttx-panel-te-ready' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000006 name=nuttx-explorer-directory' $(QEMU_STOCK_CHAIN_LOG)
	grep -Eq 'name=nuttx-path-ex-[0-9a-f]{2}:Double Dra' $(QEMU_STOCK_CHAIN_LOG)
	grep -Eq 'name=nuttx-path-ex-[0-9a-f]{2}:\(USA\).bin' $(QEMU_STOCK_CHAIN_LOG)
	grep -Eq 'name=nuttx-path-ex-[0-9a-f]{2}:A7800' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000003 name=nuttx-storage-mount-type' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000000 name=nuttx-storage-mount-pdrv' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000002 name=nuttx-storage-mount-id' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000001 name=nuttx-storage-probe' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'name=nuttx-storage-probe-cluster' $(QEMU_STOCK_CHAIN_LOG)
	grep -Eq 'value=0x[0-9a-f]+ name=nuttx-storage-probe-file' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'name=nuttx-storage-manual-open' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'name=nuttx-storage-manual-ok' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00800010 name=nuttx-sdio-cache-fixed' $(QEMU_STOCK_CHAIN_LOG)
	grep -Eq 'value=0x[0-9a-f]*[02468ace]00 name=nuttx-storage-sector-buffer' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000008 name=nuttx-storage-stress' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000100 name=nuttx-storage-unique' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'name=nuttx-sdio-timeout' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'name=nuttx-sdio-recovered' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'sdio injected one-shot stall lba=6688' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'SDIO host IP reset' $(QEMU_STOCK_CHAIN_CONSOLE)
	! grep -q 'SDIO data command missing DMA mode' $(QEMU_STOCK_CHAIN_LOG)
	! grep -q 'name=nuttx-storage-mount-call' $(QEMU_STOCK_CHAIN_LOG)
	! grep -q 'name=nuttx-storage-open-call' $(QEMU_STOCK_CHAIN_LOG)
	! grep -q 'name=nuttx-storage-qemu' $(QEMU_STOCK_CHAIN_LOG)
	! grep -Eq 'VOU RGB latch before ordered final timing sequence|unexpected|assert|SF2000: exception' \
		$(QEMU_STOCK_CHAIN_LOG) $(QEMU_STOCK_CHAIN_CONSOLE)

clean:
	rm -f $(RAW_IMAGE) $(ASD_IMAGE) $(ASDPACK) $(BUILD_ID_FILE) $(BUILD_ID_HEADER) $(SDCARD_LOG) $(SDCARD_CONFIG) \
		$(QEMU_RAW_IMAGE) $(QEMU_DIRECT_ASD) \
		$(QEMU_LOADER_ENTRY) $(QEMU_LOADER_OBJECT) \
		$(QEMU_LOADER_BLOBS) $(QEMU_LOADER_BLOBS_OBJECT) \
		$(QEMU_LOADER_ELF) $(QEMU_LOADER_BIN) $(QEMU_LOADER_ASD) \
		$(QEMU_CORE_RAW_IMAGE) $(QEMU_CORE_ASD) $(QEMU_STOCK_SD_IMAGE) \
		$(LOADER_ENTRY) $(LOADER_OBJECT) $(LOADER_BLOBS) \
		$(LOADER_BLOBS_OBJECT) $(LOADER_ELF) $(LOADER_BIN)
