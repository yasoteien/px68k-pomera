/*
 * px68k-pomera: Pomera DM250 で px68k-libretro（X68000 エミュレータのコア）を動かす起動用プログラム。
 *
 *  - 画面: SDL2（KMSDRM + GLES2 = Mali400）。液晶の周波数を X68000 の画面に合わせる（--sync-display）
 *  - 計算・描画・音・MIDI を別のスレッドに分け、CPU0（USB の割り込みが集中する）を避けて固定する
 *  - 音: ALSA へ直接（plughw）。MIDI: コアの MIDI ボード（CZ-6BM1）の出力を ALSA rawmidi へ、
 *    X68000 の中の時刻で並べ直して送る
 *  - 入力: keyd の仮想キーボードを独り占めにして読む。パッドは SDL の GameController
 *
 * 遊ぶ時は --play（下の使い方を参照）。測る時の機能（--headless、X68PROF など）も残してある。
 * 詳しい理由と実測は、リポジトリの pomera/README.md を参照。
 *
 * Copyright (C) 2026 yasoteien
 * This program is free software; you can redistribute it and/or modify it under the terms of the
 * GNU General Public License version 2 as published by the Free Software Foundation.
 */
#define _GNU_SOURCE
#include <sched.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <SDL2/SDL.h>
#include "libretro.h"
#include <pthread.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/time.h>
/* X68PROF=ファイル: 計算のスレッドの実行位置を 1ms ごとに記録する簡易の計測（perf の代わり） */
#define PROF_MAX 400000
static uintptr_t *prof_pc; static volatile long prof_n; static pthread_t prof_thread; static int prof_on;
static void prof_sig(int sig, siginfo_t *si, void *uc)
{
   (void)sig; (void)si;
   if (!pthread_equal(pthread_self(), prof_thread)) return;
   if (prof_n < PROF_MAX) prof_pc[prof_n++] = ((ucontext_t *)uc)->uc_mcontext.arm_pc;
}

static const char *opt_sysdir = ".";
static char opt_cpu[32] = "10";
static const char *opt_ram = "12MB";
static const char *opt_fskip = NULL; /* px68k_frameskip: "1/2 Frame" など */
static const char *opt_hdd = NULL;   /* --hdd: SASI の HDD0（コアの px68k_pomera_hdd0） */
static int opt_headless = 0, opt_vsync = 0;
static volatile int shutdown_req = 0; /* X68000 のソフトが電源を切った（RETRO_ENVIRONMENT_SHUTDOWN） */
static int opt_sync_display = 0; /* 液晶の周波数を X68000 の画面に合わせる */
static double opt_seconds = 60.0;
static int opt_pin = 0; /* --pin: 計算=CPU3、描画=CPU2、音=CPU1 に固定（CPU0 は USB の割り込み） */
static const char *opt_ppm = NULL; /* --ppm で最後の画面を書き出す */

static const void *last_fb; static unsigned last_w, last_h; static size_t last_pitch;
static int fb_dirty;
static long audio_frames;
static retro_frame_time_callback_t ft_cb; static retro_usec_t ft_ref;
/* コアが SET_SYSTEM_AV_INFO で知らせる今の 1 秒あたりのコマ数（画面モードで 61.46 / 55.46 と変わる） */
static volatile double cur_fps; static double guest_acc_ms;

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

static void core_log(enum retro_log_level lv, const char *fmt, ...)
{
   if (lv < RETRO_LOG_WARN) return;
   va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}

/* --midi DEV: コアの MIDI ボード（CZ-6BM1）の出力を ALSA rawmidi へ流す */
#include <alsa/asoundlib.h>
#include <pthread.h>
#include <unistd.h>
static const char *opt_midi = NULL;
static const char *opt_midi_type = "GS";
static snd_rawmidi_t *midi_out;
static int midi_state_len, midi_state_cnt; /* 今のメッセージの長さと、受け取った数 */
static long midi_bytes, midi_dropped;
static bool midi_in_enabled(void) { return false; }
static bool midi_out_enabled(void) { return opt_midi != NULL; }
static bool midi_read(uint8_t *b) { (void)b; return false; }
/* 計算のスレッドを止めないよう、MIDI のバイトはリングに溜め、別のスレッドが音源へ書く */
#define MIDI_RING 65536
/* 各バイトに「X68000 の中の時刻」を付け、MIDI のスレッドは 実時間 = 開始時刻 + 中の時刻 + 遅れ で送る。
 * エミュレータが一時的に遅れても、遅れが opt_midi_latency 以内ならテンポは一定に保たれる。 */
