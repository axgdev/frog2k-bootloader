# SPDX-License-Identifier: Apache-2.0

CC ?= cc
AR ?= ar
CPPFLAGS ?= -Iinclude
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
BUILD_DIR := build
LIB := $(BUILD_DIR)/libsf2000_nuttx_frontend.a
OBJECT := $(BUILD_DIR)/sf2000_nuttx_frontend.o
TEST := $(BUILD_DIR)/test_frontend
LIBRETRO_TEST := $(BUILD_DIR)/test_libretro_session

.PHONY: all check clean

all: $(LIB)

$(BUILD_DIR):
	mkdir -p $@

$(OBJECT): src/sf2000_nuttx_frontend.c include/sf2000_nuttx_frontend.h \
		include/libretro_min.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(LIB): $(OBJECT)
	$(AR) rcs $@ $<

$(TEST): tests/test_frontend.c src/sf2000_nuttx_frontend.c \
		include/sf2000_nuttx_frontend.h include/libretro_min.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -o $@

$(LIBRETRO_TEST): tests/libretro_session_test.c src/sf2000_nuttx_frontend.c \
		include/sf2000_nuttx_frontend.h include/libretro_min.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -o $@

check: $(TEST) $(LIBRETRO_TEST)
	$(TEST)
	$(LIBRETRO_TEST)

clean:
	rm -rf $(BUILD_DIR)
