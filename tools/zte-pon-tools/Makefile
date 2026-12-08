# SPDX-License-Identifier: GPL-2.0-only
# Standalone cross-compilable pure-C11 Makefile for SK-D840N zte-pond / zte-ponctl / zte-core.
#
# Example cross-compile for SK-D840N (ImmortalWrt aarch64 musl rootfs via static glibc):
#   make -C tools/zte-pon-tools CC=/usr/bin/aarch64-linux-gnu-gcc LDFLAGS=-static
#   /usr/bin/aarch64-linux-gnu-strip tools/zte-pon-tools/zte-core \
#       tools/zte-pon-tools/zte-pond tools/zte-pon-tools/zte-ponctl

CC ?= gcc
CFLAGS ?= -O2
LDFLAGS ?=
STRIP ?= strip
UAPI_INC ?= ../../kernel-overlays-73/include/uapi

COMMON_CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Wshadow -Wformat=2 \
	-ffunction-sections -fdata-sections -I$(UAPI_INC) -Isrc
COMMON_LDFLAGS := -Wl,--gc-sections
LIBS := -lm

POND_SRCS := src/uci_cfg.c src/omci_mib.c src/omci_flow.c src/epon_oam.c src/main.c
PONCTL_SRCS := src/uci_cfg.c src/ponctl.c

POND_OBJS := $(POND_SRCS:src/%.c=build/standalone/%.o)
PONCTL_OBJS := $(PONCTL_SRCS:src/%.c=build/standalone/%.o)

CORE_SRCS := src/zte_core_pon.c src/uci_cfg.c src/omci_mib.c src/omci_flow.c \
	src/epon_oam.c src/main.c src/ponctl.c
CORE_OBJS := $(CORE_SRCS:src/%.c=build/multicall/%.o)

all: zte-pond zte-ponctl zte-core

build/standalone build/multicall:
	mkdir -p $@

build/standalone/%.o: src/%.c src/zte_pond.h | build/standalone
	$(CC) $(CFLAGS) $(COMMON_CFLAGS) $(CPPFLAGS) -c -o $@ $<

build/multicall/%.o: src/%.c src/zte_pond.h | build/multicall
	$(CC) $(CFLAGS) $(COMMON_CFLAGS) -DZTE_CORE_MULTICALL=1 $(CPPFLAGS) -c -o $@ $<

zte-pond: $(POND_OBJS)
	$(CC) $(CFLAGS) $(COMMON_CFLAGS) $(LDFLAGS) $(COMMON_LDFLAGS) -o $@ $(POND_OBJS) $(LIBS)

zte-ponctl: $(PONCTL_OBJS)
	$(CC) $(CFLAGS) $(COMMON_CFLAGS) $(LDFLAGS) $(COMMON_LDFLAGS) -o $@ $(PONCTL_OBJS) $(LIBS)

zte-core: $(CORE_OBJS)
	$(CC) $(CFLAGS) $(COMMON_CFLAGS) $(LDFLAGS) $(COMMON_LDFLAGS) -o $@ $(CORE_OBJS) $(LIBS)

strip: all
	$(STRIP) zte-pond zte-ponctl zte-core

clean:
	rm -rf build zte-pond zte-ponctl zte-core

.PHONY: all strip clean