static uint8_t midi_ring[MIDI_RING];
static double midi_ts[MIDI_RING];
static volatile unsigned long midi_w, midi_r;
static long midi_ring_overflow, midi_late, midi_stuck;
static FILE *trace_fp; static double midi_late_max, midi_late_sum;
static double opt_midi_latency = 500.0; /* ms */
static double now_ms(void);
extern double midi_guest_now(void); /* 中の時刻（ms）と開始時刻を返す。core_thread の側で定義 */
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
      /* 待たずに書く。出口が詰まって 1 秒書けなければ捨てる（USB の MIDI 機器が固まっても全体を止めない） */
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
   if (!midi_out) {
      if (snd_rawmidi_open(NULL, &midi_out, opt_midi, SND_RAWMIDI_NONBLOCK) < 0) { fprintf(stderr, "midi open failed: %s\n", opt_midi); opt_midi = NULL; return false; }
      fprintf(stderr, "midi=%s type=%s\n", opt_midi, opt_midi_type);
      pthread_t t; pthread_create(&t, NULL, midi_thread, NULL); pthread_detach(t);
   }
   /* コアは短いメッセージを常に 3 バイトで送る。2 バイトの物（Cx・Dx）の 3 バイト目を捨てる */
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
static bool midi_flush(void) { return true; } /* 送るのは MIDI のスレッドに任せる */

static bool env_cb(unsigned cmd, void *data)
{
   switch (cmd) {
   case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
   case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
   case RETRO_ENVIRONMENT_GET_CONTENT_DIRECTORY:
      *(const char **)data = opt_sysdir; return true;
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
      else if (!strcmp(v->key, "px68k_adjust_frame_rates") && opt_sync_display) v->value = "disabled"; /* 丸めない本来の周波数（55.46・61.46）を使う */
      /* MIDI ボード（CZ-6BM1）の模倣は、MIDI の出口が無くても常に「有り」にする。px68k は読み出しの
       * バスエラーを CPU に伝えないので、ボード無しだと ZMUSIC などが「有り」と誤って判断し、
       * 送信の準備ができるのを永久に待って固まる（男弾・SION IV で確認）。出口が無ければ送った物は捨てる */
      else if (!strcmp(v->key, "px68k_midi_output")) v->value = "enabled";
      else if (!strcmp(v->key, "px68k_midi_output_type")) v->value = opt_midi_type;
      return v->value != NULL;
   }
   default: return false;
   }
}

/* --threaded: エミュレータは別スレッドで回し、コマはここへ写して描画側（main）が拾う */
#include <pthread.h>
static int opt_threaded = 0, opt_pace = 0, opt_copy_every = 1; static long vcount;
static pthread_mutex_t fb_mx = PTHREAD_MUTEX_INITIALIZER;
static uint16_t *fb_pend, *fb_show; static unsigned pend_w, pend_h; static int pend_new;
static long frames_dropped; /* 描画側が拾う前に上書きされたコマ */
/* --sync-display の時は待ち行列: 届いた絵を QN 枚までため、液晶の書き換えごとに 1 枚ずつ順に出す */
#define QN 4
static uint16_t *qbuf[QN]; static unsigned qw_[QN], qh_[QN];
static volatile unsigned long q_w, q_r; static long q_drops, q_repeats;

