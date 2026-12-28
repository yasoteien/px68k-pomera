/*
 * px68k-pomera: Pomera DM250 で px68k-libretro（X68000 エミュレータコア）を動かすフロントエンド。
 *
 *  - 画面: コンソールでは、画面に出すサイズへ拡大したフレーム（scale.h）を表示コントローラ VOP に直接渡す（vop.h）。X11 や VOP が使えない時は
 *    SDL2（GLES2 = Mali400）で描く。液晶のリフレッシュレートを X68000 側に合わせる（--sync-display）
 *  - コア実行・描画・音声・MIDI を別スレッドに分け、CPU0（USB 割り込みが集中する）以外に固定する
 *  - 音声: ALSA 直接出力（plughw）。MIDI: コア側 MIDI ボード（CZ-6BM1）の出力を ALSA rawmidi へ、
 *    ゲスト時刻に合わせて送信タイミングを調整して送信する
 *  - 入力: keyd の仮想キーボードを排他取得して読む。パッドは SDL の GameController
 *
 * 通常プレイ時は --play（後述の使い方を参照）。計測・プロファイル用機能（--headless、X68PROF など）も残してある。
 * 設計理由と実測値は、リポジトリの pomera/MANUAL.md を参照。
 *
 * Copyright (C) 2026 yasoteien
 * SPDX-License-Identifier: GPL-2.0-only
 * This program is free software; you can redistribute it and/or modify it under the terms of the
 * GNU General Public License version 2 as published by the Free Software Foundation.
 */
#define _GNU_SOURCE
#include <sched.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <math.h>
#include <SDL2/SDL.h>
#include "libretro.h"
#include <pthread.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/time.h>
/* X68PROF=ファイル: コアスレッドの実行位置（PC）を 1ms ごとに記録する簡易プロファイラ（perf の代わり） */
#define PROF_MAX 400000
static uintptr_t *prof_pc; static volatile long prof_n; static pthread_t prof_thread; static int prof_on;
static void prof_sig(int sig, siginfo_t *si, void *uc)
{
   (void)sig; (void)si;
   if (!pthread_equal(pthread_self(), prof_thread)) return;
   if (prof_n < PROF_MAX) prof_pc[prof_n++] = ((ucontext_t *)uc)->uc_mcontext.arm_pc;
}

static const char *opt_sysdir = ".";
static char opt_browse[PATH_MAX]; /* コアのメニューで開くファイル一覧の初期ディレクトリ（起動した FD イメージまたは .m3u のディレクトリ） */
static char opt_cpu[32] = "10";
static const char *opt_ram = "12MB";
static const char *opt_fskip = NULL; /* px68k_frameskip: "1/2 Frame" など */
static const char *opt_hdd = NULL;   /* --hdd: SASI の HDD0（コアの px68k_pomera_hdd0） */
static int opt_headless = 0, opt_vsync = 0;
static volatile int shutdown_req = 0; /* X68000 のソフトが電源を切った（RETRO_ENVIRONMENT_SHUTDOWN） */
static int opt_sync_display = 0; /* 液晶のリフレッシュレートを X68000 の画面に合わせる */
static double opt_seconds = 60.0;
static int opt_pin = 0; /* --pin: コア実行=CPU3、描画=CPU2、音声=CPU1 に固定（CPU0 は USB の割り込み） */
static const char *opt_video = "auto"; /* --video: auto（VOP が使えれば VOP）・sdl */
static int vop_on; /* VOP へ直接出している */
static int opt_smooth; /* --scale smooth: なめらかな拡大（VOP の補間、SDL2 では linear）。既定は最近傍 */
static const char *opt_pattern = NULL; /* --pattern: コアの代わりに模様を流す（画面の出力の計測用） */
static const char *opt_ppm = NULL; /* --ppm で最後の画面を書き出す */

static const void *last_fb; static unsigned last_w, last_h; static size_t last_pitch;
static int fb_dirty;
static long audio_frames;
static retro_frame_time_callback_t ft_cb; static retro_usec_t ft_ref;
/* コアが SET_SYSTEM_AV_INFO で通知する現在のフレームレート（FPS。画面モードで 61.46 / 55.46 と変わる） */
static volatile double cur_fps; static double guest_acc_ms;

