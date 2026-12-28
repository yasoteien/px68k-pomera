/*
 * scale.h: RGB565 のフレームを、最近傍補間で画面に出すサイズへ拡大・縮小する。
 *
 * 出力の x 列目には、元の floor((x + 0.5) * w / 出力の幅) 列目をそのまま使う（SDL2 の描画と同じ）。行も同じ。
 * 出力先は CPU のキャッシュが効かないメモリなので読み返さない。1 行分をキャッシュの効くメモリで作り、同じ行が続く間はそれを書く。
 *
 * Copyright (C) 2026 yasoteien. GPL-2.0（リポジトリの COPYING）。
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef POMERA_SCALE_H
#define POMERA_SCALE_H
#include <stdint.h>
#include <string.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#define SC_MAX 1024
/* (x + 0.5) * w / 幅 がちょうど整数になる所（隣り合う 2 列の境目）で、手前の列を使うか。実機の GPU（Mali-400）の描画に合わせる */
#ifndef SC_TIE_X
#define SC_TIE_X 0
#endif
#ifndef SC_TIE_Y
#define SC_TIE_Y 0
#endif

static struct {
   unsigned w, h, dw, dh;
   uint16_t x[SC_MAX], y[SC_MAX];
   struct { uint16_t off; uint8_t t[8]; } g[SC_MAX / 4]; /* 出力 4 画素ごと: 元の行の読み始め（バイト）と、そこから 16 バイトの中の並べ方 */
} sc;

static unsigned sc_map(unsigned i, unsigned n, unsigned out, int tie)
{
   unsigned a = (2 * i + 1) * n, b = 2 * out;
   return a / b - (tie && a % b == 0);
}

/* 元の大きさ w×h と出力の大きさ dw×dh の対応表を作る（同じなら何もしない） */
static void sc_setup(unsigned w, unsigned h, unsigned dw, unsigned dh)
{
   if (sc.w == w && sc.h == h && sc.dw == dw && sc.dh == dh) return;
   for (unsigned i = 0; i < dw; i++) sc.x[i] = sc_map(i, w, dw, SC_TIE_X);
   for (unsigned i = 0; i < dh; i++) sc.y[i] = sc_map(i, h, dh, SC_TIE_Y);
   for (unsigned i = 0; i + 4 <= dw && w >= 8; i += 4) {
      unsigned o = sc.x[i] < w - 8 ? sc.x[i] : w - 8; /* 16 バイトの読み出しが行の終わりを越えないようにする */
      sc.g[i / 4].off = o * 2;
      for (int k = 0; k < 4; k++) { sc.g[i / 4].t[k * 2] = (sc.x[i + k] - o) * 2; sc.g[i / 4].t[k * 2 + 1] = (sc.x[i + k] - o) * 2 + 1; }
   }
   sc.w = w; sc.h = h; sc.dw = dw; sc.dh = dh;
}

static void sc_row_c(uint16_t *out, const uint16_t *in, unsigned from) { for (unsigned i = from; i < sc.dw; i++) out[i] = in[sc.x[i]]; }

static void sc_row(uint16_t *out, const uint16_t *in)
{
   unsigned i = 0;
#ifdef __ARM_NEON
   if (sc.w >= 8 && sc.x[3] - sc.x[0] < 8) /* 4 画素が元の 8 画素に収まる縮小率まで */
      for (; i + 4 <= sc.dw; i += 4) {
         uint8x16_t v = vld1q_u8((const uint8_t *)in + sc.g[i / 4].off);
         uint8x8x2_t p = { { vget_low_u8(v), vget_high_u8(v) } };
         vst1_u8((uint8_t *)(out + i), vtbl2_u8(p, vld1_u8(sc.g[i / 4].t)));
      }
#endif
   sc_row_c(out, in, i);
}

/* stale: 元の行ごとの「描き直された」印（NULL なら全部の行）。戻り値: 書いた行数 */
static unsigned sc_frame(void *dst, size_t dp, const void *src, size_t sp, const uint8_t *stale)
{
   uint16_t line[SC_MAX] __attribute__((aligned(64)));
   unsigned last = ~0u, n = 0;
   for (unsigned y = 0; y < sc.dh; y++) {
      unsigned s = sc.y[y];
      if (stale && !stale[s]) continue;
      if (s != last) { sc_row(line, (const uint16_t *)((const uint8_t *)src + s * sp)); last = s; }
      memcpy((uint8_t *)dst + y * dp, line, sc.dw * 2); n++;
   }
   return n;
}
#endif