static void video_cb(const void *d, unsigned w, unsigned h, size_t pitch)
{
   if (!d) return;
   last_fb = d; last_w = w; last_h = h; last_pitch = pitch; fb_dirty = 1;
   if (opt_threaded) {
      if (vcount++ % opt_copy_every) return; /* N コマに 1 回だけ写す */
      if (opt_sync_display) {
         if (q_w - q_r >= QN) { q_drops++; return; } /* 行列が満杯（描画が遅れている）: 捨てる */
         int k = q_w % QN;
         if (!qbuf[k]) qbuf[k] = malloc(1024 * 1024 * 2);
         for (unsigned y = 0; y < h; y++) memcpy(qbuf[k] + y * w, (const uint8_t *)d + y * pitch, w * 2);
         qw_[k] = w; qh_[k] = h; __sync_synchronize(); q_w++;
         return;
      }
      pthread_mutex_lock(&fb_mx);
      if (pend_new) { frames_dropped++; pthread_mutex_unlock(&fb_mx); return; } /* 描画側がまだ拾っていなければ写さない */
      for (unsigned y = 0; y < h; y++) memcpy(fb_pend + y * w, (const uint8_t *)d + y * pitch, w * 2);
      pend_w = w; pend_h = h;
      pend_new = 1;
      pthread_mutex_unlock(&fb_mx);
   }
}
/* --audio DEV: エミュレータの音をリングバッファへ溜め、別スレッドで ALSA へ書く */
#include <alsa/asoundlib.h>
static const char *opt_audio = NULL;
#define RING_FRAMES 65536 /* 2ch の 1 コマ単位。約 1.4 秒（48kHz） */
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
   if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0) fprintf(stderr, "rt prio %d: not allowed\n", prio);
}

static void pin_self(int cpu)
{
   if (opt_pin && (cpu == 1 || cpu == 3)) rt_self(cpu == 1 ? 40 : 30); /* 音 40・計算 30。描画は普通のまま */
   if (!opt_pin) return;
   cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
   pthread_setaffinity_np(pthread_self(), sizeof set, &set);
}

static void *audio_thread(void *p)
{
   (void)p; pin_self(1);
   snd_pcm_t *pcm;
   if (snd_pcm_open(&pcm, opt_audio, SND_PCM_STREAM_PLAYBACK, 0) < 0) { fprintf(stderr, "audio open failed: %s\n", opt_audio); return NULL; }
   /* ALSA 側の溜めは 120ms を目安にする */
   if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, audio_rate, 1, 120000) < 0) { fprintf(stderr, "audio params failed\n"); return NULL; }
   enum { PER = 512, START = 4096, HIGH = 8192 }; /* 鳴らし始めは約 93ms、溜まりすぎの目安は約 186ms */
   int16_t buf[(PER * 2) * 2];
   while (!audio_quit && ring_w - ring_r < START) usleep(1000);
   double last_rep = now_ms(); long dropped = 0, inserted = 0, prev_starve = 0;
   while (!audio_quit && !core_done) { /* エミュレータが止まった後の空振りは数えない */
      unsigned long avail = ring_w - ring_r;
      if (avail < PER) {
         /* 足りない: ALSA 側にまだ 1 周期以上残っていれば、無音を差し込まずに待つ */
         snd_pcm_sframes_t delay = 0;
         if (snd_pcm_delay(pcm, &delay) == 0 && delay > PER) { usleep(2000); continue; }
         /* 本当に尽きる直前だけ、最後の音を保ったまま埋める（0 に落とすより音が割れにくい） */
         audio_starve++;
         int16_t l = 0, r = 0;
         for (size_t i = 0; i < PER; i++) {
            if (i < avail) { unsigned long k = (ring_r + i) % RING_FRAMES; l = ring[k * 2]; r = ring[k * 2 + 1]; }
            buf[i * 2] = l; buf[i * 2 + 1] = r;
         }
         __sync_synchronize(); ring_r += avail; inserted += PER - avail;
         snd_pcm_sframes_t w = snd_pcm_writei(pcm, buf, PER);
         if (w < 0) { audio_xrun++; snd_pcm_recover(pcm, (int)w, 1); }
         continue;
      }
      /* 溜まりすぎ（コアが 1 秒に 20 サンプル強多めに出す分）: 1 周期あたり 1 フレームだけ読み飛ばす */
      /* 溜まりすぎ: 目安を超えた量に応じて、1 周期で最大 1 周期分まで読み飛ばす（間引いて縮める） */
      size_t take = PER;
      if (avail > HIGH) {
         size_t extra = (avail - HIGH) / 8; if (extra < 1) extra = 1; if (extra > PER) extra = PER;
         if (avail >= PER + extra) { take = PER + extra; dropped += extra; }
      }
      for (size_t o = 0; o < PER; o++) { /* take 個から PER 個へ等間隔に拾う */
         unsigned long k = (ring_r + (unsigned long)o * take / PER) % RING_FRAMES;
         buf[o * 2] = ring[k * 2]; buf[o * 2 + 1] = ring[k * 2 + 1];
      }
      __sync_synchronize();
      ring_r += take;
      snd_pcm_sframes_t w = snd_pcm_writei(pcm, buf, PER);
      if (w < 0) { audio_xrun++; snd_pcm_recover(pcm, (int)w, 1); }
      if (now_ms() - last_rep > 5000) {
         fprintf(stderr, "[audio] ring=%lu starve+%ld (total %ld) inserted=%ld dropped=%ld xrun=%ld overflow=%ld\n",
                 ring_w - ring_r, audio_starve - prev_starve, audio_starve, inserted, dropped, audio_xrun, ring_overflow);
         prev_starve = audio_starve; last_rep = now_ms();
      }
   }
   snd_pcm_drop(pcm); snd_pcm_close(pcm);
   return NULL;
}

