#!/bin/sh
# mkdeb.sh: Pomera DM250（Debian 13、armhf）用の .deb を作る。
#
#   ./mkdeb.sh <バージョン>            例: ./mkdeb.sh 2026.12.13
#   クロスコンパイルする時:   CROSS=arm-linux-gnueabihf- SYSROOT_LIB=/usr/lib/arm-linux-gnueabihf ./mkdeb.sh 2026.12.13
#
# make install の結果をそのまま .deb にまとめる。できた .deb はこのディレクトリに置く。
#
# Copyright (C) 2026 yasoteien. GPL-2.0（リポジトリの COPYING）。
# SPDX-License-Identifier: GPL-2.0-only
set -eu
ver=${1:?使い方: ./mkdeb.sh <バージョン>}
cd "$(dirname "$0")"
pkg=px68k-pomera
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

make all CROSS="${CROSS:-}" SYSROOT_LIB="${SYSROOT_LIB:-}" JOBS="${JOBS:-4}"
make install PREFIX=/usr DESTDIR="$work/root" CROSS="${CROSS:-}" SYSROOT_LIB="${SYSROOT_LIB:-}"
# デバッグ情報（ビルドした場所のパスを含む）を削除する
"${CROSS:-}strip" --strip-unneeded "$work/root/usr/bin/px68k-pomera" "$work/root/usr/bin/drmhz" "$work/root/usr/lib/px68k-pomera/px68k_libretro.so"

mkdir -p "$work/root/DEBIAN"
size=$(du -sk "$work/root/usr" | cut -f1)
cat > "$work/root/DEBIAN/control" <<EOF
Package: $pkg
Version: $ver
Architecture: armhf
Maintainer: yasoteien <263659156+yasoteien@users.noreply.github.com>
Installed-Size: $size
Depends: libc6 (>= 2.38), libstdc++6, libgcc-s1, libsdl2-2.0-0, libasound2t64, libdrm2, alsa-utils, python3, lhasa, curl
Section: otherosfs
Priority: optional
Homepage: https://github.com/yasoteien/px68k-pomera
Description: X68000 emulator for Pomera DM250 (px68k-libretro based)
 A build of px68k-libretro tuned for the Pomera DM250 (Rockchip RK3128),
 with its own frontend that matches the LCD refresh rate to the X68000
 screen, outputs sound to ALSA and MIDI to ALSA rawmidi.
 Includes the IPL-ROM, CGROM and Human68k 3.02 released free of charge
 by Sharp and others. Games are not included; x68-get downloads them
 from their distribution sites.
EOF
find "$work/root" -type d -exec chmod 755 {} +
fakeroot dpkg-deb --build "$work/root" "${pkg}_${ver}_armhf.deb"
ls -l "${pkg}_${ver}_armhf.deb"