static double thread_cpu_ms(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static double process_cpu_ms(void) { struct timespec t; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

/* ログ: 計算・音声・描画のスレッドからは stderr へ直接書かない。stderr が SD カード上のファイルの時、
 * カーネルが書き戻しをしている間は write が 1 秒前後戻らないことがあり（実測 973ms）、音声スレッドが止まると
 * ALSA のバッファが尽きて音が途切れる。1 行ずつノンブロッキングのパイプへ入れ、優先度を上げないログスレッドが
 * stderr へ書く。パイプが満杯の時は、その行を捨てて数える（log_dropped） */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>
static int log_wfd = -1, log_rfd = -1; static long log_dropped; static unsigned long log_in, log_out; /* パイプへ入れた・stderr へ書き終えたバイト数 */
static void *log_thread(void *p)
{
   (void)p; char b[4096];
   for (;;) {
      ssize_t n = read(log_rfd, b, sizeof b);
      if (n > 0) { fwrite(b, 1, (size_t)n, stderr); __atomic_add_fetch(&log_out, (unsigned long)n, __ATOMIC_RELEASE); }
      else if (n == 0 || errno != EINTR) break;
   }
   return NULL;
}
/* 終了時（atexit）に、パイプへ入れた行をログスレッドが stderr へ書き終えるまで待つ（最大 2 秒） */
static void log_flush(void)
{
   if (log_wfd < 0) return;
   for (int i = 0; i < 2000; i++) {
      if (__atomic_load_n(&log_out, __ATOMIC_ACQUIRE) == __atomic_load_n(&log_in, __ATOMIC_ACQUIRE)) break;
      usleep(1000);
   }
}
static void log_start(void)
{
   int fd[2]; pthread_t t;
   if (pipe(fd) != 0) return;
   fcntl(fd[1], F_SETFL, O_NONBLOCK);
   log_rfd = fd[0];
   if (pthread_create(&t, NULL, log_thread, NULL) != 0) { close(fd[0]); close(fd[1]); log_rfd = -1; return; }
   pthread_detach(t);
   log_wfd = fd[1];
   atexit(log_flush);
}
static void logv(const char *fmt, va_list ap)
{
   char b[PIPE_BUF]; /* PIPE_BUF 以下の write は分割されない */
   int n = vsnprintf(b, sizeof b, fmt, ap);
   if (n < 0) return;
   if (n >= (int)sizeof b) n = sizeof b - 1;
   if (log_wfd < 0) { fwrite(b, 1, (size_t)n, stderr); return; }
   if (write(log_wfd, b, (size_t)n) == n) __atomic_add_fetch(&log_in, (unsigned long)n, __ATOMIC_RELEASE);
   else log_dropped++;
}
static void logf_(const char *fmt, ...) { va_list ap; va_start(ap, fmt); logv(fmt, ap); va_end(ap); }

static void core_log(enum retro_log_level lv, const char *fmt, ...)
{
   if (lv < RETRO_LOG_WARN) return;
   va_list ap; va_start(ap, fmt); logv(fmt, ap); va_end(ap);
}

#define VOP_LOG logf_
#include "vop.h"
#include "scale.h"

/* --midi DEV: コアの MIDI ボード（CZ-6BM1）の出力を ALSA rawmidi へ流す */
#include <alsa/asoundlib.h>
#include <pthread.h>
#include <unistd.h>
static const char *opt_midi = NULL;
static const char *opt_midi_type = "GS";
static snd_rawmidi_t *midi_out;
static int midi_state_len, midi_state_cnt; /* 現在のメッセージ長と受信済みバイト数 */
static long midi_bytes, midi_dropped;
static bool midi_in_enabled(void) { return false; }
static bool midi_out_enabled(void) { return opt_midi != NULL; }
static bool midi_read(uint8_t *b) { (void)b; return false; }
/* コアスレッドを止めないよう、MIDI バイトはリングバッファに積み、別スレッドから音源へ送信する */
#define MIDI_RING 65536
/* 各バイトにゲスト時刻を付け、MIDI スレッドは 実時間 = 開始時刻 + ゲスト時刻 + 遅延 で送信する。
 * エミュレータが一時的に遅れても、遅れが opt_midi_latency 以内ならテンポは一定に保たれる。 */
static uint8_t midi_ring[MIDI_RING];
static double midi_ts[MIDI_RING];
static volatile unsigned long midi_w, midi_r;
static long midi_ring_overflow, midi_late, midi_stuck;
static FILE *trace_fp; static double midi_late_max, midi_late_sum;
static double opt_midi_latency = 500.0; /* ms */
static double now_ms(void);
extern double midi_guest_now(void); /* ゲスト時刻（ms）を返す。core_thread 側で定義 */
extern double midi_t0(void);
static void rt_self(int prio);
static void *midi_thread(void *p)
{
   (void)p;
   { cpu_set_t set; CPU_ZERO(&set); CPU_SET(2, &set); pthread_setaffinity_np(pthread_self(), sizeof set, &set); rt_self(35); }
   while (1) {
      unsigned long w = midi_w, r = midi_r;
      if (w == r) { usleep(1000); continue; }
      double due = midi_t0() + midi_ts[r % MIDI_RING] + opt_midi_latency, n = now_ms();
      if (n < due) { double ms = due - n; if (ms > 2) ms = 2; usleep((useconds_t)(ms * 1000)); continue; }
      if (n - due > 20) midi_late++;
      if (n - due > midi_late_max) midi_late_max = n - due; midi_late_sum += n > due ? n - due : 0;
      if (trace_fp) fprintf(trace_fp, "M %.2f %.2f %.2f %02x\n", midi_ts[r % MIDI_RING], due - midi_t0(), n - midi_t0(), midi_ring[r % MIDI_RING]);
      double ts = midi_ts[r % MIDI_RING];
      uint8_t buf[256]; size_t k = 0;
      while (r != w && k < sizeof buf && midi_ts[r % MIDI_RING] == ts) buf[k++] = midi_ring[r++ % MIDI_RING];
      /* ノンブロッキングで書き込む。出力先が詰まって 1 秒書けなければ破棄する（USB の MIDI 機器が応答しなくなっても全体を止めない） */
      size_t o = 0; double t0w = now_ms();
      while (o < k) {
         ssize_t wr = snd_rawmidi_write(midi_out, buf + o, k - o);
         if (wr > 0) { o += wr; continue; }
         if (now_ms() - t0w > 1000) { midi_stuck += k - o; break; }
         usleep(1000);
      }
      __sync_synchronize(); midi_r = r;
   }
   return NULL;
}
static void midi_put(uint8_t b)
{
   if (midi_w - midi_r >= MIDI_RING) { midi_ring_overflow++; return; }
   midi_ring[midi_w % MIDI_RING] = b; midi_ts[midi_w % MIDI_RING] = midi_guest_now(); __sync_synchronize(); midi_w++;
}
static bool midi_write(uint8_t b, uint32_t delta)
{
   (void)delta;
   if (!opt_midi) return false; /* 出力先を開けなかった後は MIDI を送らない（NULL で開き直すと ALSA の assert で落ちるため） */
   if (!midi_out) {
      if (snd_rawmidi_open(NULL, &midi_out, opt_midi, SND_RAWMIDI_NONBLOCK) < 0) { logf_("midi open failed: %s\n", opt_midi); opt_midi = NULL; return false; }
      logf_("midi=%s type=%s\n", opt_midi, opt_midi_type);
      pthread_t t; pthread_create(&t, NULL, midi_thread, NULL); pthread_detach(t);
   }
   /* コアはショートメッセージを常に 3 バイトで送る。2 バイトメッセージ（Cx・Dx）の 3 バイト目を破棄する */
   if (b >= 0x80 && b < 0xf0) { midi_state_len = ((b & 0xf0) == 0xc0 || (b & 0xf0) == 0xd0) ? 2 : 3; midi_state_cnt = 1; }
   else if (b >= 0xf0 && b < 0xf8) { midi_state_len = 0; midi_state_cnt = 0; } /* SysEx など: そのまま通す */
   else if (b < 0x80 && midi_state_len) {
      if (midi_state_cnt >= midi_state_len) { midi_dropped++; midi_state_cnt = 0; return true; }
      midi_state_cnt++;
   }
   midi_bytes++;
   midi_put(b);
   return true;
}
static bool midi_flush(void) { return true; } /* 送信は MIDI スレッドに任せる */

static bool env_cb(unsigned cmd, void *data)
{
   switch (cmd) {
   case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
   case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
   case RETRO_ENVIRONMENT_GET_CONTENT_DIRECTORY:
      *(const char **)data = opt_sysdir; return true;
   case RETRO_ENVIRONMENT_GET_FILE_BROWSER_START_DIRECTORY:
      if (!opt_browse[0]) return false;
      *(const char **)data = opt_browse; return true;
   case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
      return *(enum retro_pixel_format *)data == RETRO_PIXEL_FORMAT_RGB565;
   case RETRO_ENVIRONMENT_GET_CAN_DUPE:
      *(bool *)data = true; return true;
   case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
      ((struct retro_log_callback *)data)->log = core_log; return true;
   case RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK: {
      const struct retro_frame_time_callback *f = data; ft_cb = f->callback; ft_ref = f->reference; return true;
   }
   case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
      cur_fps = ((const struct retro_system_av_info *)data)->timing.fps; return true;
   case RETRO_ENVIRONMENT_SET_GEOMETRY:
      return true;
   case RETRO_ENVIRONMENT_GET_MIDI_INTERFACE: {
      if (!opt_midi) return false;
      struct retro_midi_interface *m = data;
      m->input_enabled = midi_in_enabled; m->output_enabled = midi_out_enabled;
      m->read = midi_read; m->write = midi_write; m->flush = midi_flush;
      return true;
   }
   case RETRO_ENVIRONMENT_SHUTDOWN:
      shutdown_req = 1; return true;
   case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
      *(bool *)data = false; return true;
   case RETRO_ENVIRONMENT_GET_VARIABLE: {
      struct retro_variable *v = data;
      v->value = NULL;
      if (!strcmp(v->key, "px68k_cpuspeed")) v->value = opt_cpu;
      else if (!strcmp(v->key, "px68k_ramsize")) v->value = opt_ram;
      else if (!strcmp(v->key, "px68k_frameskip")) v->value = opt_fskip;
      else if (!strcmp(v->key, "px68k_pomera_hdd0")) v->value = opt_hdd;
      else if (!strcmp(v->key, "px68k_adjust_frame_rates") && opt_sync_display) v->value = "disabled"; /* 丸めなしの本来のリフレッシュレート（55.46・61.46）を使う */
      /* MIDI ボード（CZ-6BM1）のエミュレーションは、MIDI 出力先が無くても常に有効にする。px68k は読み出し時の
       * バスエラーを CPU に伝えないので、ボード無しだと ZMUSIC などが「有り」と誤って判断し、
       * 送信準備完了を永久に待って停止する（男弾・SION IV で確認）。出力先が無ければ送信データは破棄する */
      else if (!strcmp(v->key, "px68k_midi_output")) v->value = "enabled";
      else if (!strcmp(v->key, "px68k_midi_output_type")) v->value = opt_midi_type;
      return v->value != NULL;
   }
   default: return false;
   }
}

/* --threaded: エミュレータは別スレッドで回し、フレームはここへコピーして描画側（main）が受け取る */
#include <pthread.h>
static int opt_threaded = 0, opt_pace = 0, opt_copy_every = 1; static long vcount;
static pthread_mutex_t fb_mx = PTHREAD_MUTEX_INITIALIZER;
static uint16_t *fb_pend, *fb_show; static unsigned pend_w, pend_h; static int pend_new;
static long frames_dropped; /* 描画側が取得する前に上書きされたフレーム */
/* --sync-display の時はキュー: 届いたフレームを最大 QN 枚保持し、VSync ごとに 1 枚ずつ出力する */
#define QN 4
#define QB VOP_NBUF /* 絵の置き場の数。VOP では表示中と切り替え待ちの 2 枚に書かないよう、待ち行列より 2 枚多く回す */
static uint16_t *qbuf[QB], *qsrc[QB]; static unsigned qw_[QB], qh_[QB]; static size_t qp_[QB]; /* 置き場に入っている絵の幅・高さと、1 行のバイト数 */
static unsigned qsw[QB], qsh[QB]; /* コアが描いた元の幅・高さ（VOP へ最近傍で出す時は、置き場には拡大した絵が入る） */
/* 待ち行列の 1 件ごとの、絵の置き場の番号。-1 は VOP で出せない大きさの絵で、順番だけを取る（コアの歩みは液晶に合わせたまま、
 * 置き場は進めない。進めると、表示し続けている前の絵の置き場までコアが追いついて書いてしまう） */
static int q_slot[QB]; static unsigned long slot_n;
static volatile unsigned long q_w, q_r; static long q_drops, q_repeats;
/* キューのスロットへは、前回そのスロットへコピーしてからコアが描いた行だけをコピーする（全面のコピーは 768×512 で約 2ms かかる）。
 * コアが px68k_take_drawn_lines を持たない時や、画面のサイズ・アドレスが変わった時は、全面をコピーする */
static void (*core_take_drawn)(uint8_t *out, unsigned n);
static uint8_t q_stale[QB][1024]; static int q_valid[QB];
static const void *q_src; static unsigned q_srcw, q_srch; static size_t q_srcpitch;
static long q_rows_copied, q_verify_bad; static int q_verify = -1; /* X68VERIFYQ=1: コピーした後にスロット全体を元と比べる（検証用） */
static double copy_ms_sum; static long copy_n; /* 1 枚の写しにかかった CPU 時間 */

/* X68VERIFY=1（検査用。遅くなるので計測では使わない）: 写す前の絵と、表示を終えた時の VOP のメモリを 16 行おきに比べる。
 * 写し間違いと、表示中の絵への上書きを見つける */
static int verify; static uint32_t qsum[QB]; static long verify_n, verify_bad;
static uint32_t row_sum(const void *p, size_t pitch, unsigned w, unsigned h)
{
   uint32_t a = 2166136261u;
   for (unsigned y = 0; y < h; y += 16) { const uint16_t *q = (const uint16_t *)((const uint8_t *)p + y * pitch); for (unsigned x = 0; x < w; x++) a = (a ^ q[x]) * 16777619u; }
   return a;
}
static uint32_t scaled_sum(const void *p, size_t pitch) /* 拡大した絵の期待値。NEON を使わない道で計算する */
{
   uint32_t a = 2166136261u; uint16_t l[SC_MAX];
   for (unsigned y = 0; y < sc.dh; y += 16) { sc_row_c(l, (const uint16_t *)((const uint8_t *)p + sc.y[y] * pitch), 0); for (unsigned x = 0; x < sc.dw; x++) a = (a ^ l[x]) * 16777619u; }
   return a;
}
static void copy_frame(uint16_t *dst, size_t dp, const void *src, size_t sp, unsigned w, unsigned h)
{
   double c = thread_cpu_ms();
   for (unsigned y = 0; y < h; y++) memcpy((uint8_t *)dst + y * dp, (const uint8_t *)src + y * sp, w * 2);
   copy_ms_sum += thread_cpu_ms() - c; copy_n++;
}

static void video_cb(const void *d, unsigned w, unsigned h, size_t pitch)
{
   if (!d) return;
   /* 画面モードを変える途中では、表示範囲の終わりが始まりより前になり、大きさが 0 や負（符号なしの巨大な値）になる事がある */
   if (w > 1024) w = w >> 31 ? 0 : 1024;
   if (h > 1024) h = h >> 31 ? 0 : 1024;
   last_fb = d; last_w = w; last_h = h; last_pitch = pitch; fb_dirty = 1;
   if (opt_threaded) {
      if (vcount++ % opt_copy_every) return; /* N フレームに 1 回だけコピーする */
      int direct = vop_on;
      if (opt_sync_display || direct) {
         /* 描いた行のフラグは、コピーしないフレームの分もすべてのスロットにためる */
         if (d != q_src || w != q_srcw || h != q_srch || pitch != q_srcpitch || !core_take_drawn) {
            memset(q_valid, 0, sizeof q_valid); q_src = d; q_srcw = w; q_srch = h; q_srcpitch = pitch;
         }
         if (core_take_drawn) {
            uint8_t dl[1024]; core_take_drawn(dl, h);
            for (int j = 0; j < QB; j++) for (unsigned y = 0; y < h; y++) q_stale[j][y] |= dl[y];
         }
         if (q_w - q_r >= (opt_sync_display ? QN : 1)) { if (opt_sync_display) q_drops++; else frames_dropped++; return; } /* キューが満杯（描画が遅れている）: 破棄する */
         if (direct && !vop_can_show(w, h)) { q_slot[q_w % QB] = -1; __sync_synchronize(); q_w++; return; }
         int k = slot_n++ % QB; uint16_t *dst; size_t dp; unsigned ow = w, oh = h;
         int scale = direct && !opt_smooth;
         if (scale) { sc_setup(w, h, vop.dw, vop.dh); ow = sc.dw; oh = sc.dh; }
         if (direct) { dst = (uint16_t *)vop.map[k]; dp = vop.pitch; }
         else { if (!qbuf[k]) qbuf[k] = malloc(1024 * 1024 * 2); dst = qbuf[k]; dp = w * 2; }
         if (qsrc[k] != dst || qp_[k] != dp || qsw[k] != w || qsh[k] != h) q_valid[k] = 0; /* 動作中に VOP から SDL の描画へ替わった時は、コピー先が変わる */
         qsrc[k] = dst; qp_[k] = dp; qsw[k] = w; qsh[k] = h;
         double c = thread_cpu_ms(); const uint8_t *stale = q_valid[k] ? q_stale[k] : NULL;
         if (scale) q_rows_copied += sc_frame(dst, dp, d, pitch, stale);
         else for (unsigned y = 0; y < h; y++)
            if (!stale || stale[y]) { memcpy((uint8_t *)dst + y * dp, (const uint8_t *)d + y * pitch, w * 2); q_rows_copied++; }
         copy_ms_sum += thread_cpu_ms() - c; copy_n++;
         q_valid[k] = core_take_drawn != NULL;
         memset(q_stale[k], 0, sizeof q_stale[k]);
         if (q_verify < 0) q_verify = getenv("X68VERIFYQ") && atoi(getenv("X68VERIFYQ"));
         if (q_verify) for (unsigned y = 0; y < oh; y++) {
            uint16_t l[SC_MAX]; const void *want = (const uint8_t *)d + y * pitch;
            if (scale) { sc_row_c(l, (const uint16_t *)((const uint8_t *)d + sc.y[y] * pitch), 0); want = l; }
            if (memcmp((uint8_t *)dst + y * dp, want, ow * 2)) q_verify_bad++;
         }
         if (verify) qsum[k] = scale ? scaled_sum(d, pitch) : row_sum(d, pitch, w, h);
         qw_[k] = ow; qh_[k] = oh; q_slot[q_w % QB] = k; __sync_synchronize(); q_w++;
         return;
      }
      pthread_mutex_lock(&fb_mx);
      if (pend_new) { frames_dropped++; pthread_mutex_unlock(&fb_mx); return; } /* 描画側が未取得ならコピーしない */
      for (unsigned y = 0; y < h; y++) memcpy(fb_pend + y * w, (const uint8_t *)d + y * pitch, w * 2);
      pend_w = w; pend_h = h;
      pend_new = 1;
      pthread_mutex_unlock(&fb_mx);
   }
}
/* --audio DEV: エミュレータの音をリングバッファへため、別スレッドで ALSA へ書く */
#include <alsa/asoundlib.h>
static const char *opt_audio = NULL;
#define RING_FRAMES 65536 /* 2ch で 1 フレーム単位。約 1.5 秒（44.1kHz） */
static int16_t ring[RING_FRAMES * 2];
static volatile unsigned long ring_w, ring_r; /* 書いた・読んだ累計のフレーム数 */
static long ring_overflow, audio_starve, audio_xrun; static unsigned audio_rate;
static volatile int audio_quit;
static volatile int core_done;

static void ring_push(const int16_t *d, size_t n)
{
   unsigned long w = ring_w, r = ring_r;
   if (w - r + n > RING_FRAMES) { ring_overflow++; return; }
   for (size_t i = 0; i < n; i++) { unsigned long k = (w + i) % RING_FRAMES; ring[k * 2] = d[i * 2]; ring[k * 2 + 1] = d[i * 2 + 1]; }
   __sync_synchronize();
   ring_w = w + n;
}

static void rt_self(int prio)
{
   /* リアルタイム優先度（Pomera は一般ユーザーでも rtprio 50 まで）。失敗しても続ける */
   struct sched_param sp = { .sched_priority = prio };
   if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) logf_("rt prio %d: not allowed\n", prio);
}

static void pin_self(int cpu)
{
   if (opt_pin && (cpu == 1 || cpu == 3)) rt_self(cpu == 1 ? 40 : 30); /* 音声 40・コア実行 30。描画は通常優先度のまま */
   if (!opt_pin) return;
   cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
   pthread_setaffinity_np(pthread_self(), sizeof set, &set);
}

/* 1 ピリオドを書く。xrun（アンダーラン）なら回復して、同じ分をもう一度書く。回復できない時（機器を抜いた時など）は
 * 1 ピリオド分眠る。このスレッドが回り続けると、同じ CPU1 で下の優先度にいる FM 音源の合成のスレッドが動けず、
 * それを待つ計算のスレッドも止まるため */
/* 出力の整え（ALSA へ渡す直前。X68AUDIOCLEAN=0 で切れる）:
 * (1) 直流を取る 1 次の高域通過（約 5Hz）。鳴らした後に X68000 側の出力に直流が残っても 0 へ戻す。
 * (2) ゼロクリップ: 絶対値が CLIP_TH 未満の値が CLIP_HOLD サンプル続いたら、約 5ms かけて 0 へ下げる。
 *     大きな値が来たら約 1ms で戻す（急に切ると、それ自体がクリックになるため）。 */
enum { CLIP_TH = 16, CLIP_HOLD = 441 };
static int clean_on = 1;
static float dc_x[2], dc_y[2], gate_g = 1.0f; static int quiet_n;
static void audio_clean(int16_t *buf, size_t n)
{
   if (!clean_on) return;
   const float R = 0.99929f; /* 1 - 2π×5/44100 */
   for (size_t i = 0; i < n; i++) {
      int loud = 0;
      for (int c = 0; c < 2; c++) {
         float x = buf[i * 2 + c], y = x - dc_x[c] + R * dc_y[c];
         dc_x[c] = x; dc_y[c] = y;
         if (y >= CLIP_TH || y <= -CLIP_TH) loud = 1;
      }
      if (loud) { quiet_n = 0; gate_g += 1.0f / 44.0f; if (gate_g > 1.0f) gate_g = 1.0f; }
      else if (quiet_n < CLIP_HOLD) quiet_n++;
      else { gate_g -= 1.0f / 220.0f; if (gate_g < 0.0f) gate_g = 0.0f; }
      for (int c = 0; c < 2; c++) {
         float v = dc_y[c] * gate_g;
         buf[i * 2 + c] = (int16_t)(v > 32767.0f ? 32767 : (v < -32768.0f ? -32768 : v));
      }
   }
}
/* 音が足りない時のつなぎ: 足りない間は最後に出した値を約 5ms かけて 0 へ下げ、音が戻ったら同じ長さで元の音量へ上げる。
 * 音量は 1 サンプルに 1 段ずつしか動かさず、ピリオドをまたいで続けるので、ring が空になった時や下げる途中で
 * 音が戻った時も段差ができない。have: buf の先頭から何サンプルが本物の音か（残りをここで埋める） */
enum { FADE = 220 };
static float fade_g[FADE + 1]; static int fade_pos; static int16_t fade_l, fade_r; /* fade_pos: 0 = 元の音量、FADE = 無音 */
static void audio_fade(int16_t *buf, size_t have, size_t n)
{
   if (fade_g[0] == 0) for (int i = 0; i <= FADE; i++) fade_g[i] = 0.5f + 0.5f * cosf((float)M_PI * i / FADE);
   if (have == n && fade_pos == 0) { fade_l = buf[n * 2 - 2]; fade_r = buf[n * 2 - 1]; return; }
   for (size_t i = 0; i < n; i++) {
      if (i < have) { fade_l = buf[i * 2]; fade_r = buf[i * 2 + 1]; if (fade_pos > 0) fade_pos--; }
      else if (fade_pos < FADE) fade_pos++;
      buf[i * 2] = (int16_t)(fade_l * fade_g[fade_pos]); buf[i * 2 + 1] = (int16_t)(fade_r * fade_g[fade_pos]);
   }
}
static void pcm_write(snd_pcm_t *pcm, int16_t *buf, snd_pcm_uframes_t n)
{
   audio_clean(buf, n);
   snd_pcm_sframes_t w = snd_pcm_writei(pcm, buf, n);
   if (w >= 0) return;
   audio_xrun++;
   /* 装置は止まっていて、この buf の頭から鳴り始める。急に鳴らさず、0 から上げる */
   for (size_t i = 0; i < FADE && i < n; i++) { float g = fade_g[0] == 0 ? 1.0f : fade_g[FADE - i]; buf[i * 2] = (int16_t)(buf[i * 2] * g); buf[i * 2 + 1] = (int16_t)(buf[i * 2 + 1] * g); }
   if (snd_pcm_recover(pcm, (int)w, 1) == 0 && snd_pcm_writei(pcm, buf, n) >= 0) return;
   usleep((useconds_t)(n * 1000000ULL / audio_rate));
}

static void *audio_thread(void *p)
{
   (void)p; pin_self(1);
   snd_pcm_t *pcm;
   if (snd_pcm_open(&pcm, opt_audio, SND_PCM_STREAM_PLAYBACK, 0) < 0) { logf_("audio open failed: %s\n", opt_audio); return NULL; }
   /* ALSA 側のバッファ量は 186ms を目安にする（重い場面の計算の遅れを吸収するため） */
   if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, audio_rate, 1, 186000) < 0) { logf_("audio params failed\n"); return NULL; }
   /* 再生開始しきい値は約 93ms、過剰バッファの目安は約 186ms。LIMIT（約 372ms）を超えてたまった時
    * （このスレッドか ALSA の出力が止まっていた後）は、間引きで詰めると 2 倍速の音が 1 秒以上続くので、
    * 古い分を一度に捨てて START まで戻す */
   enum { PER = 512, START = 4096, HIGH = 8192, LIMIT = 16384, TARGET = 4096 }; /* TARGET: 重い場面で計算が一時的に遅れても音が尽きないよう、約 93ms 分を溜めておく */
   int16_t buf[(PER * 2) * 2];
   while (!audio_quit && ring_w - ring_r < START) usleep(1000);
   double last_rep = now_ms(); long dropped = 0, inserted = 0, prev_starve = 0, skipped = 0, stretched = 0, squeezed = 0;
   double loop_t = 0, gap_max = 0; /* 1 周の間隔の最大（このスレッドが止まっていた長さの目安） */
   const int adj_on = !(getenv("X68AUDIOADJ") && !strcmp(getenv("X68AUDIOADJ"), "0")); /* X68AUDIOADJ=0: 下のたまりの調整をしない（試験用） */
   /* 出力先が null の時は書き込みがすぐ返るので、書いた量に相当する時間だけ待つ（待たないと、このスレッドが CPU1 を使い切る） */
   const int pace_null = snd_pcm_type(pcm) == SND_PCM_TYPE_NULL;
   clean_on = !(getenv("X68AUDIOCLEAN") && !strcmp(getenv("X68AUDIOCLEAN"), "0"));
   const double null_t0 = now_ms(); unsigned long null_frames = 0;
   while (!audio_quit && !core_done) { /* エミュレータ停止後のアンダーランは数えない */
      if (pace_null) {
         double due = null_t0 + null_frames * 1000.0 / audio_rate, n = now_ms();
         if (due > n + 1) { usleep((useconds_t)((due - n) * 1000)); continue; }
         null_frames += PER;
      }
      { double n = now_ms(); if (loop_t > 0 && n - loop_t > gap_max) gap_max = n - loop_t; loop_t = n; }
      unsigned long avail = ring_w - ring_r;
      if (avail < PER) {
         /* バッファ不足: ALSA 側にまだ 1 ピリオド（period）以上残っていれば、無音を差し込まずに待つ */
         snd_pcm_sframes_t delay = 0;
         if (snd_pcm_delay(pcm, &delay) == 0 && delay > PER) { usleep(2000); continue; }
         /* 本当に尽きる直前だけ、残りを出してから 0 へなめらかに下げて埋める */
         audio_starve++;
         for (size_t i = 0; i < avail; i++) { unsigned long k = (ring_r + i) % RING_FRAMES; buf[i * 2] = ring[k * 2]; buf[i * 2 + 1] = ring[k * 2 + 1]; }
         audio_fade(buf, avail, PER);
         __sync_synchronize(); ring_r += avail; inserted += PER - avail;
         pcm_write(pcm, buf, PER);
         continue;
      }
      if (avail > LIMIT) { /* たまりすぎ（止まっていた後）: 古い分を捨てる */
         __sync_synchronize(); ring_r += avail - START; skipped += avail - START; avail = START;
      }
      /* たまりの調整: エミュレータの音の速さと出力先の速さはわずかに違う（液晶のリフレッシュレートが目標値と
       * わずかに違うため、など）。そのままでは ring が少しずつ尽き、上の「0 へ下げて埋める」が繰り返される。
       * ring のたまりを TARGET に保つよう、1 ピリオドで読む量を最大 ±2 フレーム（±0.4%）変える */
      long adj = adj_on ? ((long)avail - TARGET) / 512 : 0; if (adj > 2) adj = 2; if (adj < -2) adj = -2;
      size_t take = (size_t)((long)PER + adj);
      if (take > avail) take = avail;
      if (take < PER) stretched += PER - take; else squeezed += take - PER;
      /* たまりすぎ: 目安を超えた量に応じて、1 ピリオドで最大 1 ピリオド分まで間引いて詰める */
      if (avail > HIGH) {
         size_t extra = (avail - HIGH) / 8; if (extra < 1) extra = 1; if (extra > PER) extra = PER;
         if (avail >= PER + extra) { squeezed -= take - PER; take = PER + extra; dropped += extra; }
      }
      for (size_t o = 0; o < PER; o++) { /* take 個から PER 個へ線形補間で伸縮する（take == PER の時はそのまま写す） */
         unsigned long q = (unsigned long)o * take, i = q / PER, f = q % PER;
         unsigned long k = (ring_r + i) % RING_FRAMES;
         int l = ring[k * 2], r = ring[k * 2 + 1];
         if (f) { /* take < PER の時、i + 1 < take + 1 <= avail。take > PER の時、i + 1 <= take - 1 */
            unsigned long k2 = (k + 1) % RING_FRAMES;
            l += (int)((ring[k2 * 2] - l) * (long)f / PER); r += (int)((ring[k2 * 2 + 1] - r) * (long)f / PER);
         }
         buf[o * 2] = (int16_t)l; buf[o * 2 + 1] = (int16_t)r;
      }
      __sync_synchronize();
      ring_r += take;
      audio_fade(buf, PER, PER);
      pcm_write(pcm, buf, PER);
      if (now_ms() - last_rep > 5000) {
         logf_("[audio] ring=%lu starve+%ld (total %ld) inserted=%ld dropped=%ld skipped=%ld stretched=%ld squeezed=%ld xrun=%ld overflow=%ld gap_max=%.0fms\n",
               ring_w - ring_r, audio_starve - prev_starve, audio_starve, inserted, dropped, skipped, stretched, squeezed, audio_xrun, ring_overflow, gap_max);
         gap_max = 0;
         prev_starve = audio_starve; last_rep = now_ms();
      }
   }
   snd_pcm_drop(pcm); snd_pcm_close(pcm);
   return NULL;
}

