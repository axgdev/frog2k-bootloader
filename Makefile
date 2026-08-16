# SPDX-License-Identifier: Apache-2.0

PROJECT_DIR := $(CURDIR)
NUTTX_DIR := $(PROJECT_DIR)/.deps/nuttx
APPS_DIR := $(PROJECT_DIR)/.deps/apps
DEFCONFIG := $(PROJECT_DIR)/boards/mips/sf2000/configs/demo/defconfig
NUTTX_CONFIG := $(NUTTX_DIR)/.config
BOARD_MAKEDEFS := $(PROJECT_DIR)/boards/mips/sf2000/configs/demo/../../scripts/Make.defs
NUTTX_MAKEDEFS := $(NUTTX_DIR)/Make.defs
# Optional machine-local overrides (toolchain prefix, QEMU paths used by the
# smoke targets).  Create a local.mk in this directory; it is git-ignored and
# never committed, so the repository stays portable.
-include $(PROJECT_DIR)/local.mk
# MIPS toolchain resolution.  The prefix must end in '-' and is chosen in
# this order:
#   1. TOOLCHAIN_PREFIX=... on the command line or in local.mk
#   2. `make toolchain` unpacks the frog-toolchain into .deps/toolchain
#   3. mipsel-mti-elf-gcc found on PATH
TOOLCHAIN_LOCAL := $(PROJECT_DIR)/.deps/toolchain/mipsel-mti-elf/bin/mipsel-mti-elf-
TOOLCHAIN_PREFIX ?= $(strip $(if $(wildcard $(TOOLCHAIN_LOCAL)gcc),\
	$(TOOLCHAIN_LOCAL),$(shell command -v mipsel-mti-elf-gcc 2>/dev/null \
	| sed 's/gcc$$//')))
TOOLCHAIN := $(TOOLCHAIN_PREFIX)
# The toolchain is only needed by the compile/link rules, not by `make deps`
# or `make toolchain`.  CHECK_TOOLCHAIN is prepended to those recipes so a
# missing compiler fails with a helpful message instead of silently falling
# back to the host `gcc`.
CHECK_TOOLCHAIN = @if test -z "$(TOOLCHAIN_PREFIX)"; then \
	echo 'error: no MIPS toolchain found' >&2; \
	echo '  set TOOLCHAIN_PREFIX=... (e.g. /opt/toolchains/mipsel-mti-elf/bin/mipsel-mti-elf-)' >&2; \
	echo '  or run `make toolchain` to fetch the frog-toolchain,' >&2; \
	echo '  or put mipsel-mti-elf-gcc on PATH' >&2; exit 2; \
	fi
CCACHE ?= $(shell command -v ccache 2>/dev/null)
MIPSCC_RAW := $(TOOLCHAIN)gcc
MIPSCC := $(if $(CCACHE),$(CCACHE) ,)$(MIPSCC_RAW)
MIPSLD := $(TOOLCHAIN)ld
OBJCOPY := $(TOOLCHAIN)objcopy
READELF := $(TOOLCHAIN)readelf
OBJDUMP := $(TOOLCHAIN)objdump
HOSTCC ?= cc
JOBS ?= $(shell nproc)
# SDIO handoff policy: LEAVE (card stays selected on the live 25 MHz / 4-bit
# bus - the stock bisrv -> vendor app boundary) is the unconditional policy in
# sf2000_sdio_handoff_reset().  Runs 322/338 proved both the clock-stopped and
# clocked-bus A/B variants could wedge UniFrog's ROM FatFs re-mount, so the
# variant flags were removed.
SF2000_NUTTX_STORAGE_COMPARE ?= 0
BUILD_DIR := $(PROJECT_DIR)/build
SOURCE_COMMIT := $(shell git -C $(PROJECT_DIR) rev-parse --short=12 HEAD 2>/dev/null || printf '%s' unknown)
SOURCE_DIRTY := $(shell if test -n "$$(git -C $(PROJECT_DIR) status --porcelain --untracked-files=no 2>/dev/null)"; then printf '%s' -dirty; fi)
# The UI frontend is vendored in this repository (frontend/), so the build
# has no source dependency outside sf2000_bootloader except the toolchain.
FRONTEND_DIR := $(PROJECT_DIR)/frontend
CORE_STAMP := none
APP_STAMP := bootloader
STORAGE_STAMP := native$(if $(filter 1 y yes,$(SF2000_NUTTX_STORAGE_COMPARE)),-compare,)$(if $(filter 1 y yes,$(SF2000_NUTTX_STORAGE_TEST)),-test,)
BUILD_ID ?= $(SOURCE_COMMIT)-$(APP_STAMP)-$(CORE_STAMP)-$(STORAGE_STAMP)$(SOURCE_DIRTY)
BUILD_ID_FILE := $(BUILD_DIR)/nuttx-build-id
BUILD_ID_HEADER := $(BUILD_DIR)/sf2000_build_id.h
NUTTX_PROFILE_FILE := $(BUILD_DIR)/nuttx-build-profile
NUTTX_PHYSICAL_PROFILE := physical|storage=$(STORAGE_STAMP)|frontend=$(FRONTEND_DIR)
NUTTX_QEMU_PROFILE := qemu|storage=$(STORAGE_STAMP)|frontend=$(FRONTEND_DIR)
NUTTX_BUILD_ARGS := EXTRAFLAGS=-I$(BUILD_DIR)
NUTTX_CCACHE_ARG := CCACHE=$(CCACHE)
SDCARD_DIR := $(BUILD_DIR)/sdcard
BIOS_DIR := $(SDCARD_DIR)/bios
BOOTLOADER_DIR := $(SDCARD_DIR)/system/bootloader
SDCARD_LOG := $(BOOTLOADER_DIR)/bootlog.txt
SDCARD_BOOT_CONFIG := $(BOOTLOADER_DIR)/boot.cfg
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
# The variables below are needed only by the qemu-* smoke targets (not by
# make asd / make check / make elf-audit).  QEMU, the stock firmware blob,
# the SD-image helper, and the OS payloads all live outside this repository;
# override them on the command line or in a git-ignored local.mk when
# running the smokes.  Leave unset to skip the qemu targets.
QEMU_BIN ?=
QEMU_FIRMWARE ?=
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
QEMU_STOCK_SD_IMAGE := $(BUILD_DIR)/qemu/nuttx-stock.sd.img
QEMU_STOCK_CHAIN_LOG := $(BUILD_DIR)/qemu/nuttx-stock-chain.log
QEMU_STOCK_CHAIN_CONSOLE := $(BUILD_DIR)/qemu/nuttx-stock-chain.console
QEMU_STOCK_LOG_EXTRACT := $(BUILD_DIR)/qemu/nuttx-stock-log.txt
QEMU_STOCK_PARTITION_IMAGE := $(QEMU_STOCK_SD_IMAGE)@@1048576
QEMU_STOCK_FS ?= fat32
QEMU_STOCK_STALL_LBA ?= 6688
QEMU_STOCK_STALL_LBA_HEX ?= 0x1a20
QEMU_STOCK_STALE_LBA ?=
QEMU_STOCK_CORRUPT_FAT_PRIMARY ?=
QEMU_STOCK_CORRUPT_FAT_ALTERNATE ?=
QEMU_STOCK_BACKEND ?= 1
QEMU_STOCK_SDIO_STRICT_NATIVE ?= 1
QEMU_STOCK_SDIO_TERMINAL_STATUS ?= e8
QEMU_STOCK_SDIO_TERMINAL_IRQ ?= 6c
QEMU_STOCK_SDIO_CMD8_LEGACY ?= 0
QEMU_STOCK_SDIO_CMD8_MALFORMED ?= 0
QEMU_MKSD ?=
LINUX_ASD ?=
LINUX_BIN ?=
STOCK_ASD ?=
UNIFROG_ASD ?=
UNIFROG_BIN ?=
QEMU_UNIFROG_ASD_SD_IMAGE := $(BUILD_DIR)/qemu/nuttx-unifrog-asd.sd.img
QEMU_UNIFROG_BIN_SD_IMAGE := $(BUILD_DIR)/qemu/nuttx-unifrog-bin.sd.img
QEMU_UNIFROG_ASD_PARTITION := $(QEMU_UNIFROG_ASD_SD_IMAGE)@@1048576
QEMU_UNIFROG_BIN_PARTITION := $(QEMU_UNIFROG_BIN_SD_IMAGE)@@1048576

.PHONY: all config kernel raw loader asd sdcard-log \
	sdcard-boot-config check elf-audit deps toolchain \
	qemu-env-check qemu-smoke qemu-family-smoke qemu-family-input-smoke qemu-loader-smoke \
	qemu-stock-chain-smoke qemu-stock-chain-smoke-fat16 \
	qemu-stock-chain-stale-dma-smoke \
	qemu-stock-chain-fresh-fat-smoke \
	qemu-stock-chain-legacy-smoke \
	qemu-stock-chain-malformed-cmd8-smoke \
	qemu-stock-chain-no-r3-done-smoke \
	qemu-stock-chain-compare-smoke qemu-boot-config-smoke \
	qemu-boot-delay-smoke \
	qemu-linux-handoff-smoke qemu-unifrog-handoff-smoke \
	qemu-unifrog-asd-handoff-smoke qemu-unifrog-bin-handoff-smoke \
	qemu-mkdir-write-smoke clean
