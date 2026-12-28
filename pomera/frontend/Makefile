# px68k-pomera（フロントエンド）と drmhz（液晶リフレッシュレート調整ツール）
#   Pomera 上で: make
#   クロスコンパイルする時: make CC=arm-linux-gnueabihf-gcc SYSROOT_LIB=/usr/lib/arm-linux-gnueabihf
#
# Copyright (C) 2026 yasoteien
# SPDX-License-Identifier: GPL-2.0-only
CC ?= cc
ARCHFLAGS ?= -march=armv7ve -mtune=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard
CFLAGS ?= -O2 -Wall -Wno-unused-variable -Wno-misleading-indentation -Wno-format-truncation
SYSROOT_LIB ?=
LIBDIR := $(if $(SYSROOT_LIB),-L$(SYSROOT_LIB),)
INC := -I../../libretro-common/include -I/usr/include/SDL2 -I/usr/include/libdrm -D_REENTRANT

all: px68k-pomera drmhz

px68k-pomera: px68k-pomera.c vop.h scale.h
	$(CC) $(CFLAGS) $(ARCHFLAGS) $(INC) $< -o $@ $(LIBDIR) -ldl -lpthread -lSDL2 -lasound -ldrm -lm

drmhz: drmhz.c
	$(CC) $(CFLAGS) $(ARCHFLAGS) -I/usr/include/libdrm $< -o $@ $(LIBDIR) -ldrm

clean:
	rm -f px68k-pomera drmhz

.PHONY: all clean