static void audio1_cb(int16_t l, int16_t r) { audio_frames++; if (opt_audio) { int16_t s[2] = { l, r }; ring_push(s, 1); } }
static size_t audiob_cb(const int16_t *d, size_t n) { audio_frames += n; if (opt_audio) ring_push(d, n); return n; }
/* ---- 入力 ----
 * キーボード: keyd の仮想キーボード（evdev）を直接読み、EVIOCGRAB で排他取得する
 *   （SDL 経由だと押したキーがログイン画面（agetty）にも流れるため）。
 * パッド: SDL の GameController。十字・左スティック・A/B/X/Y・START・BACK。 */
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <linux/input.h>
static volatile unsigned char key_state[RETROK_LAST];
static volatile uint16_t pad_bits[2];
static int kbd_fd = -1;
static volatile int want_quit;

/* SIGTERM・SIGINT・SIGHUP を受けたら、通常の終了処理で終わる（液晶のリフレッシュレートを元に戻すため）。
 * ハンドラの中ではフラグを立てるだけにする（非同期シグナル安全）。SA_RESETHAND なので、2 度目のシグナルではすぐ終わる */
static void on_quit_signal(int sig)
{
   (void)sig;
   want_quit = 1; core_done = 1; shutdown_req = 1;
}
static void install_quit_signals(void)
{
   struct sigaction sa; memset(&sa, 0, sizeof sa);
   sa.sa_handler = on_quit_signal; sa.sa_flags = SA_RESETHAND; sigemptyset(&sa.sa_mask);
   sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL); sigaction(SIGHUP, &sa, NULL);
}
static double esc_down_at;