.PHONY: FORCE

all: asd sdcard-log sdcard-boot-config

# ---- dependency checkout (NuttX + apps) ----
#
# NuttX is pinned to the latest release tag and fetched as a shallow,
# partial (blobless) clone with a sparse checkout that keeps only the MIPS
# architecture sources plus the build machinery every architecture needs
# (each arch keeps its Kconfig, the heavy src/ and include/ trees of the
# other architectures are dropped).  apps is the same release tag, sparse
# down to the platform support the build actually links.
NUTTX_REPO ?= https://github.com/apache/nuttx.git
NUTTX_REF ?= nuttx-13.0.0
APPS_REPO ?= https://github.com/apache/nuttx-apps.git
APPS_REF ?= nuttx-13.0.0
NUTTX_ARCH_EXCLUDE := arm arm64 avr ceva hc misoc or1k renesas risc-v sim sparc \
	tricore x86 x86_64 xtensa z16 z80
NUTTX_SPARSE_ARCH := $(foreach a,$(NUTTX_ARCH_EXCLUDE),\
	'!/arch/$(a)/src' '!/arch/$(a)/include')
NUTTX_SPARSE := '/*' $(NUTTX_SPARSE_ARCH) '!/Documentation' '!/cmake' \
	'!/staging' '!/boards' '/boards/Kconfig' '/boards/dummy/dummy_kconfig' \
	'/boards/Makefile' '/boards/dummy.c' '/boards/Board.mk'
APPS_SPARSE_EXCLUDE := examples graphics testing system games netutils \
	interpreters industry crypto wireless lte audioutils benchmarks boot \
	builtin canutils cmake database fsutils inertial logging math \
	mlearning nshlib sdr tee videoutils
APPS_SPARSE := '/*' $(foreach a,$(APPS_SPARSE_EXCLUDE),'!/$(a)')

# The sparse layout is enforced even for an existing checkout that is
# already at the pinned tag (e.g. a full clone someone made by hand):
# sparse-checkout set is idempotent and prunes the other architectures.
deps:
	@mkdir -p $(dir $(NUTTX_DIR))
	@if test -d $(NUTTX_DIR)/.git && \
	   test "$$(git -C $(NUTTX_DIR) describe --tags --exact-match 2>/dev/null)" = '$(NUTTX_REF)'; then \
		echo "nuttx already checked out at $(NUTTX_REF)"; \
		git -C $(NUTTX_DIR) sparse-checkout set --no-cone $(NUTTX_SPARSE); \
	else \
		rm -rf $(NUTTX_DIR); \
		git clone --depth 1 --branch $(NUTTX_REF) --filter=blob:none --sparse \
			$(NUTTX_REPO) $(NUTTX_DIR) && \
		git -C $(NUTTX_DIR) sparse-checkout set --no-cone $(NUTTX_SPARSE); \
	fi
	@mkdir -p $(dir $(APPS_DIR))
	@if test -d $(APPS_DIR)/.git && \
	   test "$$(git -C $(APPS_DIR) describe --tags --exact-match 2>/dev/null)" = '$(APPS_REF)'; then \
		echo "apps already checked out at $(APPS_REF)"; \
		git -C $(APPS_DIR) sparse-checkout set --no-cone $(APPS_SPARSE); \
	else \
		rm -rf $(APPS_DIR); \
		git clone --depth 1 --branch $(APPS_REF) --filter=blob:none --sparse \
			$(APPS_REPO) $(APPS_DIR) && \
		git -C $(APPS_DIR) sparse-checkout set --no-cone $(APPS_SPARSE); \
	fi

# ---- toolchain fetch ----
#
# Downloads the frog-toolchain release for the current host architecture
# (arm64 or x86_64, statically linked so no host libc is needed) and unpacks
# it under .deps/toolchain.  The build auto-detects this location; you can
# also override TOOLCHAIN_PREFIX to reuse an existing compiler.
TOOLCHAIN_RELEASE := toolchain-nuttx-static-$(if $(filter aarch64 arm64,$(shell uname -m)),arm64,x86_64)-gcc15.2.0-binutils2.45-nolibc
TOOLCHAIN_URL := https://github.com/axgdev/frog-toolchain/releases/download/v1.2.0/$(TOOLCHAIN_RELEASE).tar.xz

$(TOOLCHAIN_LOCAL)gcc:
	@mkdir -p $(PROJECT_DIR)/.deps/toolchain
	@echo "Fetching $(TOOLCHAIN_URL)"
	curl -fSL -o $(PROJECT_DIR)/.deps/frog-toolchain.tar.xz $(TOOLCHAIN_URL)
	tar -xJf $(PROJECT_DIR)/.deps/frog-toolchain.tar.xz \
		-C $(PROJECT_DIR)/.deps/toolchain
	rm -f $(PROJECT_DIR)/.deps/frog-toolchain.tar.xz
	@test -x $@

toolchain: $(TOOLCHAIN_LOCAL)gcc

config: deps $(NUTTX_CONFIG) $(NUTTX_MAKEDEFS)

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
	fi

kernel: config $(BUILD_ID_FILE)
	$(CHECK_TOOLCHAIN)
	@mkdir -p $(BUILD_DIR)
	# Only clean when switching between the physical and qemu build
	# profiles.  A fresh checkout has no objects (and no arch/.../chip
	# symlink yet), so it must not run NuttX's clean target.
	@if test -r $(NUTTX_PROFILE_FILE) && \
		test "$$(cat $(NUTTX_PROFILE_FILE))" != '$(NUTTX_PHYSICAL_PROFILE)' && \
		test -e $(NUTTX_DIR)/arch/mips/src/chip; then \
		$(MAKE) -C $(NUTTX_DIR) clean; \
	fi
	@if ! test -r $(NUTTX_PROFILE_FILE) || \
		test "$$(cat $(NUTTX_PROFILE_FILE))" != '$(NUTTX_PHYSICAL_PROFILE)'; then \
		printf '%s\n' '$(NUTTX_PHYSICAL_PROFILE)' >$(NUTTX_PROFILE_FILE); \
	fi
	$(MAKE) -C $(NUTTX_DIR) FRONTEND_DIR=$(FRONTEND_DIR) \
		CROSSDEV=$(TOOLCHAIN) \
		$(NUTTX_BUILD_ARGS) \
		$(NUTTX_CCACHE_ARG) \
		LIBRETRO_CORE_ARCHIVE= \
		SF2000_NUTTX_STORAGE_TEST=$(SF2000_NUTTX_STORAGE_TEST) \
		SF2000_NUTTX_STORAGE_COMPARE=$(SF2000_NUTTX_STORAGE_COMPARE) -j$(JOBS)

raw: $(RAW_IMAGE)

$(RAW_IMAGE): kernel
	@mkdir -p $(BUILD_DIR)
	$(OBJCOPY) -O binary $(NUTTX_DIR)/nuttx $(RAW_IMAGE)

