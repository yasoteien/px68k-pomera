/* C68K・Cyclone ビルド用の互換定義（Musashi 専用の呼び出しを m68000_get_reg/set_reg へ変換する）。
 * Makefile.common が C68K=1 または CYCLONE=1 の時に -include する。
 * px68k-libretro（uraraworks 版）は Musashi 前提の呼び出しを x68k/ と libretro.c に持つため。 */
/* Copyright (C) 2026 yasoteien
 * SPDX-License-Identifier: GPL-2.0-only */
#ifndef C68K_COMPAT_H
#define C68K_COMPAT_H
#if (defined(HAVE_C68K) || defined(HAVE_CYCLONE)) && !defined(__cplusplus)
#include <stdint.h>
uint32_t m68000_get_reg(int regnum);
void m68000_set_reg(int regnum, uint32_t val);
enum { C68KC_PC = 1, C68KC_SP, C68KC_ISP, C68KC_USP, C68KC_MSP, C68KC_SR,
       C68KC_D0 = 14, C68KC_A0 = 22 };
#define M68K_REG_PC  C68KC_PC
#define M68K_REG_PPC C68KC_PC
#define M68K_REG_SP  C68KC_SP
#define M68K_REG_ISP C68KC_ISP
#define M68K_REG_USP C68KC_USP
#define M68K_REG_SR  C68KC_SR
#define M68K_REG_D0 (C68KC_D0+0)
#define M68K_REG_D1 (C68KC_D0+1)
#define M68K_REG_D2 (C68KC_D0+2)
#define M68K_REG_D3 (C68KC_D0+3)
#define M68K_REG_D4 (C68KC_D0+4)
#define M68K_REG_D5 (C68KC_D0+5)
#define M68K_REG_D6 (C68KC_D0+6)
#define M68K_REG_D7 (C68KC_D0+7)
#define M68K_REG_A0 (C68KC_A0+0)
#define M68K_REG_A1 (C68KC_A0+1)
#define M68K_REG_A2 (C68KC_A0+2)
#define M68K_REG_A3 (C68KC_A0+3)
#define M68K_REG_A4 (C68KC_A0+4)
#define M68K_REG_A5 (C68KC_A0+5)
#define M68K_REG_A6 (C68KC_A0+6)
#define M68K_REG_A7 (C68KC_A0+7)
#define m68k_get_reg(ctx, r) m68000_get_reg(r)
#define m68k_set_reg(r, v)   m68000_set_reg((r), (v))
#endif
#endif