static unsigned linux_to_retrok(unsigned c)
{
   if (c >= KEY_1 && c <= KEY_9) return RETROK_1 + (c - KEY_1);
   if (c >= KEY_F1 && c <= KEY_F10) return RETROK_F1 + (c - KEY_F1);
   static const struct { unsigned short k, r; } t[] = {
      {KEY_0,RETROK_0},{KEY_A,RETROK_a},{KEY_B,RETROK_b},{KEY_C,RETROK_c},{KEY_D,RETROK_d},{KEY_E,RETROK_e},{KEY_F,RETROK_f},
      {KEY_G,RETROK_g},{KEY_H,RETROK_h},{KEY_I,RETROK_i},{KEY_J,RETROK_j},{KEY_K,RETROK_k},{KEY_L,RETROK_l},{KEY_M,RETROK_m},
      {KEY_N,RETROK_n},{KEY_O,RETROK_o},{KEY_P,RETROK_p},{KEY_Q,RETROK_q},{KEY_R,RETROK_r},{KEY_S,RETROK_s},{KEY_T,RETROK_t},
      {KEY_U,RETROK_u},{KEY_V,RETROK_v},{KEY_W,RETROK_w},{KEY_X,RETROK_x},{KEY_Y,RETROK_y},{KEY_Z,RETROK_z},
      {KEY_ESC,RETROK_ESCAPE},{KEY_ENTER,RETROK_RETURN},{KEY_SPACE,RETROK_SPACE},{KEY_BACKSPACE,RETROK_BACKSPACE},{KEY_TAB,RETROK_TAB},
      {KEY_MINUS,RETROK_MINUS},{KEY_EQUAL,RETROK_EQUALS},{KEY_LEFTBRACE,RETROK_LEFTBRACKET},{KEY_RIGHTBRACE,RETROK_RIGHTBRACKET},
      {KEY_BACKSLASH,RETROK_BACKSLASH},{KEY_SEMICOLON,RETROK_SEMICOLON},{KEY_APOSTROPHE,RETROK_QUOTE},{KEY_GRAVE,RETROK_BACKQUOTE},
      {KEY_COMMA,RETROK_COMMA},{KEY_DOT,RETROK_PERIOD},{KEY_SLASH,RETROK_SLASH},{KEY_RO,RETROK_BACKSLASH},{KEY_YEN,RETROK_BACKSLASH},
      {KEY_UP,RETROK_UP},{KEY_DOWN,RETROK_DOWN},{KEY_LEFT,RETROK_LEFT},{KEY_RIGHT,RETROK_RIGHT},
      {KEY_LEFTSHIFT,RETROK_LSHIFT},{KEY_RIGHTSHIFT,RETROK_RSHIFT},{KEY_LEFTCTRL,RETROK_LCTRL},{KEY_RIGHTCTRL,RETROK_RCTRL},
      {KEY_LEFTALT,RETROK_LALT},{KEY_RIGHTALT,RETROK_RALT},{KEY_CAPSLOCK,RETROK_CAPSLOCK},
      {KEY_INSERT,RETROK_INSERT},{KEY_DELETE,RETROK_DELETE},{KEY_HOME,RETROK_HOME},{KEY_END,RETROK_END},
      {KEY_PAGEUP,RETROK_PAGEUP},{KEY_PAGEDOWN,RETROK_PAGEDOWN},{KEY_F11,RETROK_F11},{KEY_F12,RETROK_F12},
      {KEY_LEFTMETA,RETROK_F12}, /* Pomera の menu/help キー: F12 キーがないため、コアのメニューの開閉に使う */
      {KEY_KP0,RETROK_KP0},{KEY_KP1,RETROK_KP1},{KEY_KP2,RETROK_KP2},{KEY_KP3,RETROK_KP3},{KEY_KP4,RETROK_KP4},
      {KEY_KP5,RETROK_KP5},{KEY_KP6,RETROK_KP6},{KEY_KP7,RETROK_KP7},{KEY_KP8,RETROK_KP8},{KEY_KP9,RETROK_KP9},
      {KEY_KPENTER,RETROK_KP_ENTER},{KEY_KPPLUS,RETROK_KP_PLUS},{KEY_KPMINUS,RETROK_KP_MINUS},
      {KEY_KPASTERISK,RETROK_KP_MULTIPLY},{KEY_KPSLASH,RETROK_KP_DIVIDE},{KEY_KPDOT,RETROK_KP_PERIOD},
      {KEY_MUHENKAN,RETROK_F13},{KEY_HENKAN,RETROK_F14},{KEY_KATAKANAHIRAGANA,RETROK_F15},
   };
   for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) if (t[i].k == c) return t[i].r;
   return 0;
}

static void kbd_open(void)
{
   DIR *d = opendir("/dev/input"); struct dirent *e;
   if (!d) return;
   while ((e = readdir(d))) {
      if (strncmp(e->d_name, "event", 5)) continue;
      char path[64], name[128] = ""; snprintf(path, sizeof path, "/dev/input/%s", e->d_name);
      int fd = open(path, O_RDONLY | O_NONBLOCK);
      if (fd < 0) continue;
      ioctl(fd, EVIOCGNAME(sizeof name), name);
      if (strstr(name, "keyd virtual keyboard")) {
         if (ioctl(fd, EVIOCGRAB, 1) == 0) { kbd_fd = fd; logf_("keyboard=%s (%s, grabbed)\n", path, name); break; }
      }
      close(fd);
   }
   closedir(d);
   if (kbd_fd < 0) logf_("keyboard: keyd virtual keyboard not found\n");
}

static double now_ms(void);
static void input_pump(void)
{
   struct input_event ev;
   while (kbd_fd >= 0 && read(kbd_fd, &ev, sizeof ev) == sizeof ev) {
      if (ev.type != EV_KEY) continue;
      unsigned r = linux_to_retrok(ev.code);
      if (r) key_state[r] = ev.value ? 1 : 0;
      if (ev.code == KEY_ESC) esc_down_at = ev.value ? (ev.value == 1 ? now_ms() : esc_down_at) : 0;
   }
   /* ESC を 2 秒押し続けたら終了する。パッドは SELECT と START を同時に 2 秒 */
   if (esc_down_at > 0 && now_ms() - esc_down_at > 2000) want_quit = 1;
   {
      static double both_at;
      uint16_t m = (1 << RETRO_DEVICE_ID_JOYPAD_SELECT) | (1 << RETRO_DEVICE_ID_JOYPAD_START);
      if ((pad_bits[0] & m) == m) { if (both_at == 0) both_at = now_ms(); else if (now_ms() - both_at > 2000) want_quit = 1; }
      else both_at = 0;
   }
}

static void pad_event(const SDL_Event *e)
{
   static SDL_GameController *gc[2];
   if (e->type == SDL_CONTROLLERDEVICEADDED) {
      for (int p = 0; p < 2; p++) if (!gc[p]) { gc[p] = SDL_GameControllerOpen(e->cdevice.which); logf_("pad%d=%s\n", p + 1, SDL_GameControllerName(gc[p])); break; }
      return;
   }
   for (int p = 0; p < 2; p++) {
      if (!gc[p]) continue;
      uint16_t b = 0;
      #define GB(btn, id) if (SDL_GameControllerGetButton(gc[p], btn)) b |= 1 << id
      GB(SDL_CONTROLLER_BUTTON_DPAD_UP, RETRO_DEVICE_ID_JOYPAD_UP); GB(SDL_CONTROLLER_BUTTON_DPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_DOWN);
      GB(SDL_CONTROLLER_BUTTON_DPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_LEFT); GB(SDL_CONTROLLER_BUTTON_DPAD_RIGHT, RETRO_DEVICE_ID_JOYPAD_RIGHT);
      /* 任天堂の並び（右が A）に合わせて、右側と下側のボタンを A・B に割り当てる */
      GB(SDL_CONTROLLER_BUTTON_B, RETRO_DEVICE_ID_JOYPAD_A); GB(SDL_CONTROLLER_BUTTON_A, RETRO_DEVICE_ID_JOYPAD_B);
      GB(SDL_CONTROLLER_BUTTON_Y, RETRO_DEVICE_ID_JOYPAD_X); GB(SDL_CONTROLLER_BUTTON_X, RETRO_DEVICE_ID_JOYPAD_Y);
      GB(SDL_CONTROLLER_BUTTON_START, RETRO_DEVICE_ID_JOYPAD_START); GB(SDL_CONTROLLER_BUTTON_BACK, RETRO_DEVICE_ID_JOYPAD_SELECT);
      GB(SDL_CONTROLLER_BUTTON_LEFTSHOULDER, RETRO_DEVICE_ID_JOYPAD_L); GB(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, RETRO_DEVICE_ID_JOYPAD_R);
      #undef GB
      int ax = SDL_GameControllerGetAxis(gc[p], SDL_CONTROLLER_AXIS_LEFTX), ay = SDL_GameControllerGetAxis(gc[p], SDL_CONTROLLER_AXIS_LEFTY);
      if (ax < -16000) b |= 1 << RETRO_DEVICE_ID_JOYPAD_LEFT; if (ax > 16000) b |= 1 << RETRO_DEVICE_ID_JOYPAD_RIGHT;
      if (ay < -16000) b |= 1 << RETRO_DEVICE_ID_JOYPAD_UP;   if (ay > 16000) b |= 1 << RETRO_DEVICE_ID_JOYPAD_DOWN;
      pad_bits[p] = b;
   }
}