$(ASDPACK): tools/asdpack.c
	@mkdir -p $(BUILD_DIR)
	$(HOSTCC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(LOADER_ENTRY): boot/nuttx-loader-entry.S
	$(CHECK_TOOLCHAIN)
	@mkdir -p $(BUILD_DIR)
	$(MIPSCC) $(LOADER_CFLAGS) -c $< -o $@

$(LOADER_OBJECT): boot/nuttx-loader.c $(BUILD_ID_FILE)
	$(CHECK_TOOLCHAIN)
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
	$(CHECK_TOOLCHAIN)
	$(MIPSCC) $(LOADER_CFLAGS) -c $< -o $@

$(LOADER_ELF): $(LOADER_ENTRY) $(LOADER_OBJECT) $(LOADER_BLOBS_OBJECT) boot/nuttx-loader.ld
	$(MIPSLD) -EL -T boot/nuttx-loader.ld -o $@ \
		$(LOADER_ENTRY) $(LOADER_OBJECT) $(LOADER_BLOBS_OBJECT)

$(LOADER_BIN): $(LOADER_ELF)
	$(OBJCOPY) -O binary $< $@

loader: $(LOADER_BIN)

$(QEMU_LOADER_ENTRY): boot/nuttx-loader-entry.S
	$(CHECK_TOOLCHAIN)
	@mkdir -p $(dir $@)
	$(MIPSCC) $(LOADER_CFLAGS) -c $< -o $@

$(QEMU_LOADER_OBJECT): boot/nuttx-loader.c $(BUILD_ID_FILE)
	$(CHECK_TOOLCHAIN)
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
	$(CHECK_TOOLCHAIN)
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
	# Only clean when switching between the physical and qemu build
	# profiles; a fresh checkout must not run NuttX's clean target before
	# the arch/.../chip symlink exists (chip/Make.defs would be missing).
	@if test -r $(NUTTX_PROFILE_FILE) && \
		test "$$(cat $(NUTTX_PROFILE_FILE))" != '$(NUTTX_QEMU_PROFILE)' && \
		test -e $(NUTTX_DIR)/arch/mips/src/chip; then \
		$(MAKE) -C $(NUTTX_DIR) clean; \
	fi
	@if ! test -r $(NUTTX_PROFILE_FILE) || \
		test "$$(cat $(NUTTX_PROFILE_FILE))" != '$(NUTTX_QEMU_PROFILE)'; then \
		printf '%s\n' '$(NUTTX_QEMU_PROFILE)' >$(NUTTX_PROFILE_FILE); \
	fi
	$(MAKE) -C $(NUTTX_DIR) FRONTEND_DIR=$(FRONTEND_DIR) \
		CROSSDEV=$(TOOLCHAIN) \
		$(NUTTX_BUILD_ARGS) \
		$(NUTTX_CCACHE_ARG) \
		LIBRETRO_CORE_ARCHIVE= SF2000_NUTTX_QEMU=1 \
		SF2000_NUTTX_STORAGE_COMPARE=$(SF2000_NUTTX_STORAGE_COMPARE) -j$(JOBS)
	@mkdir -p $(dir $@)
	$(OBJCOPY) -O binary $(NUTTX_DIR)/nuttx $@

$(QEMU_DIRECT_ASD): $(QEMU_RAW_IMAGE) $(ASDPACK)
	@mkdir -p $(dir $@)
	$(ASDPACK) $(QEMU_RAW_IMAGE) $@
	$(ASDPACK) --check $@

sdcard-log:
	@mkdir -p $(dir $(SDCARD_LOG))
	@if test -f $(SDCARD_LOG) && test "$$(stat -c %s $(SDCARD_LOG))" -eq 262144; then :; else \
		truncate -s 262144 $(SDCARD_LOG); \
	fi

sdcard-boot-config:
	@mkdir -p $(dir $(SDCARD_BOOT_CONFIG))
	@if test -f $(SDCARD_BOOT_CONFIG); then :; else \
		{ printf '%s\n' '2'; } >$(SDCARD_BOOT_CONFIG); \
	fi

check: asd sdcard-log sdcard-boot-config
	@test "$$(sed -n '1p' $(SDCARD_BOOT_CONFIG))" = 2
	@test "$$(wc -l <$(SDCARD_BOOT_CONFIG))" -ge 1
	$(MAKE) -C $(FRONTEND_DIR) -j$(JOBS) check
	$(MAKE) -C $(NUTTX_DIR) FRONTEND_DIR=$(FRONTEND_DIR) \
		CROSSDEV=$(TOOLCHAIN) \
		$(NUTTX_BUILD_ARGS) \
		LIBRETRO_CORE_ARCHIVE= \
		SF2000_NUTTX_STORAGE_TEST=$(SF2000_NUTTX_STORAGE_TEST) \
		SF2000_NUTTX_STORAGE_COMPARE=$(SF2000_NUTTX_STORAGE_COMPARE) -j$(JOBS)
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

qemu-env-check:
	@test -n "$(QEMU_BIN)" || { \
		echo "error: qemu-* targets need QEMU_BIN (set it in local.mk," >&2; \
		echo "       see the variable block at the top of the Makefile)" >&2; \
		exit 2; \
	}
	@test -n "$(QEMU_FIRMWARE)" || { \
		echo "error: qemu-* targets need QEMU_FIRMWARE (set it in local.mk," >&2; \
		echo "       see the variable block at the top of the Makefile)" >&2; \
		exit 2; \
	}

qemu-smoke: $(QEMU_DIRECT_ASD) sdcard-log qemu-env-check
	@mkdir -p $(BUILD_DIR)/qemu
	SF2000_TRACE_GMA=1 timeout 10s $(QEMU_BIN) -M sf2000 -bios $(QEMU_FIRMWARE) \
		-kernel $(QEMU_DIRECT_ASD) -display none -serial none -monitor none \
		-d guest_errors,unimp -D $(QEMU_LOG) >$(QEMU_CONSOLE) 2>&1 || test $$? -eq 124
	grep -q 'sf2000: loaded ASD' $(QEMU_CONSOLE)
	grep -q 'sf2000: pwm2 backlight selftest ok' $(QEMU_LOG)
	grep -q 'sf2000: panel MCU GRAM prime complete' $(QEMU_LOG)
	grep -q 'sf2000: panel H3 RGB handoff complete' $(QEMU_LOG)
	grep -q 'sf2000: VOU RGB compositor latch complete' $(QEMU_CONSOLE)
	grep -q 'sf2000-bootloader: file explorer application' $(QEMU_LOG)
	# QEMU boots the no-handoff configuration, so CP0 EBase is 0x80000000
	# (see sf2000.c reset: the physical ROM leaves 0x81002000 only when the
	# ROM call table handoff state is live).  The guest installs its vector
	# window at whatever EBase the CPU reports, so assert the QEMU values.
	grep -q 'value=0x80000000 name=nuttx-vector-base' $(QEMU_LOG)
	grep -q 'value=0xa0000180 name=nuttx-vector-write' $(QEMU_LOG)
	grep -q 'name=nuttx-build-' $(QEMU_LOG)
	grep -q 'value=0x00000400 name=nuttx-vectors-installed' $(QEMU_LOG)
	grep -q 'name=nuttx-irq-ready' $(QEMU_LOG)
	grep -q 'name=bootloader-explorer-start' $(QEMU_LOG)
	awk '/name=nuttx-panel-te-ready/ { ready=1 } /name=bootloader-explorer-start/ && !ready { bad=1 } END { exit bad || !ready }' $(QEMU_LOG)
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

qemu-family-smoke: $(QEMU_DIRECT_ASD) qemu-env-check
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
		grep -q 'name=bootloader-explorer-start' $$log; \
		! grep -Eq 'audio guest DMA active.*configured=0|panel entered RGB mode before|invalid|unexpected|assert|SF2000: exception' $$log $$console; \
	done

qemu-family-input-smoke: $(QEMU_DIRECT_ASD) qemu-env-check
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

qemu-loader-smoke: $(QEMU_LOADER_ASD) qemu-env-check
	@mkdir -p $(BUILD_DIR)/qemu
	SF2000_TRACE_GMA=1 timeout 10s $(QEMU_BIN) -M sf2000 -bios $(QEMU_FIRMWARE) \
		-kernel $(QEMU_LOADER_ASD) -display none -serial none -monitor none \
		-d guest_errors,unimp -D $(QEMU_LOADER_LOG) >$(QEMU_LOADER_CONSOLE) 2>&1 || test $$? -eq 124
	grep -q 'sf2000: loaded ASD' $(QEMU_LOADER_CONSOLE)
	grep -q 'nuttx-loader: handoff copied' $(QEMU_LOADER_LOG)
	grep -q 'sf2000-bootloader: file explorer application' $(QEMU_LOADER_LOG)
	grep -q 'name=bootloader-explorer-start' $(QEMU_LOADER_LOG)
	awk '/name=nuttx-panel-te-ready/ { ready=1 } /name=bootloader-explorer-start/ && !ready { bad=1 } END { exit bad || !ready }' $(QEMU_LOADER_LOG)
	grep -q 'value=0x00000004 name=nuttx-panel-te-ready' $(QEMU_LOADER_LOG)
	awk '/name=nuttx-gma-live/ { live=1 } live && /gma-doorbell/ { bad=1 } END { exit bad }' $(QEMU_LOADER_LOG)
	! grep -Eq 'VOU RGB latch before ordered final timing sequence|unexpected|assert|SF2000: exception' $(QEMU_LOADER_LOG)

qemu-stock-chain-smoke: qemu-env-check FORCE
	@test -x "$(QEMU_MKSD)" || \
		{ echo "missing QEMU SD image helper: $(QEMU_MKSD)" >&2; exit 2; }
	$(MAKE) SF2000_NUTTX_STORAGE_TEST=1 asd
	@mkdir -p $(BUILD_DIR)/qemu
	$(QEMU_MKSD) $(ASD_IMAGE) $(QEMU_STOCK_SD_IMAGE) $(QEMU_STOCK_FS)
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' testdata/qemu-nuttx.cfg ::NUTTX.CFG
	mmd -i '$(QEMU_STOCK_PARTITION_IMAGE)' ::A7800
	mmd -i '$(QEMU_STOCK_PARTITION_IMAGE)' ::sf2000
	mlabel -i '$(QEMU_STOCK_PARTITION_IMAGE)' ::sf2000
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' testdata/qemu-nuttx.cfg '::sf2000/NUTTX.CFG'
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' $(ASD_IMAGE) '::A7800/Double Dragon (USA).bin'
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' $(ASD_IMAGE) '::Double Dragon (USA).bin'
	# The bootloader's working area lives in system/bootloader on the card;
	# preallocate its bootlog.txt there so the stock-chain run exercises the
	# primary N+1 recovery path (the mksf2000sd helper only creates the SD
	# root LOG.TXT fallback).  The ROM FatFs has no LFN support, so the
	# loader reaches this directory through its 8.3 short-name alias
	# ("BOOTLO~1" as staged by mtools, or "BOOTLOAD" when the NuttX writer
	# created it); the smoke stages the mtools variant.
	truncate -s 65536 $(BUILD_DIR)/qemu/qemu-bootlog.bin
	mmd -i '$(QEMU_STOCK_PARTITION_IMAGE)' ::SYSTEM
	mmd -i '$(QEMU_STOCK_PARTITION_IMAGE)' ::SYSTEM/BOOTLOADER
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' \
		$(BUILD_DIR)/qemu/qemu-bootlog.bin \
		'::SYSTEM/BOOTLOADER/BOOTLOG.TXT'
	SF2000_SDIO_STALL_ONCE_LBA=$(QEMU_STOCK_STALL_LBA_HEX) \
	SF2000_SDIO_STALE_ONCE_LBA=$(QEMU_STOCK_STALE_LBA) \
	SF2000_SDIO_CORRUPT_SECTOR_LBA=$(QEMU_STOCK_CORRUPT_FAT_PRIMARY) \
	SF2000_SDIO_CORRUPT_SECTOR_ALT_LBA=$(QEMU_STOCK_CORRUPT_FAT_ALTERNATE) \
	SF2000_SDIO_STRICT_NATIVE=$(QEMU_STOCK_SDIO_STRICT_NATIVE) \
	SF2000_SDIO_TERMINAL_STATUS=$(QEMU_STOCK_SDIO_TERMINAL_STATUS) \
	SF2000_SDIO_TERMINAL_IRQ=$(QEMU_STOCK_SDIO_TERMINAL_IRQ) \
	SF2000_SDIO_CMD8_LEGACY=$(QEMU_STOCK_SDIO_CMD8_LEGACY) \
	SF2000_SDIO_CMD8_MALFORMED=$(QEMU_STOCK_SDIO_CMD8_MALFORMED) \
	SF2000_SDIO_NO_R3_DONE=$(QEMU_STOCK_SDIO_NO_R3_DONE) \
		timeout 25s $(QEMU_BIN) -M sf2000 \
		-bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(QEMU_STOCK_SD_IMAGE),format=raw \
		-display none -serial none -monitor none \
		-d guest_errors,unimp -D $(QEMU_STOCK_CHAIN_LOG) \
		>$(QEMU_STOCK_CHAIN_CONSOLE) 2>&1 || test $$? -eq 124
	grep -q 'sf2000: loaded' $(QEMU_STOCK_CHAIN_CONSOLE)
	# Verify the loader's retained-log writes in the emulated FAT image, not
	# only the later NuttX progress stream.  This catches a bad coalesced SD
	# transaction while retaining the preallocated-file recovery contract.
	mcopy -o -i '$(QEMU_STOCK_PARTITION_IMAGE)' \
		::SYSTEM/BOOTLOADER/BOOTLOG.TXT $(QEMU_STOCK_LOG_EXTRACT)
	grep -q 'loader mount=ok' $(QEMU_STOCK_LOG_EXTRACT)
	grep -q 'stage loader-entry' $(QEMU_STOCK_LOG_EXTRACT)
	grep -q 'stage loader-handoff' $(QEMU_STOCK_LOG_EXTRACT)
	# The retained journal is intentionally stressed below; the startup marker
	# may be overwritten before the QEMU process exits.  The final directory
	# marker is the durable assertion that the explorer reached the card.
	awk '/name=nuttx-panel-te-ready/ { ready=1 } END { exit !ready }' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000004 name=nuttx-panel-te-ready' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000007 name=nuttx-explorer-directory' $(QEMU_STOCK_CHAIN_LOG)
	grep -Eq 'name=nuttx-path-ex-[0-9a-f]{2}:Double Dra' $(QEMU_STOCK_CHAIN_LOG)
	grep -Eq 'name=nuttx-path-ex-[0-9a-f]{2}:\(USA\).bin' $(QEMU_STOCK_CHAIN_LOG)
	grep -Eq 'name=nuttx-path-ex-[0-9a-f]{2}:A7800' $(QEMU_STOCK_CHAIN_LOG)
	grep -Eq 'value=0x[0-9a-f]{8} name=nuttx-storage-test-mount' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x0000000$(QEMU_STOCK_BACKEND) name=nuttx-storage-backend' \
		$(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000003 name=nuttx-storage-test-probe' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000001 name=nuttx-storage-test-manual' \
		$(QEMU_STOCK_CHAIN_LOG)
	# The native memory-to-card DMA write path (CMD24, 0x24/0x2c pair) must
	# round-trip a same-length rewrite of an existing file and restore it,
	# and the manual FAT writer must create a brand-new file and grow an
	# existing chain past its current allocation.
	grep -q 'value=0x00000001 name=nuttx-storage-test-write' \
		$(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000001 name=nuttx-storage-test-create' \
		$(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000001 name=nuttx-storage-test-grow' \
		$(QEMU_STOCK_CHAIN_LOG)
	# Preallocation must produce a directory entry with the exact final
	# size and a fully linked FAT chain without writing any data sectors
	# (the bootloader's bootlog.txt path after a card wipe).
	grep -q 'value=0x00000001 name=nuttx-storage-test-prealloc' \
		$(QEMU_STOCK_CHAIN_LOG)
	# mkdir must zero the freshly allocated directory cluster: the test
	# poisons a free cluster with garbage and requires the directory
	# created there to be clean (run 332 corrupted system/ otherwise).
	grep -q 'value=0x00000001 name=nuttx-storage-test-mkdir' \
		$(QEMU_STOCK_CHAIN_LOG)
	grep -q 'name=nuttx-storage-manual-open' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'name=nuttx-storage-manual-ok' $(QEMU_STOCK_CHAIN_LOG)
	if grep -q 'value=0x00800010 name=nuttx-sdio-cache-fixed' \
		$(QEMU_STOCK_CHAIN_LOG); then :; \
	elif grep -q 'name=nuttx-storage-sector-buffer' $(QEMU_STOCK_CHAIN_LOG); then :; \
	else \
		echo 'missing SDIO cache/DMA completion marker' >&2; exit 1; \
	fi
	grep -Eq 'value=0x[0-9a-f]*[02468ace]00 name=nuttx-storage-sector-buffer' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000008 name=nuttx-storage-test-stress' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000100 name=nuttx-storage-test-unique' $(QEMU_STOCK_CHAIN_LOG)
	# The injected stall is consumed by the low-KSEG0 native guest.  Its
	# detailed timeout/recovery breadcrumbs may be evicted by the FAT16 stress
	# pass; the injection plus the final directory marker above proves that the
	# bounded retry path recovered and continued.
	grep -q 'sdio injected one-shot stall lba=$(QEMU_STOCK_STALL_LBA)' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'SDIO host IP reset' $(QEMU_STOCK_CHAIN_CONSOLE)
	! grep -q 'SDIO data command missing DMA mode' $(QEMU_STOCK_CHAIN_LOG)
	! grep -q 'name=nuttx-storage-mount-call' $(QEMU_STOCK_CHAIN_LOG)
	! grep -q 'name=nuttx-storage-open-call' $(QEMU_STOCK_CHAIN_LOG)
	! grep -q 'name=nuttx-storage-qemu' $(QEMU_STOCK_CHAIN_LOG)
	! grep -q 'SDIO native contract violation' \
		$(QEMU_STOCK_CHAIN_LOG) $(QEMU_STOCK_CHAIN_CONSOLE)
	! grep -Eq 'VOU RGB latch before ordered final timing sequence|unexpected|assert|SF2000: exception' \
		$(QEMU_STOCK_CHAIN_LOG) $(QEMU_STOCK_CHAIN_CONSOLE)

qemu-stock-chain-legacy-smoke: qemu-env-check FORCE
	$(MAKE) qemu-stock-chain-smoke QEMU_STOCK_SDIO_CMD8_LEGACY=1
	# The retained journal is intentionally wrapped by the directory stress
	# pass.  QEMU's controller trace is not wrapped and is the durable
	# assertion that the legacy CMD8 response was injected.
	grep -q 'SDIO native CMD8 legacy response' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000007 name=nuttx-explorer-directory' \
		$(QEMU_STOCK_CHAIN_LOG)

qemu-stock-chain-malformed-cmd8-smoke: qemu-env-check FORCE
	$(MAKE) qemu-stock-chain-smoke QEMU_STOCK_SDIO_CMD8_MALFORMED=1 \
		QEMU_STOCK_SDIO_TERMINAL_STATUS=e6 \
		QEMU_STOCK_SDIO_TERMINAL_IRQ=44
	# The stress pass can wrap the retained startup journal.  The model's
	# hardware trace is not retained and therefore provides the durable CMD8
	# assertion; reaching the explorer under the e6/44 settings proves that
	# the physical data-terminal path completed successfully.
	grep -q 'SDIO native CMD8 malformed response' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000007 name=nuttx-explorer-directory' \
		$(QEMU_STOCK_CHAIN_LOG)

qemu-stock-chain-no-r3-done-smoke: qemu-env-check FORCE
	$(MAKE) qemu-stock-chain-smoke QEMU_STOCK_SDIO_NO_R3_DONE=1 \
		QEMU_STOCK_SDIO_CMD8_MALFORMED=1
	# Physical HC15xx never asserts the DONE bit for R3 (ACMD41) responses;
	# run 295 on the device captured cmdctl-read 0x32 (start bit cleared) with
	# irq 0x00 and the native wait froze in the OCR poll.  Under this switch
	# the model withholds the terminal IRQ for R3 commands (and injects the
	# physical 0x900 malformed CMD8), so the native reader must complete the
	# OCR exchange through the Linux-style start-bit-clear terminal state.
	grep -q 'SDIO R3 command' $(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000007 name=nuttx-explorer-directory' \
		$(QEMU_STOCK_CHAIN_LOG)

qemu-stock-chain-smoke-fat16: qemu-env-check FORCE
	$(MAKE) qemu-stock-chain-smoke \
		QEMU_STOCK_FS=fat16 \
		QEMU_STOCK_STALL_LBA=2209 \
		QEMU_STOCK_STALL_LBA_HEX=0x8a1

qemu-stock-chain-stale-dma-smoke: qemu-env-check FORCE
	$(MAKE) qemu-stock-chain-smoke QEMU_STOCK_STALE_LBA=0
	grep -q 'sdio injected successful stale DMA lba=0' \
		$(QEMU_STOCK_CHAIN_LOG)
	grep -q 'value=0x00000007 name=nuttx-explorer-directory' \
		$(QEMU_STOCK_CHAIN_LOG)

qemu-stock-chain-fresh-fat-smoke: qemu-env-check FORCE
	$(MAKE) qemu-stock-chain-smoke \
		QEMU_STOCK_CORRUPT_FAT_PRIMARY=0x821 \
		QEMU_STOCK_CORRUPT_FAT_ALTERNATE=0x1121
	grep -q 'sf2000: sdio injected FAT sector corruption lba=2081 pass=1' \
		$(QEMU_STOCK_CHAIN_LOG)
	grep -q 'sf2000: sdio injected FAT sector corruption lba=4385 pass=2' \
		$(QEMU_STOCK_CHAIN_LOG)
	grep -q 'name=nuttx-storage-manual-ok' $(QEMU_STOCK_CHAIN_LOG)

qemu-stock-chain-compare-smoke: qemu-env-check FORCE
	$(MAKE) qemu-stock-chain-smoke SF2000_NUTTX_STORAGE_COMPARE=1
	grep -q 'value=0x00000001 name=nuttx-storage-compare' \
		$(QEMU_STOCK_CHAIN_LOG)

qemu-boot-config-smoke: qemu-env-check FORCE
	@test -x "$(QEMU_MKSD)" || \
		{ echo "missing QEMU SD image helper: $(QEMU_MKSD)" >&2; exit 2; }
	$(MAKE) SF2000_NUTTX_STORAGE_TEST=1 asd
	@mkdir -p $(BUILD_DIR)/qemu
	$(QEMU_MKSD) $(ASD_IMAGE) $(QEMU_STOCK_SD_IMAGE) fat32
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' testdata/qemu-boot.cfg ::bios/boot.cfg
	# Primary path: the same config staged in system/bootloader so the
	# smoke exercises the new location (the bios copy above covers the
	# legacy-fallback path).
	mmd -i '$(QEMU_STOCK_PARTITION_IMAGE)' ::SYSTEM
	mmd -i '$(QEMU_STOCK_PARTITION_IMAGE)' ::SYSTEM/BOOTLOADER
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' testdata/qemu-boot.cfg \
		::system/bootloader/boot.cfg
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' $(RAW_IMAGE) '::Double Dragon (USA).bin'
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' $(ASD_IMAGE) ::nuttx.asd
	# Button contract: x=A (interrupts the countdown / opens files), z=B
	# (back to explorer), up navigates, RET=START boots the selected file.
	(sleep 6; printf 'sendkey x 100\n'; sleep 1; printf 'sendkey z 100\n'; sleep 3; printf 'sendkey up\n'; sleep 1; printf 'sendkey ret 100\n'; sleep 3; printf 'quit\n') | \
		timeout 20s $(QEMU_BIN) -M sf2000 \
		-bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(QEMU_STOCK_SD_IMAGE),format=raw \
		-display none -serial none -monitor stdio -d guest_errors,unimp \
		-D $(BUILD_DIR)/qemu/nuttx-boot-config.log \
		>$(BUILD_DIR)/qemu/nuttx-boot-config.console 2>&1 || \
		test $$? -eq 124
	grep -q 'sf2000: loaded' $(BUILD_DIR)/qemu/nuttx-boot-config.console
	grep -q 'value=0x0000003c name=bootloader-config-delay' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	grep -q 'value=0x00000001 name=bootloader-config-options' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	grep -q 'name=nuttx-ge-ready' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	grep -q 'name=nuttx-ge-frame' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	grep -q 'name=bootloader-config-interrupted' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	grep -q 'value=0x00000001 name=bootloader-config-explore' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	# Root now also holds SYSTEM (the bootloader working area).
	grep -q 'value=0x00000005 name=nuttx-explorer-directory' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	grep -Eq 'name=nuttx-path-ex-[0-9a-f]{2}:Double Dra' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	# START on nuttx.asd boots it through the vendor fastboot ABI.
	grep -q 'name=bootloader-asd-direct' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	# dc968ef removed the pre-scheduler handoff printf (instant-boot hang);
	# the retained image-ready mark carries the same evidence.
	grep -q 'name=bootloader-image-ready' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	# dc968ef removed the pre-scheduler handoff printf that carried the
	# destination; bootloader-asd-direct above already proves the ASD
	# payload went to its fixed 0x80000200 destination.
	! grep -q 'name=bootloader-stock-asd' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log
	! grep -Eq 'VOU RGB latch before ordered final timing sequence|unexpected|assert|SF2000: exception' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log \
		$(BUILD_DIR)/qemu/nuttx-boot-config.console
	! grep -q 'GE invalid unmarked ring rewind' \
		$(BUILD_DIR)/qemu/nuttx-boot-config.log \
		$(BUILD_DIR)/qemu/nuttx-boot-config.console

# The boot.cfg delay semantics: delay=-1 waits for input forever, delay=0
# boots the default image immediately without any countdown, and 1..3600
# counts down.  The first boot proves -1 never auto-boots and a button
# press opens the menu; the second proves 0 boots instantly.
qemu-boot-delay-smoke: qemu-env-check FORCE
	@test -x "$(QEMU_MKSD)" || \
		{ echo "missing QEMU SD image helper: $(QEMU_MKSD)" >&2; exit 2; }
	$(MAKE) asd
	@mkdir -p $(BUILD_DIR)/qemu
	# delay=-1: no automatic boot while waiting, and a key opens the menu.
	$(QEMU_MKSD) $(ASD_IMAGE) $(BUILD_DIR)/qemu/delay-wait.sd.img fat32
	mcopy -i '$(BUILD_DIR)/qemu/delay-wait.sd.img@@1048576' \
		testdata/qemu-infinite-boot.cfg ::bios/boot.cfg
	mcopy -i '$(BUILD_DIR)/qemu/delay-wait.sd.img@@1048576' $(ASD_IMAGE) \
		::nuttx.asd
	(sleep 6; printf 'sendkey x 100\n'; sleep 2; printf 'quit\n') | \
		timeout 20s $(QEMU_BIN) -M sf2000 -bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(BUILD_DIR)/qemu/delay-wait.sd.img,format=raw \
		-display none -serial none -monitor stdio -d guest_errors,unimp \
		-D $(BUILD_DIR)/qemu/nuttx-boot-delay-wait.log \
		>$(BUILD_DIR)/qemu/nuttx-boot-delay-wait.console 2>&1 || \
		test $$? -eq 124
	grep -q 'sf2000: loaded' \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-wait.console
	grep -q 'value=0xffffffff name=bootloader-config-delay' \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-wait.log
	grep -q 'name=bootloader-config-interrupted' \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-wait.log
	! grep -q 'name=bootloader-asd-direct' \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-wait.log
	# delay=0: the default image boots immediately, no countdown interrupt.
	$(QEMU_MKSD) $(ASD_IMAGE) $(BUILD_DIR)/qemu/delay-zero.sd.img fat32
	mcopy -i '$(BUILD_DIR)/qemu/delay-zero.sd.img@@1048576' \
		testdata/qemu-instant-boot.cfg ::bios/boot.cfg
	mcopy -i '$(BUILD_DIR)/qemu/delay-zero.sd.img@@1048576' $(ASD_IMAGE) \
		::nuttx.asd
	(sleep 8; printf 'quit\n') | \
		timeout 25s $(QEMU_BIN) -M sf2000 -bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(BUILD_DIR)/qemu/delay-zero.sd.img,format=raw \
		-display none -serial none -monitor stdio -d guest_errors,unimp \
		-D $(BUILD_DIR)/qemu/nuttx-boot-delay-zero.log \
		>$(BUILD_DIR)/qemu/nuttx-boot-delay-zero.console 2>&1 || \
		test $$? -eq 124
	grep -q 'sf2000: loaded' \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-zero.console
	# delay=0 now hands off from board init (before any display bring-up),
	# so the instant-boot marker replaces the menu countdown marker.
	grep -q 'name=bootloader-instant-boot' \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-zero.log
	grep -q 'name=bootloader-asd-direct' \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-zero.log
	! grep -q 'name=bootloader-config-interrupted' \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-zero.log
	! grep -q 'name=bootloader-countdown-start' \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-zero.log
	! grep -Eq 'unexpected|assert|SF2000: exception' \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-wait.log \
		$(BUILD_DIR)/qemu/nuttx-boot-delay-zero.log

# The mkdir/write regression (runs 332/333): a FAT32 card with 32KB clusters
# (like the user's 64GB card), NO system/ directory, and stale 0xA5 data in
# its free clusters.  Boot 1 must create system/bootloader and write
# bootlog.txt into it; boot 2 must find the directories again (no duplicate
# entries - the old code could not match the 8.3-truncated name of the
# "bootloader" entry it had just created) and save boot.cfg from the
# explorer.  The final image is validated with a real host fsck, which is
# what caught the on-card corruption that the bootloader's own view missed.
qemu-mkdir-write-smoke: qemu-env-check FORCE
	@test -x "$(QEMU_MKSD)" || \
		{ echo "missing QEMU SD image helper: $(QEMU_MKSD)" >&2; exit 2; }
	@for tool in mformat mcopy mmd; do \
		command -v $$tool >/dev/null 2>&1 || \
		{ echo "missing mtools binary: $$tool (install mtools)" >&2; exit 2; }; \
	done
	$(MAKE) asd
	@mkdir -p $(BUILD_DIR)/qemu
	rm -f $(BUILD_DIR)/qemu/mkdir-write.sd.img
	truncate -s 4294967296 $(BUILD_DIR)/qemu/mkdir-write.sd.img
	python3 -c "import struct; f=open('$(BUILD_DIR)/qemu/mkdir-write.sd.img','r+b'); b=bytearray(512); b[446+4]=0x0c; struct.pack_into('<I',b,446+8,2048); struct.pack_into('<I',b,446+12,8388608); b[510]=0x55; b[511]=0xaa; f.write(b)"
	python3 -c "img=open('$(BUILD_DIR)/qemu/mkdir-write.sd.img','r+b'); img.seek(1048576+96*512); blk=b'\xa5'*512; [img.write(blk) for _ in range(1048576)]; img.close()"
	mformat -F -c 64 -i '$(BUILD_DIR)/qemu/mkdir-write.sd.img@@1048576' ::
	mcopy -i '$(BUILD_DIR)/qemu/mkdir-write.sd.img@@1048576' \
		testdata/qemu-nuttx.cfg ::NUTTX.CFG
	mmd -i '$(BUILD_DIR)/qemu/mkdir-write.sd.img@@1048576' ::bios
	mcopy -i '$(BUILD_DIR)/qemu/mkdir-write.sd.img@@1048576' $(ASD_IMAGE) \
		::bios/bisrv.asd
	mcopy -i '$(BUILD_DIR)/qemu/mkdir-write.sd.img@@1048576' \
		testdata/qemu-boot.cfg ::bios/boot.cfg
	truncate -s 65536 $(BUILD_DIR)/qemu/mkdir-write-log.bin
	mcopy -i '$(BUILD_DIR)/qemu/mkdir-write.sd.img@@1048576' \
		$(BUILD_DIR)/qemu/mkdir-write-log.bin ::LOG.TXT
	mmd -i '$(BUILD_DIR)/qemu/mkdir-write.sd.img@@1048576' ::sf2000
	mcopy -i '$(BUILD_DIR)/qemu/mkdir-write.sd.img@@1048576' \
		testdata/qemu-nuttx.cfg ::sf2000/NUTTX.CFG
	# No system/ dir: the bootloader must create it.
	# Simulate a card left "dirty" by a previous OS: fsck.fat reads bit 0
	# of boot-sector byte 0x41 as the FAT dirty flag.  The bootloader's
	# clean flush must clear it again, and the final fsck below must stay
	# completely silent.
	python3 -c "f=open('$(BUILD_DIR)/qemu/mkdir-write.sd.img','r+b'); \
		f.seek(1048576+65); b=f.read(1); f.seek(1048576+65); \
		f.write(bytes([b[0]|0x01])); f.close()"
	timeout 25s $(QEMU_BIN) -M sf2000 -bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(BUILD_DIR)/qemu/mkdir-write.sd.img,format=raw \
		-display none -serial none -monitor none -d guest_errors,unimp \
		-D $(BUILD_DIR)/qemu/mkdir-write-boot1.log \
		>$(BUILD_DIR)/qemu/mkdir-write-boot1.console 2>&1 || test $$? -eq 124
	grep -q 'sf2000: loaded' $(BUILD_DIR)/qemu/mkdir-write-boot1.console
	# ensure-log-created proves the whole ensure-dir chain worked: it only
	# fires after both mkdir calls returned 0 (creating system/bootloader on
	# this fresh card) AND the bootlog.txt write into the new directory
	# succeeded (the run-333 failure).  The mkdir-ok markers themselves can
	# be evicted from the retained ring by the long idle run.
	grep -q 'name=bootloader-ensure-log-created' \
		$(BUILD_DIR)/qemu/mkdir-write-boot1.log
	! grep -q 'name=bootloader-ensure-log ' \
		$(BUILD_DIR)/qemu/mkdir-write-boot1.log
	# Boot 2: x=A interrupts the countdown, z=B opens the explorer, then
	# backspace=SELECT adds the selected entry to the boot list and saves
	# boot.cfg into the existing system/bootloader.  The default sort is
	# dirs-first, so move past the three directories to LOG.TXT (a file)
	# before pressing SELECT.
	(sleep 6; printf 'sendkey x 100\n'; sleep 1; printf 'sendkey z 100\n'; \
		sleep 2; printf 'sendkey down 100\n'; sleep 1; \
		printf 'sendkey down 100\n'; sleep 1; \
		printf 'sendkey down 100\n'; sleep 1; \
		printf 'sendkey backspace 100\n'; sleep 1; \
		printf 'sendkey z 100\n'; sleep 1; \
		printf 'sendkey down 100\n'; sleep 1; \
		printf 'sendkey down 100\n'; sleep 1; \
		printf 'sendkey right 100\n'; sleep 1; \
		printf 'sendkey down 100\n'; sleep 1; \
		printf 'sendkey x 100\n'; sleep 2; printf 'quit\n') | \
		timeout 30s $(QEMU_BIN) -M sf2000 -bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(BUILD_DIR)/qemu/mkdir-write.sd.img,format=raw \
		-display none -serial none -monitor stdio -d guest_errors,unimp \
		-D $(BUILD_DIR)/qemu/mkdir-write-boot2.log \
		>$(BUILD_DIR)/qemu/mkdir-write-boot2.console 2>&1 || test $$? -eq 124
	grep -q 'sf2000: loaded' $(BUILD_DIR)/qemu/mkdir-write-boot2.console
	grep -q 'name=bootloader-config-saved' \
		$(BUILD_DIR)/qemu/mkdir-write-boot2.log
	! grep -q 'name=bootloader-config-save-fail' \
		$(BUILD_DIR)/qemu/mkdir-write-boot2.log
	# Idempotency: no directory was recreated on the second boot.
	! grep -q 'name=nuttx-storage-mkdir-ok' \
		$(BUILD_DIR)/qemu/mkdir-write-boot2.log
	# Power-off entry: B at the card root returns to the boot options menu.
	# The menu is [DD, explore, delay, power off, LOG.TXT] (the sentinels
	# are appended at config load, before the explorer adds LOG.TXT).
	# DOWN x2 reaches the Menu delay entry, RIGHT bumps the countdown from
	# 60 to 61 (persisted), DOWN reaches power off, and A flushes the card
	# and parks the device.  The marker value is the storage sync result
	# (1 = flushed clean) and is the last event before the idle loop, so
	# it cannot be evicted from the retained ring.
	grep -q 'value=0x00000001 name=bootloader-poweroff' \
		$(BUILD_DIR)/qemu/mkdir-write-boot2.log
	# boot.cfg must be persisted in the self-documenting format without the
	# menu-only explore sentinel, and the delay edit must have persisted
	# delay=61.
	mcopy -i '$(BUILD_DIR)/qemu/mkdir-write.sd.img@@1048576' -o \
		::system/bootloader/boot.cfg \
		$(BUILD_DIR)/qemu/boot-cfg-saved.txt
	grep -q '^delay=61$$' $(BUILD_DIR)/qemu/boot-cfg-saved.txt
	grep -q 'Double Dragon (USA).bin' $(BUILD_DIR)/qemu/boot-cfg-saved.txt
	grep -q 'LOG.TXT' $(BUILD_DIR)/qemu/boot-cfg-saved.txt
	! grep -qi 'explore' $(BUILD_DIR)/qemu/boot-cfg-saved.txt
	# The real ground truth: a host fsck must find the final on-card image
	# completely clean (no dot-entry repairs, no duplicate directories, no
	# stale-data bad entries, no FSINFO drift, no dirty bit).
	dd if=$(BUILD_DIR)/qemu/mkdir-write.sd.img \
		of=$(BUILD_DIR)/qemu/mkdir-write.part.img bs=512 skip=2048 count=8388608 status=none
	# The dirty flag set before boot 1 must have been cleared by the
	# bootloader's clean flush (checked explicitly for a clear failure
	# message; the fsck below would also catch it).
	python3 -c "d=open('$(BUILD_DIR)/qemu/mkdir-write.part.img','rb').read(); \
		assert d[65] & 0x81 == 0, 'dirty flag still set: %02x' % d[65]"
	! fsck.fat -n $(BUILD_DIR)/qemu/mkdir-write.part.img 2>&1 \
		| grep -Ev '^fsck\.fat| files, '
	! grep -Eq 'unexpected|assert|SF2000: exception' \
		$(BUILD_DIR)/qemu/mkdir-write-boot1.log \
		$(BUILD_DIR)/qemu/mkdir-write-boot2.log

qemu-unifrog-handoff-smoke: qemu-env-check FORCE
	@test -x "$(QEMU_MKSD)" || \
		{ echo "missing QEMU SD image helper: $(QEMU_MKSD)" >&2; exit 2; }
	@test -r "$(UNIFROG_ASD)" || \
		{ echo "missing UniFrog ASD: $(UNIFROG_ASD)" >&2; exit 2; }
	@test -r "$(UNIFROG_BIN)" || \
		{ echo "missing UniFrog BIN: $(UNIFROG_BIN)" >&2; exit 2; }
	$(MAKE) SF2000_NUTTX_STORAGE_TEST=1 asd
	@mkdir -p $(BUILD_DIR)/qemu
	# The ASD and raw-BIN paths share only immutable inputs after the
	# bootloader build.  Exercise them concurrently while retaining separate
	# disks and logs, cutting test latency without weakening either oracle.
	+$(MAKE) -j2 qemu-unifrog-asd-handoff-smoke \
		qemu-unifrog-bin-handoff-smoke

qemu-unifrog-asd-handoff-smoke: qemu-env-check
	$(QEMU_MKSD) $(ASD_IMAGE) $(QEMU_UNIFROG_ASD_SD_IMAGE) fat32
	mcopy -i '$(QEMU_UNIFROG_ASD_PARTITION)' \
		testdata/qemu-unifrog-asd-boot.cfg ::bios/boot.cfg
	mcopy -i '$(QEMU_UNIFROG_ASD_PARTITION)' $(UNIFROG_ASD) \
		::bios/unifrog.asd
	mmd -i '$(QEMU_UNIFROG_ASD_PARTITION)' ::unifrog ::unifrog/firmware
	mcopy -i '$(QEMU_UNIFROG_ASD_PARTITION)' $(UNIFROG_BIN) \
		::unifrog/firmware/unifrog.bin
	SF2000_TRACE_PC=1 timeout 25s $(QEMU_BIN) \
		-M sf2000,ge-strict-handoff=on,test-exit-unifrog-event=122 \
		-bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(QEMU_UNIFROG_ASD_SD_IMAGE),format=raw \
		-display none -serial none -monitor none -d guest_errors,unimp \
		-D $(BUILD_DIR)/qemu/nuttx-unifrog-asd.log \
		>$(BUILD_DIR)/qemu/nuttx-unifrog-asd.console 2>&1
	grep -q 'name=bootloader-image-ready' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'name=nuttx-handoff-watchdog-disabled' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'value=0x00000001 name=nuttx-sdio-handoff-mode' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'rom_mount=ready' $(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'value=0x00000000 name=nuttx-handoff-irq-enable1-after' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'value=0x00000000 name=nuttx-handoff-irq-enable2-after' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'value=0x00000000 name=nuttx-handoff-timer5-after' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-begin' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-reset-done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-reset' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-queue' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'value=0x00000010 name=nuttx-ge-handoff-gate-cycle' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-gate' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	! grep -q 'name=nuttx-watchdog-recovery-armed' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'name=unifrog.main.start' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'name=unifrog.boot_logo.done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'name=unifrog.frontend_thread.start' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'name=unifrog.board_init.done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'name=unifrog.storage.done .*arg2=0x00000000' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'name=unifrog.frontend.begin' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'event=123 name=unifrog.ui.begin .*arg1=0x00000001' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'event=124 name=unifrog.ge_fill.done .*arg0=0x00000000' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'event=125 name=unifrog.ge_sync.done .*arg0=0x00000000' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'event=134 name=unifrog.ui_fill.done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'event=127 name=unifrog.ui_present.done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'event=122 name=unifrog.loop.done .*arg1=0x00000000' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	grep -q 'test milestone reached event=122 name=unifrog.loop.done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log
	! grep -Eq 'watchdog timeout reset|GE status read before clock-domain ownership release|GE doorbell before clock-domain ownership release|boot handoff memory layout invalid|boot handoff entry mismatch|unexpected|assert|SF2000: exception' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.console
	! grep -q 'GE reset pulse too short' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.console
	! grep -Eq 'GE (doorbell after live clock selector transition|invalid clock selector|invalid unmarked ring rewind)|ge-start empty' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.log \
		$(BUILD_DIR)/qemu/nuttx-unifrog-asd.console

qemu-unifrog-bin-handoff-smoke: qemu-env-check
	$(QEMU_MKSD) $(ASD_IMAGE) $(QEMU_UNIFROG_BIN_SD_IMAGE) fat32
	mcopy -i '$(QEMU_UNIFROG_BIN_PARTITION)' \
		testdata/qemu-unifrog-bin-boot.cfg ::bios/boot.cfg
	mmd -i '$(QEMU_UNIFROG_BIN_PARTITION)' ::unifrog ::unifrog/firmware
	mcopy -i '$(QEMU_UNIFROG_BIN_PARTITION)' $(UNIFROG_BIN) \
		::unifrog/firmware/unifrog.bin
	SF2000_TRACE_PC=1 timeout 25s $(QEMU_BIN) \
		-M sf2000,ge-strict-handoff=on,test-exit-unifrog-event=122 \
		-bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(QEMU_UNIFROG_BIN_SD_IMAGE),format=raw \
		-display none -serial none -monitor none -d guest_errors,unimp \
		-D $(BUILD_DIR)/qemu/nuttx-unifrog-bin.log \
		>$(BUILD_DIR)/qemu/nuttx-unifrog-bin.console 2>&1
	grep -q 'name=bootloader-image-ready' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'image diagnostic attempt=1 mode=2 phase=12' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'name=nuttx-handoff-watchdog-disabled' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000001 name=nuttx-sdio-handoff-mode' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'rom_mount=ready' $(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000000 name=nuttx-handoff-irq-enable1-after' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000000 name=nuttx-handoff-irq-enable2-after' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000000 name=nuttx-handoff-timer5-after' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-begin' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-reset-done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-reset' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-queue' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000010 name=nuttx-ge-handoff-gate-cycle' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-gate' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'name=nuttx-watchdog-recovery-armed' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'value=0x00000001 name=bootloader-retry-latch' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'name=unifrog.main.start' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'name=unifrog.boot_logo.done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'name=unifrog.frontend_thread.start' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'name=unifrog.board_init.done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'name=unifrog.storage.done .*arg2=0x00000000' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'name=unifrog.frontend.begin' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'event=123 name=unifrog.ui.begin .*arg1=0x00000001' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'event=124 name=unifrog.ge_fill.done .*arg0=0x00000000' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'event=125 name=unifrog.ge_sync.done .*arg0=0x00000000' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'event=134 name=unifrog.ui_fill.done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'event=127 name=unifrog.ui_present.done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'event=122 name=unifrog.loop.done .*arg1=0x00000000' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	grep -q 'test milestone reached event=122 name=unifrog.loop.done' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log
	! grep -Eq 'watchdog timeout reset|GE status read before clock-domain ownership release|GE doorbell before clock-domain ownership release|boot handoff memory layout invalid|boot handoff entry mismatch|unexpected|assert|SF2000: exception' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.console
	! grep -q 'GE reset pulse too short' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.console
	! grep -Eq 'GE (doorbell after live clock selector transition|invalid clock selector|invalid unmarked ring rewind)|ge-start empty' \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.log \
		$(BUILD_DIR)/qemu/nuttx-unifrog-bin.console

qemu-linux-handoff-smoke: qemu-env-check FORCE
	@test -x "$(QEMU_MKSD)" || \
		{ echo "missing QEMU SD image helper: $(QEMU_MKSD)" >&2; exit 2; }
	@test -r "$(LINUX_ASD)" || \
		{ echo "missing Linux ASD: $(LINUX_ASD)" >&2; exit 2; }
	@test -r "$(LINUX_BIN)" || \
		{ echo "missing Linux BIN: $(LINUX_BIN)" >&2; exit 2; }
	@test -r "$(STOCK_ASD)" || \
		{ echo "missing stock ASD: $(STOCK_ASD)" >&2; exit 2; }
	$(MAKE) SF2000_NUTTX_STORAGE_TEST=1 asd
	@mkdir -p $(BUILD_DIR)/qemu
	$(QEMU_MKSD) $(ASD_IMAGE) $(QEMU_STOCK_SD_IMAGE) fat32
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' \
		testdata/qemu-linux-boot.cfg ::bios/boot.cfg
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' $(LINUX_ASD) ::bios/linux.asd
	SF2000_TRACE_PC=1 timeout 35s $(QEMU_BIN) -M sf2000,ge-strict-handoff=on \
		-bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(QEMU_STOCK_SD_IMAGE),format=raw \
		-display none -serial none -monitor none -d guest_errors,unimp \
		-D $(BUILD_DIR)/qemu/nuttx-linux-handoff.log \
		>$(BUILD_DIR)/qemu/nuttx-linux-handoff.console 2>&1 || \
		test $$? -eq 124
	grep -q 'name=bootloader-asd-direct' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'value=0x00000000 name=nuttx-input-handoff-post' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'value=0x00000010 name=nuttx-ge-handoff-gate-cycle' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-gate' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	# Linux handoff parks RGB/data/control pads as GPIO outputs, keeps L08/TE
	# as an input, and leaves reset/strobes deasserted. It must not leave the
	# RGB/column bus floating as inputs.
	grep -q 'value=0x7e7f04fe name=nuttx-panel-handoff-post' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'value=0x00030402 name=nuttx-panel-handoff-latch-post' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'value=0x00010001 name=nuttx-panel-handoff-parked-v1' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'value=0x00000000 name=nuttx-panel-handoff-te-post' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'name=bootloader-image-ready' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'value=0x8102ce88 name=bootloader-vendor-gp' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'boot handoff ROM cache flush returned' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'dcache=clean' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'icache=clean' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'vendor_state=restored' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'mode=generic' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'image diagnostic .*phase=12' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'linux-loader: start kernel=' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'boot handoff entry assembly reached marker=LINX' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'boot handoff target stage=C-wrapper' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'boot handoff target stage=C-cache' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'boot handoff target stage=C-entry' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'boot handoff target stage=kernel-jump' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'linux-loader: jump entry=' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	# The Linux handoff arms the 20 s recovery watchdog (run 359 froze with
	# a blank screen until power-cycle because the ASD path did not arm it).
	# The linux-loader then re-arms it with its own 20 s boot watchdog right
	# before the kernel jump (run 360: the loader used to disable WDT0, so a
	# kernel-side hang froze until power-cycle); the screen service takes
	# over by re-arming and petting WDT0 at its first present, well inside
	# the window.  Only a genuine pre-takeover hang trips it, resetting back
	# to this loader for the bounded delay=0 auto-retry.
	grep -q 'name=nuttx-watchdog-recovery-armed' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'linux-loader: watchdog armed' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'linux-started magic published' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'sf2000: early watchdog armed' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'sf2000_buildroot: userspace alive' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	# Register dumps are gated behind SF2000_DISPLAY_DIAG=1 and are not part
	# of the default QEMU command line. Assert the always-on completion path
	# instead: the panel-bus parking marks (nuttx-panel-handoff-parked-v1 /
	# te-post above), first GE frame, service readiness, and the first
	# visible frontend frame.  The direct handoff runs delay=0 instant boot,
	# which never draws the menu, so the menu-path TE-conditioning mark
	# (nuttx-panel-te-conditioned) intentionally does not fire here.
	grep -q 'sf2000: uart: .*sf2000-screen: first GE frame complete' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'sf2000: uart: .*sf2000-perf: screen-service-ready-us=' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	grep -q 'sf2000: uart: .*sf2000-powerd: frontend first frame visible' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log
	! grep -Eq 'sf2000-screen: raster-wait fail|sf2000-screen: rgb-handoff abort|sf2000-screen: te-condition fail' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.console
	! grep -Eq 'GE status read before clock-domain ownership release|GE doorbell before clock-domain ownership release|GE reset pulse too short|boot handoff memory layout invalid|boot handoff entry mismatch|boot handoff target exception|invalid embedded kernel|cannot map embedded kernel|unexpected|assert|SF2000: exception' \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.log \
		$(BUILD_DIR)/qemu/nuttx-linux-handoff.console
	$(QEMU_MKSD) $(ASD_IMAGE) $(QEMU_STOCK_SD_IMAGE) fat32
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' \
		testdata/qemu-linux-bin-boot.cfg ::bios/boot.cfg
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' $(LINUX_BIN) ::linux.bin
	SF2000_TRACE_PC=1 timeout 35s $(QEMU_BIN) -M sf2000,ge-strict-handoff=on \
		-bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(QEMU_STOCK_SD_IMAGE),format=raw \
		-display none -serial none -monitor none -d guest_errors,unimp \
		-D $(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log \
		>$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.console 2>&1 || \
		test $$? -eq 124
	grep -q 'name=bootloader-image-ready' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'image diagnostic attempt=1 mode=2 phase=12' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'value=0x00000010 name=nuttx-ge-handoff-gate-cycle' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-gate' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'value=0x8102ce88 name=bootloader-vendor-gp' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'boot handoff ROM cache flush returned' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'dcache=clean' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'icache=clean' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'vendor_state=restored' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'mode=generic' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'image diagnostic .*phase=12' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'linux-loader: start kernel=' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'boot handoff entry assembly reached marker=LINX' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'boot handoff target stage=C-wrapper' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'boot handoff target stage=C-cache' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'boot handoff target stage=C-entry' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'boot handoff target stage=kernel-jump' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'linux-loader: jump entry=' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'sf2000: early watchdog armed' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	grep -q 'sf2000_buildroot: userspace alive' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log
	! grep -Eq 'GE status read before clock-domain ownership release|GE doorbell before clock-domain ownership release|GE reset pulse too short|boot handoff memory layout invalid|boot handoff entry mismatch|boot handoff target exception|invalid embedded kernel|cannot map embedded kernel|unexpected|assert|SF2000: exception' \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.log \
		$(BUILD_DIR)/qemu/nuttx-linux-bin-handoff.console
	$(QEMU_MKSD) $(ASD_IMAGE) $(QEMU_STOCK_SD_IMAGE) fat32
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' \
		testdata/qemu-stock-boot.cfg ::bios/boot.cfg
	mcopy -i '$(QEMU_STOCK_PARTITION_IMAGE)' $(STOCK_ASD) ::stock.asd
	SF2000_TRACE_PC=1 timeout 35s $(QEMU_BIN) -M sf2000,ge-strict-handoff=on \
		-bios $(QEMU_FIRMWARE) \
		-drive if=none,id=sd0,file=$(QEMU_STOCK_SD_IMAGE),format=raw \
		-display none -serial none -monitor none -d guest_errors,unimp \
		-D $(BUILD_DIR)/qemu/nuttx-stock-handoff.log \
		>$(BUILD_DIR)/qemu/nuttx-stock-handoff.console 2>&1 || \
		test $$? -eq 124
	grep -q 'name=bootloader-image-ready' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.log
	grep -q 'value=0x00000010 name=nuttx-ge-handoff-gate-cycle' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.log
	grep -q 'value=0x00000000 name=nuttx-ge-handoff-gate' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.log
	grep -q 'boot handoff ROM cache flush returned' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.log
	grep -q 'dcache=clean' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.log
	grep -q 'icache=clean' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.log
	grep -q 'vendor_state=restored' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.log
	grep -q 'mode=stock' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.log
	grep -q 'image diagnostic .*phase=12' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.log
	grep -q 'sf2000: pc-landmark create_main_task' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.console
	! grep -Eq 'GE status read before clock-domain ownership release|GE doorbell before clock-domain ownership release|GE reset pulse too short|boot handoff memory layout invalid|boot handoff entry mismatch|unexpected|assert|SF2000: exception' \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.log \
		$(BUILD_DIR)/qemu/nuttx-stock-handoff.console

clean:
	rm -f $(RAW_IMAGE) $(ASD_IMAGE) $(ASDPACK) $(BUILD_ID_FILE) $(BUILD_ID_HEADER) $(SDCARD_LOG) $(SDCARD_BOOT_CONFIG) \
		$(QEMU_RAW_IMAGE) $(QEMU_DIRECT_ASD) \
		$(QEMU_LOADER_ENTRY) $(QEMU_LOADER_OBJECT) \
		$(QEMU_LOADER_BLOBS) $(QEMU_LOADER_BLOBS_OBJECT) \
		$(QEMU_LOADER_ELF) $(QEMU_LOADER_BIN) $(QEMU_LOADER_ASD) \
		$(QEMU_STOCK_SD_IMAGE) $(QEMU_UNIFROG_ASD_SD_IMAGE) \
		$(QEMU_UNIFROG_BIN_SD_IMAGE) \
		$(LOADER_ENTRY) $(LOADER_OBJECT) $(LOADER_BLOBS) \
		$(LOADER_BLOBS_OBJECT) $(LOADER_ELF) $(LOADER_BIN)