static void audio1_cb(int16_t l, int16_t r) { audio_frames++; if (opt_audio) { int16_t s[2] = { l, r }; ring_push(s, 1); } }
static size_t audiob_cb(const int16_t *d, size_t n) { audio_frames += n; if (opt_audio) ring_push(d, n); return n; }
/* ---- 入力 ----
 * キーボード: keyd の仮想キーボード（evdev）を直接読み、EVIOCGRAB で独り占めにする
 *   （SDL 経由だと押したキーがログインの画面 agetty にも流れるため）。
 * パッド: SDL の GameController。十字・左スティック・A/B/X/Y・START・BACK。 */
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <linux/input.h>
static volatile unsigned char key_state[RETROK_LAST];
static volatile uint16_t pad_bits[2];
static int kbd_fd = -1;
static volatile int want_quit;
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
         if (ioctl(fd, EVIOCGRAB, 1) == 0) { kbd_fd = fd; fprintf(stderr, "keyboard=%s (%s, grabbed)\n", path, name); break; }
      }
      close(fd);
   }
   closedir(d);
   if (kbd_fd < 0) fprintf(stderr, "keyboard: keyd virtual keyboard not found\n");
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
   /* ESC を 2 秒押し続けたら終わる。パッドは SELECT と START を同時に 2 秒 */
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
      for (int p = 0; p < 2; p++) if (!gc[p]) { gc[p] = SDL_GameControllerOpen(e->cdevice.which); fprintf(stderr, "pad%d=%s\n", p + 1, SDL_GameControllerName(gc[p])); break; }
      return;
   }
   for (int p = 0; p < 2; p++) {
      if (!gc[p]) continue;
      uint16_t b = 0;
      #define GB(btn, id) if (SDL_GameControllerGetButton(gc[p], btn)) b |= 1 << id
      GB(SDL_CONTROLLER_BUTTON_DPAD_UP, RETRO_DEVICE_ID_JOYPAD_UP); GB(SDL_CONTROLLER_BUTTON_DPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_DOWN);
      GB(SDL_CONTROLLER_BUTTON_DPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_LEFT); GB(SDL_CONTROLLER_BUTTON_DPAD_RIGHT, RETRO_DEVICE_ID_JOYPAD_RIGHT);
      /* 任天堂の並び（右が A）に合わせて、右下 2 つを A・B にする */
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

/* マウス: 描画のスレッドが SDL の相対移動を足し込み、コアが入力を読む時（poll）に 1 コマ分をまとめて渡す */
static volatile int mouse_acc_x, mouse_acc_y, mouse_btn;
static int mouse_fx, mouse_fy;
static void mouse_event(const SDL_Event *e)
{
   if (e->type == SDL_MOUSEMOTION) { __sync_fetch_and_add(&mouse_acc_x, e->motion.xrel); __sync_fetch_and_add(&mouse_acc_y, e->motion.yrel); }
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
static long core_frames, late_frames; static double max_behind_ms, core_t0;
#define STATN 65536 /* 統計に使う最近のコマの数（これを超えたら古い分から上書き） */
struct core_arg { long nframes; double frame_ms; double *tcore; };

static float (*core_vline_frac)(void); /* コアが走査線の位置を返す（無ければ 0） */
double midi_guest_now(void) { return guest_acc_ms + (core_vline_frac ? core_vline_frac() * (1000.0 / cur_fps) : 0); }
double midi_t0(void) { return core_t0; }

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
   for (long i = 0; i < a->nframes && !core_done && !shutdown_req && guest_acc_ms < opt_seconds * 1000; i++) {
      double fd = 1000.0 / cur_fps; /* このコマの実機での長さ */
      if (opt_sync_display) {
         /* 液晶の書き換えに合わせて歩む: 行列に 3 枚たまっていたら、描画側が 1 枚出すまで待つ */
         while (q_w - q_r >= 3 && !core_done) usleep(500);
      } else if (opt_pace) {
         /* 実機と同じ歩み: i コマ目は t0 + i*frame_ms に始める。遅れていたら待たずに続ける */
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
      if (ft_cb) ft_cb(ft_ref);
      float vf0 = core_vline_frac ? core_vline_frac() : 0;
      g_run();
      if (trace_fp) fprintf(trace_fp, "F %ld %.2f %.2f %.3f %.3f\n", i, guest_acc_ms, s - core_t0, vf0, core_vline_frac ? core_vline_frac() : 0);
      double tc = now_ms() - s;
      a->tcore[i % STATN] = tc;
      guest_acc_ms += fd;
      { /* 5 秒ごとに計算の重さと遅れをログへ */
         static double rep_t, sum, mx; static long cnt, late0;
         if (rep_t == 0) rep_t = now_ms();
         sum += tc; if (tc > mx) mx = tc; cnt++;
         if (now_ms() - rep_t > 5000) {
            fprintf(stderr, "[core] fps=%.2f budget=%.1fms avg=%.1fms max=%.1fms late+%ld behind=%.0fms\n",
                    cur_fps, fd, sum / cnt, mx, late_frames - late0, (now_ms() - core_t0) - guest_acc_ms);
            if (opt_sync_display) fprintf(stderr, "[video] queue=%lu repeats=%ld drops=%ld\n", q_w - q_r, q_repeats, q_drops);
            if (opt_midi) { static long mb0; fprintf(stderr, "[midi] bytes/s=%.0f backlog=%lu overflow=%ld late=%ld late_max=%.0fms stuck_dropped=%ld\n", (midi_bytes - mb0) / 5.0, midi_w - midi_r, midi_ring_overflow, midi_late, midi_late_max, midi_stuck); midi_late_max = 0; mb0 = midi_bytes; }
            rep_t = now_ms(); sum = mx = 0; cnt = 0; late0 = late_frames;
         }
      }
      core_frames = i + 1;
   }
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

/* --sync-display: 液晶の表示の周波数を X68000 の画面（コアが知らせる 1 秒のコマ数）に合わせる。
 * VOP が作れる画素のクロックは飛び飛びなので、クロックは本来のままで縦（足りなければ横も）の総数を変える */
#include <SDL2/SDL_syswm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <math.h>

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
static void sync_display(SDL_Renderer *ren, double hz)
{
   static int fd = -1; static uint32_t crtc_id, conn_id; static drmModeModeInfo base; static int ready;
   if (!ready) {
      ready = 1;
      SDL_SysWMinfo wi; SDL_VERSION(&wi.version);
      if (!SDL_GetWindowWMInfo(SDL_RenderGetWindow(ren), &wi) || wi.subsystem != SDL_SYSWM_KMSDRM) { fprintf(stderr, "sync-display: not kmsdrm\n"); return; }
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
   }
   if (fd < 0 || !crtc_id) return;
   drmModeModeInfo m;
   if (!make_mode(&base, hz, &m)) { fprintf(stderr, "sync-display: %.2fHz は作れない\n", hz); return; }
   drmModeCrtc *crtc = drmModeGetCrtc(fd, crtc_id);
   if (!crtc) return;
   int r = drmModeSetCrtc(fd, crtc_id, crtc->buffer_id, 0, 0, &conn_id, 1, &m);
   fprintf(stderr, "sync-display: %s (v=%u h=%u) -> %d\n", m.name, m.vtotal, m.htotal, r);
   drmModeFreeCrtc(crtc);
}

static int run_threaded(long nframes, double fps, SDL_Renderer *ren, double *tcore, double *tpres)
{
   double applied_hz = 0;
   fb_pend = calloc(1024 * 1024, 2); fb_show = calloc(1024 * 1024, 2);
   struct core_arg a = { nframes, 1000.0 / fps, tcore };
   pthread_t th; double t0 = now_ms();
   pthread_create(&th, NULL, core_thread, &a);
   pin_self(2);
   SDL_Texture *tex = NULL; int tw = 0, th_ = 0; long presented = 0;
   while (!core_done) {
      SDL_Event e;
      while (SDL_PollEvent(&e)) { if (e.type == SDL_QUIT) core_done = 1; if (e.type == SDL_CONTROLLERDEVICEADDED) pad_event(&e); mouse_event(&e); }
      { SDL_Event z; z.type = 0; pad_event(&z); }
      input_pump();
      if (want_quit) core_done = 1;
      if (opt_sync_display && fabs(cur_fps - applied_hz) > 0.005) { applied_hz = cur_fps; sync_display(ren, applied_hz); }
      unsigned w = 0, h = 0; int got = 0;
      if (opt_sync_display) {
         static int started; static uint16_t *src;
         unsigned long n = q_w - q_r;
         if (!started) { if (n < 2) { SDL_Delay(1); continue; } started = 1; } /* 2 枚たまってから出し始める */
         if (n > 0) { int k = q_r % QN; src = qbuf[k]; w = qw_[k]; h = qh_[k]; got = 1; }
         else q_repeats++; /* 絵が足りない: 前の絵をもう一度出す */
         double s0 = now_ms();
         if (got) {
            if ((int)w != tw || (int)h != th_) { if (tex) SDL_DestroyTexture(tex); tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING, w, h); tw = w; th_ = h; }
            SDL_UpdateTexture(tex, NULL, src, (int)w * 2);
            __sync_synchronize(); q_r++;
         }
         int ow, oh; SDL_GetRendererOutputSize(ren, &ow, &oh);
         int dw = ow, dh = ow * 3 / 4; if (dh > oh) { dh = oh; dw = oh * 4 / 3; }
         SDL_Rect dst = { (ow - dw) / 2, (oh - dh) / 2, dw, dh };
         SDL_RenderClear(ren); if (tex) SDL_RenderCopy(ren, tex, NULL, &dst); SDL_RenderPresent(ren); /* vsync で液晶の書き換えを待つ */
         tpres[presented % STATN] = now_ms() - s0;
         presented++;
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
   write_ppm(opt_ppm);
   SDL_Quit();
   return 0;
}

#define SYM(n) do { *(void **)&n = dlsym(h, #n); if (!n) { fprintf(stderr, "dlsym %s\n", #n); return 1; } } while (0)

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
      else if (!strcmp(argv[i], "--copy-every")) opt_copy_every = atoi(argv[++i]);
      else if (!strcmp(argv[i], "--frameskip")) opt_fskip = argv[++i];
   }
   if (!core || !disk) {
      fprintf(stderr,
         "使い方: px68k-pomera --core px68k_libretro.so --disk <FD イメージ|.m3u> --sys <keropi の親> [指定...]\n"
         "  --play              遊ぶ時の指定一式（別スレッド・液晶の周波数合わせ・CPU 固定・止めるまで動く）\n"
         "  --cpu <MHz>         クロック（既定 10。台本 x68 の既定は 16）\n"
         "  --audio <ALSA>      音の出口（例 plughw:UR22C,0）\n"
         "  --midi <ALSA>       MIDI の出口（例 hw:1,0,2）  --midi-type <LA|GM|GS|XG>（既定 GS）\n"
         "  --midi-latency <ms> MIDI を送るまでの遅れ（既定 500）\n"
         "  --ram <1MB..12MB>   メモリ（既定 12MB）\n"
         "  --hdd <HDD イメージ> SASI の HDD をつなぐ（起動は --disk の FD から。Human68k では C: になる）\n"
         "  測る時: --headless --seconds <秒> --ppm <最後の画面> ／ 環境変数 X68PROF・X68TRACE・X68FRAMEHASH\n"
         "  終わり方: ESC を 2 秒押し続ける・パッドの SELECT と START を同時に 2 秒・X68000 のソフトが電源を切る\n");
      return 2;
   }

   /* コアは RTC のレジスタを読むたびに localtime() を呼ぶ。TZ が無いと glibc は毎回 /etc/localtime を stat する
    * （RCP のパネル表示で 1 コマに約 290 回）。TZ を決めておけば読み直さない */
   if (!getenv("TZ")) setenv("TZ", ":/etc/localtime", 1);
   tzset();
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
   fprintf(stderr, "vline_frac=%s\n", core_vline_frac ? "yes" : "no");

   retro_set_environment(env_cb);
   retro_init();
   retro_set_video_refresh(video_cb); retro_set_audio_sample(audio1_cb); retro_set_audio_sample_batch(audiob_cb);
   retro_set_input_poll(poll_cb); retro_set_input_state(input_cb);
   struct retro_game_info gi = { .path = disk };
   if (!retro_load_game(&gi)) { fprintf(stderr, "load_game failed\n"); return 1; }
   struct retro_system_av_info av; retro_get_system_av_info(&av);
   double fps = av.timing.fps;

   SDL_Window *win = NULL; SDL_Renderer *ren = NULL; SDL_Texture *tex = NULL;
   int tw = 0, th = 0;
   if (!opt_headless) {
      SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengles2");
      if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) != 0) { fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()); return 1; }
      SDL_DisplayMode dm; SDL_GetDesktopDisplayMode(0, &dm);
      win = SDL_CreateWindow("px68k-bench", 0, 0, dm.w, dm.h, SDL_WINDOW_FULLSCREEN);
      ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | (opt_vsync ? SDL_RENDERER_PRESENTVSYNC : 0));
      if (!ren) { fprintf(stderr, "renderer: %s\n", SDL_GetError()); return 1; }
      SDL_RendererInfo ri; SDL_GetRendererInfo(ren, &ri);
      const unsigned char *(*glGetString)(unsigned) = SDL_GL_GetProcAddress("glGetString");
      fprintf(stderr, "video=%s display=%dx%d@%d renderer=%s GL_RENDERER=%s vsync=%d\n", SDL_GetCurrentVideoDriver(), dm.w, dm.h, dm.refresh_rate,
              ri.name, glGetString ? (const char *)glGetString(0x1F01) : "?", opt_vsync);
      SDL_ShowCursor(SDL_DISABLE);
      SDL_SetRelativeMouseMode(SDL_TRUE); /* マウスは動いた量で X68000 のマウスへ渡す */
      kbd_open();
   }

   retro_run(); /* 1 回目は初期化だけ */
   if (!ft_cb) fprintf(stderr, "warn: frame time callback not set\n");
   retro_get_system_av_info(&av); fps = av.timing.fps;
   if (cur_fps <= 0) cur_fps = fps;
   fprintf(stderr, "fps_after_init=%.3f\n", cur_fps);
   long nframes = opt_seconds > 0 ? (long)(opt_seconds * fps * 1.5) + 100 : 0x7fffffffL; /* 0 なら止めるまで */
   if (opt_seconds <= 0) opt_seconds = 1e12;
   double *tcore = calloc(STATN, sizeof(double)), *tpres = calloc(STATN, sizeof(double));
   pthread_t ath;
   if (opt_audio) { audio_rate = (unsigned)(av.timing.sample_rate + 0.5); ring_w = ring_r = 0; pthread_create(&ath, NULL, audio_thread, NULL); fprintf(stderr, "audio=%s rate=%u\n", opt_audio, audio_rate); }
   if (opt_threaded && !opt_headless) { int rc = run_threaded(nframes, fps, ren, tcore, tpres); if (opt_audio) { audio_quit = 1; pthread_join(ath, NULL); printf("audio rate=%u starve=%ld xrun=%ld overflow=%ld\n", audio_rate, audio_starve, audio_xrun, ring_overflow); } if (opt_midi || midi_bytes) printf("midi bytes=%ld dropped_pad=%ld\n", midi_bytes, midi_dropped); return rc; }
   long done = 0; double t0 = now_ms(); int quit = 0;
   for (; done < nframes && !quit && !shutdown_req && guest_acc_ms < opt_seconds * 1000; done++) {
      double fd = 1000.0 / cur_fps;
      double a = now_ms();
      if (ft_cb) ft_cb(ft_ref); /* 1 コマ分の時間を渡す（RetroArch の固定の歩みと同じ） */
      retro_run();
      double b = now_ms();
      if (!opt_headless) {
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
      { /* X68FRAMEHASH=ファイル: 各コマの絵を 8×4 の区画に分けた要約を書く（ちらつきの切り分け用） */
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
   write_ppm(opt_ppm);
   if (!opt_headless) SDL_Quit();
   return 0;
}