/* マウス: 描画スレッドが SDL の相対移動量を累積し、コアの poll 時に 1 フレーム分をまとめて渡す */
static volatile int mouse_acc_x, mouse_acc_y, mouse_btn;
static int mouse_fx, mouse_fy; static long mouse_events;
static void mouse_event(const SDL_Event *e)
{
   if (e->type == SDL_MOUSEMOTION) { mouse_events++; __sync_fetch_and_add(&mouse_acc_x, e->motion.xrel); __sync_fetch_and_add(&mouse_acc_y, e->motion.yrel); }
   else if (e->type == SDL_MOUSEBUTTONDOWN || e->type == SDL_MOUSEBUTTONUP) {
      int bit = e->button.button == SDL_BUTTON_LEFT ? 1 : e->button.button == SDL_BUTTON_RIGHT ? 2 : 0;
      if (bit) { if (e->type == SDL_MOUSEBUTTONDOWN) __sync_fetch_and_or(&mouse_btn, bit); else __sync_fetch_and_and(&mouse_btn, ~bit); }
   }
}
static void poll_cb(void)
{
   mouse_fx = __sync_lock_test_and_set(&mouse_acc_x, 0);
   mouse_fy = __sync_lock_test_and_set(&mouse_acc_y, 0);
}
static int16_t input_cb(unsigned port, unsigned dev, unsigned idx, unsigned id)
{
   (void)idx;
   if (dev == RETRO_DEVICE_KEYBOARD) return id < RETROK_LAST ? key_state[id] : 0;
   if (dev == RETRO_DEVICE_MOUSE && port == 0) {
      switch (id) {
      case RETRO_DEVICE_ID_MOUSE_X: return (int16_t)mouse_fx;
      case RETRO_DEVICE_ID_MOUSE_Y: return (int16_t)mouse_fy;
      case RETRO_DEVICE_ID_MOUSE_LEFT: return (mouse_btn & 1) ? 1 : 0;
      case RETRO_DEVICE_ID_MOUSE_RIGHT: return (mouse_btn & 2) ? 1 : 0;
      default: return 0;
      }
   }
   if (dev == RETRO_DEVICE_JOYPAD && port < 2) {
      if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)pad_bits[port];
      return id < 16 ? (pad_bits[port] >> id) & 1 : 0;
   }
   return 0;
}

static void write_ppm(const char *path)
{
   if (!path || !last_fb) return;
   FILE *f = fopen(path, "wb"); if (!f) return;
   fprintf(f, "P6\n%u %u\n255\n", last_w, last_h);
   for (unsigned y = 0; y < last_h; y++) {
      const uint16_t *row = (const uint16_t *)((const uint8_t *)last_fb + y * last_pitch);
      for (unsigned x = 0; x < last_w; x++) {
         uint16_t p = row[x];
         unsigned char c[3] = { (p >> 11) << 3, ((p >> 5) & 63) << 2, (p & 31) << 3 };
         fwrite(c, 1, 3, f);
      }
   }
   fclose(f);
}

static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

static void (*g_run)(void);
static int (*core_save_disks)(void); /* 書き換えられた FD イメージを保存する（保存できない時は、コアが理由をログに出す） */
static double core_cpu_ms; /* コアスレッドの CPU 時間の合計 */
static long core_frames, late_frames; static double max_behind_ms, core_t0;
#define STATN 65536 /* 統計に使う直近のフレーム数（これを超えたら古い分から上書き） */
struct core_arg { long nframes; double frame_ms; double *tcore; };

static float (*core_vline_frac)(void); /* コアが走査線の位置を返す（無ければ 0） */
double midi_guest_now(void) { return guest_acc_ms + (core_vline_frac ? core_vline_frac() * (1000.0 / cur_fps) : 0); }
/* MIDI 送信時刻の基準（実時刻 - ゲスト時刻、マイクロ秒）。--sync-display では液晶のリフレッシュレートが
 * 目標値とわずかに異なるため、実時刻とゲスト時刻の差が少しずつ広がる（約 34〜58 分で opt_midi_latency=500ms の余裕を使い切る）。
 * そこでこの基準を、その時点の（実時刻 - ゲスト時刻）に MIDI_SLEW_FRAMES フレームの時定数でゆっくり追従させ、テンポを変えずにずれだけを吸収する。
 * ただし現在の差分（実時刻 - ゲスト時刻）と基準のずれが MIDI_SNAP_MS を超えた場合は、コアが一時停止していたとみなし
 * （例: 起動時のリフレッシュレート切り替えで約 1 秒止まる場合）、基準を現在の差分へ即時更新する。
 * ゆっくり追従させると、収束するまで送信遅延が長引くため。
 * コアスレッドが書き込み、MIDI スレッドが読み込むので、64 ビットでアトミックに読み書きする。 */
#define MIDI_SLEW_FRAMES 1000.0
#define MIDI_SNAP_MS 100.0
static int64_t midi_anchor_us;
double midi_t0(void) { return __atomic_load_n(&midi_anchor_us, __ATOMIC_RELAXED) / 1000.0; }

static void *core_thread(void *p)
{
   struct core_arg *a = p;
   pin_self(3);
   if (getenv("X68PROF")) {
      prof_pc = malloc(sizeof(uintptr_t) * PROF_MAX); prof_thread = pthread_self(); prof_on = 1;
      struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_sigaction = prof_sig; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigaction(SIGPROF, &sa, NULL);
      struct itimerval it = { { 0, 1000 }, { 0, 1000 } }; setitimer(ITIMER_PROF, &it, NULL);
   }
   core_t0 = now_ms();
   double anchor = core_t0;
   __atomic_store_n(&midi_anchor_us, (int64_t)(anchor * 1000.0), __ATOMIC_RELAXED);
   for (long i = 0; i < a->nframes && !core_done && !shutdown_req && guest_acc_ms < opt_seconds * 1000; i++) {
      double fd = 1000.0 / cur_fps; /* このフレームの実機相当時間 */
      if (opt_sync_display) {
         /* 液晶の VSync に同期して進める: キューに 3 枚たまっていたら、描画側が 1 枚出すまで待つ */
         while (q_w - q_r >= 3 && !core_done) usleep(500);
      } else if (opt_pace) {
         /* 実機と同じペースで進める: i フレーム目は t0 + i*frame_ms に始める。遅れていたら待たずに続ける */
         double target = core_t0 + guest_acc_ms, n = now_ms();
         if (n < target) {
            struct timespec ts; double ms = target - n;
            ts.tv_sec = (time_t)(ms / 1000); ts.tv_nsec = (long)((ms - ts.tv_sec * 1000) * 1e6);
            nanosleep(&ts, NULL);
         } else {
            double behind = n - target;
            if (behind > max_behind_ms) max_behind_ms = behind;
            if (behind > fd) late_frames++;
         }
      }
      double s = now_ms();
      if (opt_sync_display) {
         double d = (s - guest_acc_ms) - anchor;
         anchor += fabs(d) > MIDI_SNAP_MS ? d : d / MIDI_SLEW_FRAMES;
         __atomic_store_n(&midi_anchor_us, (int64_t)(anchor * 1000.0), __ATOMIC_RELAXED);
      }
      if (ft_cb) ft_cb(ft_ref);
      float vf0 = core_vline_frac ? core_vline_frac() : 0;
      g_run();
      if (trace_fp) fprintf(trace_fp, "F %ld %.2f %.2f %.3f %.3f\n", i, guest_acc_ms, s - core_t0, vf0, core_vline_frac ? core_vline_frac() : 0);
      double tc = now_ms() - s;
      a->tcore[i % STATN] = tc;
      guest_acc_ms += fd;
      { /* 5 秒ごとに処理負荷と遅延をログへ */
         static double rep_t, sum, mx; static long cnt, late0;
         if (rep_t == 0) rep_t = now_ms();
         sum += tc; if (tc > mx) mx = tc; cnt++;
         if (now_ms() - rep_t > 5000) {
            logf_("[core] fps=%.2f budget=%.1fms avg=%.1fms max=%.1fms late+%ld behind=%.0fms\n",
                  cur_fps, fd, sum / cnt, mx, late_frames - late0, (now_ms() - core_t0) - guest_acc_ms);
            if (opt_sync_display) logf_("[video] queue=%lu repeats=%ld drops=%ld\n", q_w - q_r, q_repeats, q_drops);
            if (opt_midi) { static long mb0; logf_("[midi] bytes/s=%.0f backlog=%lu overflow=%ld late=%ld late_max=%.0fms stuck_dropped=%ld skew=%.0fms\n", (midi_bytes - mb0) / 5.0, midi_w - midi_r, midi_ring_overflow, midi_late, midi_late_max, midi_stuck, (now_ms() - midi_t0()) - guest_acc_ms); midi_late_max = 0; mb0 = midi_bytes; }
            rep_t = now_ms(); sum = mx = 0; cnt = 0; late0 = late_frames;
         }
      }
      core_frames = i + 1;
   }
   core_cpu_ms = thread_cpu_ms();
   core_done = 1;
   if (prof_on) {
      struct itimerval it = { { 0, 0 }, { 0, 0 } }; setitimer(ITIMER_PROF, &it, NULL);
      FILE *f = fopen(getenv("X68PROF"), "w");
      if (f) {
         FILE *m = fopen("/proc/self/maps", "r"); char line[512];
         while (m && fgets(line, sizeof line, m)) if (strstr(line, "r-xp")) fprintf(f, "MAP %s", line);
         if (m) fclose(m);
         for (long i = 0; i < prof_n; i++) fprintf(f, "%lx\n", (unsigned long)prof_pc[i]);
         fclose(f);
      }
   }
   return NULL;
}

/* 書き換えられた FD イメージを保存する。もう終わる所なので、保存の途中で 2 度目のシグナル（Ctrl+C の連打など）を受けても止まらないようにする */
static void save_disks(void)
{
   signal(SIGTERM, SIG_IGN); signal(SIGINT, SIG_IGN); signal(SIGHUP, SIG_IGN);
   if (core_save_disks) core_save_disks();
   signal(SIGTERM, SIG_DFL); signal(SIGINT, SIG_DFL); signal(SIGHUP, SIG_DFL);
}

/* --sync-display: 液晶のリフレッシュレートを X68000 側（コアが通知する FPS）に合わせる。
 * VOP が作れるピクセルクロックは離散的なので、クロックは既定のままで垂直総ライン数（足りなければ水平総ドット数も）を変える */
#include <SDL2/SDL_syswm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

