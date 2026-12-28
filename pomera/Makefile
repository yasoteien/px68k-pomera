# Pomera DM250 用の px68k（X68000 エミュレータ）をビルドしてインストールする
#
#   Pomera 上で:  make && sudo make install
#   クロスコンパイル: make CROSS=arm-linux-gnueabihf- SYSROOT_LIB=/usr/lib/arm-linux-gnueabihf
#   インストール先を変える: make install PREFIX=/usr/local DESTDIR=...
#   68000 コアは Cyclone（ARM アセンブラ）。C68K にする時: make CYCLONE=0 ／ CYCLONE=0 ./mkdeb.sh <バージョン>
#
# Copyright (C) 2026 yasoteien. GPL-2.0（リポジトリの COPYING）。
# SPDX-License-Identifier: GPL-2.0-only

CROSS ?=
SYSROOT_LIB ?=
PREFIX ?= /usr
DESTDIR ?=
JOBS ?= 4
CYCLONE ?= 1

LIBDIR := $(PREFIX)/lib/px68k-pomera
BINDIR := $(PREFIX)/bin
DOCDIR := $(PREFIX)/share/doc/px68k-pomera
TOP := ..

all: core frontend

core:
	$(MAKE) -C $(TOP) -f Makefile.libretro platform=pomera CYCLONE=$(CYCLONE) CC=$(CROSS)gcc CXX=$(CROSS)g++ -j$(JOBS)

frontend:
	$(MAKE) -C frontend CC=$(CROSS)gcc SYSROOT_LIB=$(SYSROOT_LIB)

install: all
	install -d $(DESTDIR)$(LIBDIR)/system $(DESTDIR)$(LIBDIR)/tools $(DESTDIR)$(LIBDIR)/x68 $(DESTDIR)$(BINDIR) $(DESTDIR)$(DOCDIR)
	install -m 644 $(TOP)/px68k_libretro.so $(DESTDIR)$(LIBDIR)/px68k_libretro.so
	install -m 644 system/iplrom.dat system/cgrom.dat system/human302.xdf system/許諾条件.txt system/README.md $(DESTDIR)$(LIBDIR)/system/
	install -m 755 tools/mkfd.py $(DESTDIR)$(LIBDIR)/tools/mkfd.py
	install -m 644 x68/POWEROFF.R x68/poweroff.s $(DESTDIR)$(LIBDIR)/x68/
	install -m 755 frontend/px68k-pomera frontend/drmhz $(DESTDIR)$(BINDIR)/
	for f in x68 x68-get; do sed 's|/usr/lib/px68k-pomera|$(LIBDIR)|' scripts/$$f > $(DESTDIR)$(BINDIR)/$$f; chmod 755 $(DESTDIR)$(BINDIR)/$$f; done
	install -m 644 $(wildcard README.md MANUAL.md SOFTWARE.md CHANGELOG.md) $(TOP)/COPYING $(DESTDIR)$(DOCDIR)/
	install -m 644 $(TOP)/fmgen/readme.txt $(DESTDIR)$(DOCDIR)/fmgen-readme.txt
ifeq ($(CYCLONE),1)
	install -m 644 $(TOP)/m68000/cyclone/README.md $(DESTDIR)$(DOCDIR)/cyclone-README.md
	install -m 644 $(TOP)/m68000/cyclone/License.txt $(DESTDIR)$(DOCDIR)/cyclone-License.txt
endif

clean:
	$(MAKE) -C $(TOP) -f Makefile.libretro platform=pomera clean
	$(MAKE) -C frontend clean

.PHONY: all core frontend install clean