static int make_mode(const drmModeModeInfo *base, double hz, drmModeModeInfo *out)
{
   drmModeModeInfo m = *base;
   int vback = base->vtotal - base->vsync_start, vsw = base->vsync_end - base->vsync_start;
   int hback = base->htotal - base->hsync_start, hsw = base->hsync_end - base->hsync_start;
   int vmin = base->vdisplay + vback + 3, hmin = base->hdisplay + hback + 3;
   int vt = (int)(base->clock * 1000.0 / (base->htotal * hz) + 0.5), ht = base->htotal;
   if (vt < vmin) { vt = vmin; ht = (int)(base->clock * 1000.0 / (vt * hz) + 0.5); if (ht < hmin) return 0; }
   m.vtotal = vt; m.vsync_start = vt - vback; m.vsync_end = m.vsync_start + vsw;
   m.htotal = ht; m.hsync_start = ht - hback; m.hsync_end = m.hsync_start + hsw;
   m.vrefresh = (unsigned)(hz + 0.5); m.type = DRM_MODE_TYPE_USERDEF;
   snprintf(m.name, sizeof m.name, "%ux%u@%.2f", m.hdisplay, m.vdisplay, hz);
   *out = m; return 1;
}
static SDL_Window *win; static SDL_Renderer *ren;
/* SDL（GPU）での描画。VOP が使えない時と X11 で使う */
static int open_renderer(void)
{
   ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | (opt_vsync ? SDL_RENDERER_PRESENTVSYNC : 0));
   if (!ren) { logf_("renderer: %s\n", SDL_GetError()); return 0; }
   SDL_RendererInfo ri; SDL_GetRendererInfo(ren, &ri);
   const unsigned char *(*glGetString)(unsigned) = SDL_GL_GetProcAddress("glGetString");
   logf_("renderer=%s GL_RENDERER=%s vsync=%d\n", ri.name, glGetString ? (const char *)glGetString(0x1F01) : "?", opt_vsync);
   return 1;
}
/* VOP への直接出力を準備する。KMS で動いていて、VOP が受け付ける時だけ 1 */
static int open_vop(void)
{
   if (strcmp(opt_video, "auto")) return 0;
   SDL_SysWMinfo wi; SDL_VERSION(&wi.version);
   if (!SDL_GetWindowWMInfo(win, &wi) || wi.subsystem != SDL_SYSWM_KMSDRM || wi.info.kmsdrm.drm_fd < 0) return 0;
   return vop_open(wi.info.kmsdrm.drm_fd, opt_smooth);
}
static int sd_fd = -1; static uint32_t sd_crtc_id, sd_conn_id; static drmModeModeInfo sd_orig, sd_set; static int sd_orig_valid, sd_changed, sd_verify_in;
static void sync_display(double hz)
{
   static int fd = -1; static uint32_t crtc_id, conn_id; static drmModeModeInfo base; static int ready;
   if (!ready) {
      ready = 1;
      SDL_SysWMinfo wi; SDL_VERSION(&wi.version);
      if (!SDL_GetWindowWMInfo(win, &wi) || wi.subsystem != SDL_SYSWM_KMSDRM) { logf_("sync-display: not kmsdrm\n"); return; }
      fd = wi.info.kmsdrm.drm_fd;
      drmModeRes *res = drmModeGetResources(fd);
      for (int i = 0; res && i < res->count_connectors; i++) {
         drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);
         if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0 && c->encoder_id) {
            drmModeEncoder *e = drmModeGetEncoder(fd, c->encoder_id);
            if (e) { crtc_id = e->crtc_id; conn_id = c->connector_id; base = c->modes[0]; drmModeFreeEncoder(e); }
         }
         if (c) drmModeFreeConnector(c);
         if (crtc_id) break;
      }
      if (res) drmModeFreeResources(res);
      if (fd >= 0 && crtc_id) { /* 終了時に戻すため、起動時の表示モードを保存しておく */
         drmModeCrtc *c0 = drmModeGetCrtc(fd, crtc_id);
         if (c0) { sd_orig = c0->mode_valid ? c0->mode : base; sd_orig_valid = 1; drmModeFreeCrtc(c0); }
         sd_fd = fd; sd_crtc_id = crtc_id; sd_conn_id = conn_id;
      }
   }
   if (fd < 0 || !crtc_id) return;
   drmModeModeInfo m;
   if (!make_mode(&base, hz, &m)) { logf_("sync-display: %.2fHz のモードを生成できません\n", hz); return; }
   drmModeCrtc *crtc = drmModeGetCrtc(fd, crtc_id);
   if (!crtc) return;
   int r = drmModeSetCrtc(fd, crtc_id, crtc->buffer_id, 0, 0, &conn_id, 1, &m);
   logf_("sync-display: %s (v=%u h=%u) -> %d\n", m.name, m.vtotal, m.htotal, r);
   if (r == 0) { sd_changed = 1; sd_set = m; sd_verify_in = 5; }
   drmModeFreeCrtc(crtc);
}
/* 切り替えの 5 フレーム後に、CRTC のモードが設定したもののままかを確かめ、違えば設定し直す */
static void sync_display_verify(void)
{
   drmModeCrtc *crtc = drmModeGetCrtc(sd_fd, sd_crtc_id);
   if (!crtc) return;
   if (crtc->mode_valid && crtc->mode.clock == sd_set.clock && crtc->mode.htotal == sd_set.htotal && crtc->mode.vtotal == sd_set.vtotal)
      logf_("sync-display: check %s ok\n", sd_set.name);
   else {
      int r = drmModeSetCrtc(sd_fd, sd_crtc_id, crtc->buffer_id, 0, 0, &sd_conn_id, 1, &sd_set);
      logf_("sync-display: check found v=%u h=%u, reapply %s -> %d\n", crtc->mode.vtotal, crtc->mode.htotal, sd_set.name, r);
   }
   drmModeFreeCrtc(crtc);
}
/* 終了時に、表示モードを起動時の設定へ戻す（SDL の終了処理だけに任せない） */
static void sync_display_restore(void)
{
   if (!sd_changed || !sd_orig_valid || sd_fd < 0) return;
   drmModeCrtc *crtc = drmModeGetCrtc(sd_fd, sd_crtc_id);
   if (!crtc) return;
   int r = drmModeSetCrtc(sd_fd, sd_crtc_id, crtc->buffer_id, 0, 0, &sd_conn_id, 1, &sd_orig);
   logf_("sync-display: restore %s -> %d\n", sd_orig.name, r);
   drmModeFreeCrtc(crtc);
   sd_changed = 0;
}

static int run_threaded(long nframes, double fps, double *tcore, double *tpres)
{
   double applied_hz = 0;
   struct core_arg a = { nframes, 1000.0 / fps, tcore };
   pthread_t th; double t0 = now_ms(), pc0 = process_cpu_ms(), rc0 = thread_cpu_ms();
   drmModeModeInfo want; int want_mode = 0, vop_errs = 0, prev = -1; long vop_shown = 0, vop_skipped = 0, sdl_shown = 0;
   pthread_create(&th, NULL, core_thread, &a);
   pin_self(2);
   SDL_Texture *tex = NULL; int tw = 0, th_ = 0; long presented = 0;
   while (!core_done) {
      SDL_Event e;
      while (SDL_PollEvent(&e)) { if (e.type == SDL_QUIT) core_done = 1; if (e.type == SDL_CONTROLLERDEVICEADDED) pad_event(&e); mouse_event(&e); }
      { SDL_Event z; z.type = 0; pad_event(&z); }
      input_pump();
      if (want_quit) core_done = 1;
      /* SDL（KMSDRM）は最初の表示で元のモードを drmModeSetCrtc するので、SDL での切り替えはその後に行う */
      if (opt_sync_display && (vop_on || sdl_shown > 0) && fabs(cur_fps - applied_hz) > 0.005) {
         applied_hz = cur_fps;
         if (!vop_on) sync_display(applied_hz);
         else if (make_mode(&vop.base, applied_hz, &want)) want_mode = 1; /* 次の絵と同じ commit で切り替える */
         else logf_("sync-display: %.2fHz のモードを生成できません\n", applied_hz);
      }
      if (vop_on) {
         static int started;
         unsigned long n = q_w - q_r;
         if (n < (opt_sync_display && !started ? 2 : 1)) { /* 液晶に合わせる時は、2 枚たまってから出し始める */
            if (!opt_sync_display || !started) { SDL_Delay(1); continue; }
            q_repeats++; /* フレーム不足: 今の絵のまま次の垂直同期を待つ */
            double s0 = now_ms();
            if (vop_vblank()) SDL_Delay(1);
            tpres[presented++ % STATN] = now_ms() - s0;
            continue;
         }
         started = 1;
         int k = q_slot[q_r % QB], ret; double s0 = now_ms();
         if (k < 0) { /* 出せない大きさの絵は飛ばし、前の絵を残す */
            vop_skipped++; __sync_synchronize(); q_r++;
            if (vop_vblank()) SDL_Delay(16);
            continue;
         }
         ret = vop_show(k, qw_[k], qh_[k], want_mode ? &want : NULL);
         if (ret && want_mode && ret != -EACCES && ret != -EPERM && ret != -EIO) { /* このモードは受け付けられない: 今のモードのまま出す */
            logf_("sync-display: %s を設定できません: %s\n", want.name, strerror(-ret));
            want_mode = 0; ret = vop_show(k, qw_[k], qh_[k], NULL);
         }
         if (ret == -EACCES || ret == -EPERM) {
            /* 仮想端末が切り替わり、画面の権利が無い。絵を捨てながら待ち、戻ったら表示モードから出し直す */
            if (vop.shown) logf_("vop: 画面の制御権がないため待機します\n");
            vop.shown = 0; applied_hz = 0; vop_errs = 0;
            __sync_synchronize(); q_r++;
            SDL_Delay(16);
            continue;
         }
         __sync_synchronize(); q_r++; /* 失敗した絵も捨てる（同じ絵を繰り返し試さない） */
         if (ret == 0) {
            if (want_mode) logf_("sync-display: %s (v=%u h=%u) -> 0\n", want.name, want.vtotal, want.htotal);
            want_mode = 0; vop_shown++;
            ret = vop_wait(2000);
         }
         if (ret == 0 && verify && prev >= 0) { /* 1 つ前の絵の表示が、いま終わった */
            verify_n++;
            if (row_sum(qsrc[prev], qp_[prev], qw_[prev], qh_[prev]) != qsum[prev]) verify_bad++;
         }
         prev = ret == 0 ? k : -1;
         if (ret == 0) { vop_errs = 0; tpres[presented++ % STATN] = now_ms() - s0; continue; }
         logf_("vop: 表示に失敗しました: %s\n", strerror(-ret));
         if (++vop_errs < 3) { SDL_Delay(16); continue; }
         /* 続けて失敗した: SDL の描画へ切り替える。たまっている絵は VOP のメモリから読めるので、そのまま使う */
         logf_("vop: SDL2 での描画に切り替えます\n");
         vop_restore(); vop_on = 0; applied_hz = 0;
         if (!open_renderer()) core_done = 1;
         continue;
      }
      unsigned w = 0, h = 0; int got = 0;
      if (opt_sync_display) {
         static int started; static uint16_t *src; size_t sp = 0;
         unsigned long n = q_w - q_r;
         if (!started) { if (n < 2) { SDL_Delay(1); continue; } started = 1; } /* 2 枚たまってから出し始める */
         if (n > 0) { int k = q_slot[q_r % QB]; if (k < 0) q_r++; else { src = qsrc[k]; sp = qp_[k]; w = qw_[k]; h = qh_[k]; got = 1; } } /* -1 は、VOP から替わった時に残っていた分 */
         else q_repeats++; /* フレーム不足: 前フレームを再描画する */
         double s0 = now_ms();
         if (got) {
            if ((int)w != tw || (int)h != th_) { if (tex) SDL_DestroyTexture(tex); tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING, w, h); tw = w; th_ = h; }
            SDL_UpdateTexture(tex, NULL, src, (int)sp);
            __sync_synchronize(); q_r++;
         }
         int ow, oh; SDL_GetRendererOutputSize(ren, &ow, &oh);
         int dw = ow, dh = ow * 3 / 4; if (dh > oh) { dh = oh; dw = oh * 4 / 3; }
         SDL_Rect dst = { (ow - dw) / 2, (oh - dh) / 2, dw, dh };
         SDL_RenderClear(ren); if (tex) SDL_RenderCopy(ren, tex, NULL, &dst); SDL_RenderPresent(ren); /* VSync で液晶の更新を待つ */
         tpres[presented % STATN] = now_ms() - s0;
         presented++; sdl_shown++;
         if (sd_verify_in > 0 && --sd_verify_in == 0) sync_display_verify();
         continue;
      }
      pthread_mutex_lock(&fb_mx);
      if (pend_new) { uint16_t *t = fb_show; fb_show = fb_pend; fb_pend = t; w = pend_w; h = pend_h; pend_new = 0; got = 1; }
      pthread_mutex_unlock(&fb_mx);
      if (!got) { SDL_Delay(1); continue; }
      double s = now_ms();
      if ((int)w != tw || (int)h != th_) {
         if (tex) SDL_DestroyTexture(tex);
         tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING, w, h);
         tw = w; th_ = h;
      }
      SDL_UpdateTexture(tex, NULL, fb_show, (int)w * 2);
      int ow, oh; SDL_GetRendererOutputSize(ren, &ow, &oh);
      int dw = ow, dh = ow * 3 / 4; if (dh > oh) { dh = oh; dw = oh * 4 / 3; }
      SDL_Rect dst = { (ow - dw) / 2, (oh - dh) / 2, dw, dh };
      SDL_RenderClear(ren); SDL_RenderCopy(ren, tex, NULL, &dst); SDL_RenderPresent(ren);
      tpres[presented % STATN] = now_ms() - s;
      presented++;
   }
   pthread_join(th, NULL);
   save_disks();
   double pcpu = process_cpu_ms() - pc0, rcpu = thread_cpu_ms() - rc0;
   double wall = (now_ms() - t0) / 1e3; long done = core_frames;
   double guest = guest_acc_ms / 1000;
   long np = presented < STATN ? presented : STATN; if (np < 1) np = 1;
   if (done > STATN) done = STATN; if (done < 1) done = 1;
   qsort(tcore, done, sizeof(double), cmpd); qsort(tpres, np, sizeof(double), cmpd);
   double sc = 0, sp = 0; for (long i = 0; i < done; i++) sc += tcore[i]; for (long i = 0; i < np; i++) sp += tpres[i];
   printf("fps_end=%.2f cpu=%sMHz fskip=%s mode=threaded%s%s frames=%ld guest=%.2fs wall=%.2fs speed=%.1f%% presented=%ld (%.1f fps) dropped=%ld late_frames=%ld max_behind_ms=%.1f\n",
          cur_fps, opt_cpu, opt_fskip ? opt_fskip : "full", opt_pace ? "+pace" : "", opt_vsync ? "+vsync" : "", done, guest, wall, 100.0 * guest / wall,
          presented, presented / wall, frames_dropped, late_frames, max_behind_ms);
   printf("core_ms avg=%.2f p50=%.2f p90=%.2f p99=%.2f max=%.2f | present_ms avg=%.2f p50=%.2f p90=%.2f max=%.2f | budget_ms=%.2f\n",
          sc / done, tcore[done / 2], tcore[done * 9 / 10], tcore[done * 99 / 100], tcore[done - 1],
          sp / np, tpres[np / 2], tpres[np * 9 / 10], tpres[np - 1], 1000.0 / cur_fps);
   if (opt_sync_display) printf("queue rows_copied=%ld verify_bad=%ld repeats=%ld drops=%ld\n", q_rows_copied, q_verify_bad, q_repeats, q_drops);
   { long nf = core_frames > 0 ? core_frames : 1;
     printf("video=%s cpu_ms/frame process=%.2f core=%.2f (copy=%.2f) render=%.2f | repeats=%ld drops=%ld vop_shown=%ld missed=%ld skipped=%ld mouse=%ld\n",
            vop_on ? "vop" : "sdl", pcpu / nf, core_cpu_ms / nf, copy_n ? copy_ms_sum / copy_n : 0, rcpu / nf, q_repeats, q_drops, vop_shown, vop.missed, vop_skipped, mouse_events); }
   if (verify) printf("verify: %ld フレーム中、不一致 %ld\n", verify_n, verify_bad);
   write_ppm(opt_ppm);
   if (vop_on) vop_restore();
   sync_display_restore();
   SDL_Quit();
   return 0;
}

/* --pattern WxH@fps[:still|:switch|:odd]: コアの代わりに模様を流す。画面の出力だけを同じ道で測るための口。
 * 模様は先に作っておき、読む位置をずらして動かすので、作る側の負荷はほぼ無い */
static uint16_t *pat; static unsigned pat_w, pat_h; static int pat_still, pat_switch, pat_odd;
#define PAT_STRIDE (1024 + 64)
static void pattern_run(void)
{
   static unsigned n;
   if (pat_switch && n % 150 == 0) { /* 画面モードの切り替わり: 解像度とリフレッシュレートを交互に変える */
      int b = n / 150 & 1; pat_w = b ? 256 : 768; pat_h = b ? 240 : 512; cur_fps = b ? 61.46 : 55.46;
   }
   static unsigned m;
   if (pat_odd && ++m % 20 < 4) { /* 画面モードを変える途中の、出せない大きさの絵を 20 枚に 4 枚続けて混ぜる */
      static const unsigned odd[][2] = { { 768, 0 }, { 768, (unsigned)-40 }, { 0, 512 }, { 96, 74 }, { 768, 74 }, { 1000, 512 }, { 1024, 1023 }, { 1024, 2046 } };
      const unsigned *o = odd[(m / 20 + m) % 8]; video_cb(pat, o[0], o[1], PAT_STRIDE * 2); return;
   }
   video_cb(pat + (pat_still ? 0 : n++ % 64), pat_w, pat_h, PAT_STRIDE * 2);
}
static int pattern_open(const char *spec)
{
   double fps = 55.46; char tail[16] = "";
   if (sscanf(spec, "%ux%u@%lf:%15s", &pat_w, &pat_h, &fps, tail) < 2 || !pat_w || !pat_h || pat_w > 1024 || pat_h > 1024 || fps < 20) return 0;
   pat_still = !strcmp(tail, "still"); pat_switch = !strcmp(tail, "switch"); pat_odd = !strcmp(tail, "odd"); cur_fps = fps;
   pat = malloc(PAT_STRIDE * 1024 * 2);
   for (unsigned y = 0; y < 1024; y++) for (unsigned x = 0; x < PAT_STRIDE; x++) {
      uint16_t c;
      if (y < pat_h / 4) c = (x * 31 / pat_w & 31) << 11 | (y * 252 / pat_h & 63) << 5 | (x / 16 + y / 16) % 2 * 31; /* 階調と市松 */
      else if (y < pat_h / 2) c = (x / (1 + (y - pat_h / 4) / 16)) & 1 ? 0xffff : 0; /* 縦の細い線（幅 1, 2, 3... 画素） */
      else if (y < pat_h * 3 / 4) c = y & 1 ? 0xffff : 0; /* 1 行おきの横線 */
      else c = (x % 64 == 0 || y % 32 == 0) ? 0xffff : (uint16_t)(0x1f << (x / 64 % 3 * 5)); /* 色の面と枠 */
      pat[y * PAT_STRIDE + x] = c;
   }
   g_run = pattern_run;
   return 1;
}

#define SYM(n) do { *(void **)&n = dlsym(h, #n); if (!n) { fprintf(stderr, "dlsym %s\n", #n); return 1; } } while (0)

static void (*get_av_info)(struct retro_system_av_info *);
static int load_core(const char *core, const char *disk, struct retro_system_av_info *av)
{
   void *h = dlopen(core, RTLD_NOW);
   if (!h) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   void (*retro_set_environment)(retro_environment_t); void (*retro_set_video_refresh)(retro_video_refresh_t);
   void (*retro_set_audio_sample)(retro_audio_sample_t); void (*retro_set_audio_sample_batch)(retro_audio_sample_batch_t);
   void (*retro_set_input_poll)(retro_input_poll_t); void (*retro_set_input_state)(retro_input_state_t);
   void (*retro_init)(void); bool (*retro_load_game)(const struct retro_game_info *);
   void (*retro_get_system_av_info)(struct retro_system_av_info *); void (*retro_run)(void);
   SYM(retro_set_environment); SYM(retro_set_video_refresh); SYM(retro_set_audio_sample); SYM(retro_set_audio_sample_batch);
   SYM(retro_set_input_poll); SYM(retro_set_input_state); SYM(retro_init); SYM(retro_load_game);
   SYM(retro_get_system_av_info); SYM(retro_run);
   g_run = retro_run;
   if (getenv("X68TRACE")) trace_fp = fopen(getenv("X68TRACE"), "w");
   *(void **)&core_vline_frac = dlsym(h, "px68k_vline_frac");
   *(void **)&core_take_drawn = dlsym(h, "px68k_take_drawn_lines");
   *(void **)&core_save_disks = dlsym(h, "px68k_save_disks");
   logf_("vline_frac=%s\n", core_vline_frac ? "yes" : "no");

   { /* ファイル一覧の初期ディレクトリを、起動した FD イメージまたは .m3u のディレクトリにする（既定の / からたどる手間を省くため） */
      char rp[PATH_MAX];
      if (realpath(disk, rp)) { char *sl = strrchr(rp, '/'); if (sl) { sl[1] = '\0'; snprintf(opt_browse, sizeof opt_browse, "%s", rp); } }
   }
   retro_set_environment(env_cb);
   retro_init();
   install_quit_signals();
   retro_set_video_refresh(video_cb); retro_set_audio_sample(audio1_cb); retro_set_audio_sample_batch(audiob_cb);
   retro_set_input_poll(poll_cb); retro_set_input_state(input_cb);
   struct retro_game_info gi = { .path = disk };
   if (!retro_load_game(&gi)) { fprintf(stderr, "load_game failed\n"); return 1; }
   get_av_info = retro_get_system_av_info; get_av_info(av);
   return 0;
}

int main(int argc, char **argv)
{
   const char *core = NULL, *disk = NULL;
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--core")) core = argv[++i];
      else if (!strcmp(argv[i], "--disk")) disk = argv[++i];
      else if (!strcmp(argv[i], "--sys")) opt_sysdir = argv[++i];
      else if (!strcmp(argv[i], "--cpu")) snprintf(opt_cpu, sizeof opt_cpu, "%s", argv[++i]);
      else if (!strcmp(argv[i], "--ram")) opt_ram = argv[++i];
      else if (!strcmp(argv[i], "--seconds")) opt_seconds = atof(argv[++i]);
      else if (!strcmp(argv[i], "--ppm")) opt_ppm = argv[++i];
      else if (!strcmp(argv[i], "--headless")) opt_headless = 1;
      else if (!strcmp(argv[i], "--vsync")) opt_vsync = 1;
      else if (!strcmp(argv[i], "--threaded")) opt_threaded = 1;
      else if (!strcmp(argv[i], "--pace")) opt_pace = 1;
      else if (!strcmp(argv[i], "--hdd")) opt_hdd = argv[++i];
      else if (!strcmp(argv[i], "--play")) { opt_threaded = opt_pace = opt_pin = 1; opt_sync_display = 1; opt_vsync = 1; opt_copy_every = 1; opt_seconds = 0; }
      else if (!strcmp(argv[i], "--sync-display")) { opt_sync_display = 1; opt_vsync = 1; opt_copy_every = 1; }
      else if (!strcmp(argv[i], "--midi")) opt_midi = argv[++i];
      else if (!strcmp(argv[i], "--midi-type")) opt_midi_type = argv[++i];
      else if (!strcmp(argv[i], "--midi-latency")) opt_midi_latency = atof(argv[++i]);
      else if (!strcmp(argv[i], "--pin")) opt_pin = 1;
      else if (!strcmp(argv[i], "--audio")) opt_audio = argv[++i];
      else if (!strcmp(argv[i], "--video")) opt_video = argv[++i];
      else if (!strcmp(argv[i], "--scale")) opt_smooth = i + 1 < argc && !strcmp(argv[++i], "smooth");
      else if (!strcmp(argv[i], "--pattern")) opt_pattern = argv[++i];
      else if (!strcmp(argv[i], "--copy-every")) opt_copy_every = atoi(argv[++i]);
      else if (!strcmp(argv[i], "--frameskip")) opt_fskip = argv[++i];
   }
   if (!opt_pattern && (!core || !disk)) {
      fprintf(stderr,
         "使い方: px68k-pomera --core px68k_libretro.so --disk <FD イメージ|.m3u> --sys <keropi の親ディレクトリ> [オプション...]\n"
         "  --play              プレイ用オプション一式（スレッド分離・リフレッシュレート同期・CPU 固定・終了まで実行）\n"
         "  --cpu <MHz>         クロック（既定 10。スクリプト x68 の既定は 16）\n"
         "  --audio <ALSA>      音声出力先（例 plughw:UR22C,0）\n"
         "  --midi <ALSA>       MIDI 出力先（例 hw:1,0,2）  --midi-type <LA|GM|GS|XG>（既定 GS）\n"
         "  --midi-latency <ms> MIDI 送信のレイテンシ（既定 500）\n"
         "  --ram <1MB..12MB>   メモリ（既定 12MB）\n"
         "  --hdd <HDD イメージ> SASI HDD を接続する（起動は --disk の FD から。Human68k では C: になる）\n"
         "  --video <auto|sdl>  画面の出力（既定 auto: コンソールでは表示コントローラに直接出力。sdl: GPU で描画）\n"
         "  --scale <nearest|smooth> 拡大の方式（既定 nearest: ピクセルをそのまま拡大。smooth: 補間してなめらかに拡大）\n"
         "  計測用: --pattern <幅>x<高さ>@<fps>[:still|:switch|:odd]（--core なしでテストパターンを表示） ／ --headless --seconds <秒> --ppm <出力.ppm> ／ 環境変数 X68PROF・X68TRACE・X68FRAMEHASH\n"
         "  終了方法: ESC を 2 秒長押し／パッドの SELECT と START を 2 秒同時押し／X68000 ソフト側からの電源断\n");
      return 2;
   }

   log_start();
   /* TZ が無いと glibc は localtime() のたびに /etc/localtime を stat する。元のコアは RTC のレジスタを読むたびに
    * localtime() を呼んでいた（改変前は RCP のパネル表示で 1 フレームあたり約 290 回。今のコアは 1 秒間キャッシュする）。
    * TZ を設定しておけば読み直さない */
   if (!getenv("TZ")) setenv("TZ", ":/etc/localtime", 1);
   tzset();
   struct retro_system_av_info av; memset(&av, 0, sizeof av);
   if (opt_pattern) {
      if (!pattern_open(opt_pattern)) { logf_("--pattern の指定が正しくありません: %s\n", opt_pattern); return 2; }
      install_quit_signals();
      av.timing.fps = cur_fps;
   } else { int rc = load_core(core, disk, &av); if (rc) return rc; }
   double fps = av.timing.fps;
   verify = getenv("X68VERIFY") != NULL;

   SDL_Texture *tex = NULL;
   int tw = 0, th = 0;
   if (!opt_headless) {
      SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengles2");
      SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, opt_smooth ? "linear" : "nearest");
      if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) != 0) { fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()); return 1; }
      SDL_DisplayMode dm; SDL_GetDesktopDisplayMode(0, &dm);
      win = SDL_CreateWindow("px68k-bench", 0, 0, dm.w, dm.h, SDL_WINDOW_FULLSCREEN);
      if (!win) { fprintf(stderr, "window: %s\n", SDL_GetError()); return 1; }
      vop_on = open_vop();
      logf_("video=%s display=%dx%d@%d output=%s\n", SDL_GetCurrentVideoDriver(), dm.w, dm.h, dm.refresh_rate, vop_on ? "vop" : "sdl");
      if (!vop_on && !open_renderer()) return 1;
      SDL_ShowCursor(SDL_DISABLE);
      SDL_SetRelativeMouseMode(SDL_TRUE); /* マウスは相対移動量として X68000 側へ渡す */
      kbd_open();
   }

   if (opt_threaded) { fb_pend = calloc(1024 * 1024, 2); fb_show = calloc(1024 * 1024, 2); }
   g_run(); /* 1 回目は初期化だけ */
   if (!ft_cb && !opt_pattern) logf_("warn: frame time callback not set\n");
   if (get_av_info) { get_av_info(&av); fps = av.timing.fps; }
   if (cur_fps <= 0) cur_fps = fps;
   logf_("fps_after_init=%.3f\n", cur_fps);
   long nframes = opt_seconds > 0 ? (long)(opt_seconds * fps * 1.5) + 100 : 0x7fffffffL; /* 0 なら止めるまで */
   if (opt_seconds <= 0) opt_seconds = 1e12;
   double *tcore = calloc(STATN, sizeof(double)), *tpres = calloc(STATN, sizeof(double));
   pthread_t ath;
   if (opt_audio) { audio_rate = (unsigned)(av.timing.sample_rate + 0.5); ring_w = ring_r = 0; pthread_create(&ath, NULL, audio_thread, NULL); logf_("audio=%s rate=%u\n", opt_audio, audio_rate); }
   if (opt_threaded && !opt_headless) { int rc = run_threaded(nframes, fps, tcore, tpres); if (opt_audio) { audio_quit = 1; pthread_join(ath, NULL); printf("audio rate=%u starve=%ld xrun=%ld overflow=%ld\n", audio_rate, audio_starve, audio_xrun, ring_overflow); } if (opt_midi || midi_bytes) printf("midi bytes=%ld dropped_pad=%ld\n", midi_bytes, midi_dropped); if (log_dropped) printf("log dropped=%ld\n", log_dropped); return rc; }
   long done = 0; double t0 = now_ms(); int quit = 0;
   for (; done < nframes && !quit && !shutdown_req && guest_acc_ms < opt_seconds * 1000; done++) {
      double fd = 1000.0 / cur_fps;
      double a = now_ms();
      if (ft_cb) ft_cb(ft_ref); /* 1 フレーム分の時間を渡す（RetroArch の固定フレームステップと同じ） */
      g_run();
      double b = now_ms();
      if (opt_headless && opt_threaded && opt_sync_display) q_r = q_w; /* 画面なし: 描画側の代わりにキューを空ける（コピーを本番と同じく毎フレーム行う） */
      if (!opt_headless && vop_on) {
         SDL_Event e;
         while (SDL_PollEvent(&e)) if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE)) quit = 1;
         int ret = vop_wait(1000); /* 前の絵が切り替わるまで待つ（SDL の描画と同じ） */
         if (ret == 0 && fb_dirty && last_fb && vop_can_show(last_w, last_h)) {
            static int k; k = (k + 1) % VOP_NBUF;
            unsigned w = last_w, h = last_h;
            if (opt_smooth) copy_frame((uint16_t *)vop.map[k], vop.pitch, last_fb, last_pitch, w, h);
            else { sc_setup(w, h, vop.dw, vop.dh); sc_frame(vop.map[k], vop.pitch, last_fb, last_pitch, NULL); w = sc.dw; h = sc.dh; }
            ret = vop_show(k, w, h, NULL);
            if (ret == 0) { fb_dirty = 0; if (opt_vsync) ret = vop_wait(1000); }
         }
         if (ret) { logf_("vop: 表示に失敗したため SDL2 で描画します: %s\n", strerror(-ret)); vop_restore(); vop_on = 0; if (!open_renderer()) quit = 1; }
      } else if (!opt_headless) {
         SDL_Event e;
         while (SDL_PollEvent(&e)) if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE)) quit = 1;
         if (fb_dirty && last_fb) {
            if ((int)last_w != tw || (int)last_h != th) {
               if (tex) SDL_DestroyTexture(tex);
               tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING, last_w, last_h);
               tw = last_w; th = last_h;
            }
            SDL_UpdateTexture(tex, NULL, last_fb, (int)last_pitch);
            fb_dirty = 0;
         }
         int ow, oh; SDL_GetRendererOutputSize(ren, &ow, &oh);
         /* 4:3 に収める */
         int dw = ow, dh = ow * 3 / 4; if (dh > oh) { dh = oh; dw = oh * 4 / 3; }
         SDL_Rect dst = { (ow - dw) / 2, (oh - dh) / 2, dw, dh };
         SDL_RenderClear(ren);
         if (tex) SDL_RenderCopy(ren, tex, NULL, &dst);
         SDL_RenderPresent(ren);
      }
      double c = now_ms();
      tcore[done % STATN] = b - a; tpres[done % STATN] = c - b; guest_acc_ms += fd;
      { /* X68FRAMEHASH=ファイル: 各フレームを 8×4 ブロックに分けたハッシュ値を出力する（ちらつきの切り分け用） */
         static FILE *fh; static int init;
         if (!init) { init = 1; if (getenv("X68FRAMEHASH")) fh = fopen(getenv("X68FRAMEHASH"), "w"); }
         if (fh && last_fb) {
            fprintf(fh, "%ld %ux%u", done, last_w, last_h);
            for (int ty = 0; ty < 4; ty++) for (int tx = 0; tx < 8; tx++) {
               uint32_t hsh = 2166136261u;
               for (unsigned y = ty * last_h / 4; y < (ty + 1) * last_h / 4; y++) {
                  const uint16_t *row = (const uint16_t *)((const uint8_t *)last_fb + y * last_pitch);
                  for (unsigned x = tx * last_w / 8; x < (tx + 1) * last_w / 8; x++) hsh = (hsh ^ row[x]) * 16777619u;
               }
               fprintf(fh, " %08x", hsh);
            }
            fprintf(fh, "\n");
         }
      }
   }
   save_disks();
   double wall = (now_ms() - t0) / 1e3;
   double guest = guest_acc_ms / 1000;
   long allf = done; if (done > STATN) done = STATN; if (done < 1) done = 1;
   qsort(tcore, done, sizeof(double), cmpd); qsort(tpres, done, sizeof(double), cmpd);
   double sc = 0, sp = 0; for (long i = 0; i < done; i++) { sc += tcore[i]; sp += tpres[i]; }
   printf("fps_end=%.2f cpu=%sMHz fskip=%s ram=%s mode=%s frames=%ld guest_fps=%.3f guest=%.2fs wall=%.2fs speed=%.1f%% host_fps=%.1f\n",
          cur_fps, opt_cpu, opt_fskip ? opt_fskip : "full", opt_ram, opt_headless ? "headless" : (opt_vsync ? "screen+vsync" : "screen"),
          allf, fps, guest, wall, 100.0 * guest / wall, allf / wall);
   printf("core_ms avg=%.2f p50=%.2f p90=%.2f max=%.2f | present_ms avg=%.2f p50=%.2f p90=%.2f max=%.2f | budget_ms=%.2f | fb=%ux%u audio_frames=%ld\n",
          sc / done, tcore[done / 2], tcore[done * 9 / 10], tcore[done - 1],
          sp / done, tpres[done / 2], tpres[done * 9 / 10], tpres[done - 1], 1000.0 / cur_fps, last_w, last_h, audio_frames);
   if (opt_threaded && opt_sync_display) printf("queue rows_copied=%ld verify_bad=%ld\n", q_rows_copied, q_verify_bad);
   write_ppm(opt_ppm);
   if (vop_on) vop_restore();
   if (!opt_headless) SDL_Quit();
   return 0;
}
