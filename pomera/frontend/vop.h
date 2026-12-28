/*
 * vop.h: Rockchip の表示コントローラ VOP の plane-0 に RGB565 のフレームを直接出力する（GPU を使わない）。
 * 拡大は、CPU で済ませた物を等倍で出す（既定）か、VOP の補間に任せる（smooth）。
 *
 * DRM のファイルディスクリプタは SDL（KMSDRM）が開いた物を借りる。絵のメモリは VOP が直接読む連続メモリで、
 * CPU のキャッシュが効かない。書き込みは速いが、読み返しは遅い。
 *
 * Copyright (C) 2026 yasoteien. GPL-2.0（リポジトリの COPYING）。
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef POMERA_VOP_H
#define POMERA_VOP_H
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#ifndef VOP_LOG
#define VOP_LOG(...) fprintf(stderr, __VA_ARGS__)
#endif
#define VOP_NBUF 6      /* 待ち行列 4 枚 + 切り替え待ち 1 枚 + 表示中 1 枚 */
#define VOP_SIZE 1024   /* コアの画面の最大（1024×1024）。smooth ではこの大きさで確保し、使う範囲だけを拡大する */

static struct {
   int fd, pipe, pending, shown, smooth;
   unsigned dw, dh; /* 画面に出す大きさ（4:3） */
   uint32_t crtc, conn, plane, blob;
   uint32_t handle[VOP_NBUF], fb[VOP_NBUF], pitch; uint64_t size;
   uint8_t *map[VOP_NBUF];
   uint32_t p_fb, p_crtc, p_src[4], p_dst[4], c_mode, c_active, n_crtc; /* 属性の番号 */
   drmModeModeInfo base; drmModeCrtc *old;
   unsigned seq, want_seq; long flips, missed, fail_after; /* missed: 液晶の更新を 1 回以上飛ばした数（表示モードの切り替えを除く） */
} vop = { .fd = -1, .fail_after = -1 };

static uint32_t vop_prop(uint32_t obj, uint32_t type, const char *name, uint64_t *val)
{
   uint32_t id = 0;
   drmModeObjectProperties *ps = drmModeObjectGetProperties(vop.fd, obj, type);
   for (uint32_t i = 0; ps && i < ps->count_props && !id; i++) {
      drmModePropertyRes *p = drmModeGetProperty(vop.fd, ps->props[i]);
      if (p && !strcmp(p->name, name)) { id = p->prop_id; if (val) *val = ps->prop_values[i]; }
      if (p) drmModeFreeProperty(p);
   }
   if (ps) drmModeFreeObjectProperties(ps);
   return id;
}

/* VOP の拡大は 8 倍まで。それより小さい絵（画面モードを変える途中に一瞬出る）は出せない */
static int vop_can_show(unsigned w, unsigned h)
{
   if (!vop.smooth) return w && h && w <= VOP_SIZE && h <= VOP_SIZE; /* CPU で拡大するので、下限は無い */
   return w * 8 >= vop.dw && h * 8 >= vop.dh && w <= VOP_SIZE && h <= VOP_SIZE;
}

/* i 枚目の w×h の範囲を、画面の中央に 4:3 で出す。mode を渡すと、同じ commit で表示モードも切り替える */
/* 完了の知らせには &vop.pending を付ける。SDL も同じ fd の知らせを読み、付いている番地に 0 を書くため、NULL だと
 * SDL の描画へ戻った後に遅れて届いた時に落ちる */
static int vop_commit(int i, unsigned w, unsigned h, const drmModeModeInfo *mode, uint32_t flags)
{
   int ow = vop.base.hdisplay, oh = vop.base.vdisplay, dw = vop.dw, dh = vop.dh;
   uint64_t src[4] = { 0, 0, (uint64_t)w << 16, (uint64_t)h << 16 };
   uint64_t dst[4] = { (uint64_t)((ow - dw) / 2), (uint64_t)((oh - dh) / 2), (uint64_t)dw, (uint64_t)dh };
   drmModeAtomicReq *r = drmModeAtomicAlloc();
   if (!r) return -ENOMEM;
   drmModeAtomicAddProperty(r, vop.plane, vop.p_fb, vop.fb[i]);
   drmModeAtomicAddProperty(r, vop.plane, vop.p_crtc, vop.crtc);
   for (int k = 0; k < 4; k++) {
      drmModeAtomicAddProperty(r, vop.plane, vop.p_src[k], src[k]);
      drmModeAtomicAddProperty(r, vop.plane, vop.p_dst[k], dst[k]);
   }
   uint32_t blob = 0; int ret = 0;
   if (mode) {
      ret = drmModeCreatePropertyBlob(vop.fd, mode, sizeof *mode, &blob);
      drmModeAtomicAddProperty(r, vop.crtc, vop.c_mode, blob);
      drmModeAtomicAddProperty(r, vop.crtc, vop.c_active, 1);
      drmModeAtomicAddProperty(r, vop.conn, vop.n_crtc, vop.crtc);
      flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
   }
   if (ret == 0) ret = drmModeAtomicCommit(vop.fd, r, flags, &vop.pending) ? -errno : 0;
   drmModeAtomicFree(r);
   if (blob) {
      uint32_t drop = blob;
      if (ret == 0 && !(flags & DRM_MODE_ATOMIC_TEST_ONLY)) { drop = vop.blob; vop.blob = blob; }
      if (drop) drmModeDestroyPropertyBlob(vop.fd, drop);
   }
   return ret;
}

static void vop_on_flip(int fd, unsigned seq, unsigned s, unsigned us, void *data)
{
   (void)fd; (void)s; (void)us; (void)data;
   if (vop.want_seq && seq != vop.want_seq) vop.missed++;
   vop.pending = 0; vop.seq = seq; vop.want_seq = seq + 1; vop.flips++;
}

/* 出した絵が液晶に切り替わるまで待つ。timeout_ms=0 なら確かめるだけ。まだなら -ETIMEDOUT */
static int vop_wait(int timeout_ms)
{
   drmEventContext ev = { .version = 2, .page_flip_handler = vop_on_flip };
   while (vop.pending) {
      struct pollfd p = { vop.fd, POLLIN, 0 };
      int n = poll(&p, 1, timeout_ms);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return -ETIMEDOUT;
      if (drmHandleEvent(vop.fd, &ev)) return -EIO;
   }
   return 0;
}

static int vop_show(int i, unsigned w, unsigned h, const drmModeModeInfo *mode)
{
   if (vop.fail_after >= 0 && vop.flips >= vop.fail_after) return -EIO; /* 試験: X68VOPFAIL=枚数 */
   { /* 試験: X68VOPDROP=枚数。画面の権利を一度手放し、約 1 秒後に取り直す（仮想端末の切り替えと同じ状態） */
      static long at = -1, left; static int init;
      if (!init) { init = 1; if (getenv("X68VOPDROP")) at = atol(getenv("X68VOPDROP")); }
      if (at >= 0 && vop.flips >= at) { at = -1; left = 60; VOP_LOG("vop: 試験 drop=%d\n", drmDropMaster(vop.fd)); }
      else if (left > 0 && --left == 0) VOP_LOG("vop: 試験 set=%d\n", drmSetMaster(vop.fd));
   }
   if (!mode && !vop.shown) mode = &vop.base;
   int ret;
   for (int n = 0; ; n++) {
      ret = vop_commit(i, w, h, mode, DRM_MODE_PAGE_FLIP_EVENT | (mode ? 0 : DRM_MODE_ATOMIC_NONBLOCK));
      if (ret != -EBUSY || n >= 10) break;
      struct timespec ts = { 0, 500000 }; nanosleep(&ts, NULL); /* 前の commit の後始末が残っている */
   }
   if (mode) vop.want_seq = 0;
   if (ret == 0) { vop.pending = 1; vop.shown = 1; }
   return ret;
}

/* 新しい絵が無い時: 今の絵のまま、次の垂直同期まで待つ */
static int vop_vblank(void)
{
   drmVBlank vb; memset(&vb, 0, sizeof vb);
   vb.request.type = DRM_VBLANK_RELATIVE | (vop.pipe == 1 ? DRM_VBLANK_SECONDARY : (vop.pipe << DRM_VBLANK_HIGH_CRTC_SHIFT) & DRM_VBLANK_HIGH_CRTC_MASK);
   vb.request.sequence = 1;
   int ret = drmWaitVBlank(vop.fd, &vb);
   if (ret == 0) vop.want_seq = vb.reply.sequence + 1;
   return ret;
}

/* 起動時の表示モードと画面へ戻す。絵のメモリは、写し終えていないスレッドがあり得るので、プロセスの終了に任せる */
static void vop_restore(void)
{
   if (vop.fd < 0 || !vop.shown || !vop.old) return;
   vop_wait(200);
   drmModeModeInfo m = vop.old->mode_valid ? vop.old->mode : vop.base;
   int ret = vop.old->buffer_id ? drmModeSetCrtc(vop.fd, vop.crtc, vop.old->buffer_id, 0, 0, &vop.conn, 1, &m) : 0;
   VOP_LOG("vop: restore %s fb=%u -> %d\n", m.name, vop.old->buffer_id, ret);
   vop.shown = 0;
}

static void vop_free(void)
{
   for (int i = 0; i < VOP_NBUF; i++) {
      if (vop.map[i]) munmap(vop.map[i], vop.size);
      if (vop.fb[i]) drmModeRmFB(vop.fd, vop.fb[i]);
      if (vop.handle[i]) { struct drm_mode_destroy_dumb d = { .handle = vop.handle[i] }; drmIoctl(vop.fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d); }
      vop.map[i] = NULL; vop.fb[i] = vop.handle[i] = 0;
   }
   if (vop.old) drmModeFreeCrtc(vop.old);
   vop.old = NULL; vop.fd = -1;
}

/* 使えれば 1。使えない時は、確保した物を返して 0（呼び出し側は SDL の描画を使う） */
static int vop_open(int fd, int smooth)
{
   const char *why = "driver";
   if (getenv("X68VOPFAIL")) { vop.fail_after = atol(getenv("X68VOPFAIL")); if (vop.fail_after == 0) { VOP_LOG("vop: 使用しません（X68VOPFAIL=0）\n"); return 0; } }
   vop.fd = fd; vop.smooth = smooth;
   /* 拡大できる事を確かめてあるのは Rockchip の VOP だけ */
   drmVersion *ver = drmGetVersion(fd);
   int rk = ver && ver->name && !strcmp(ver->name, "rockchip");
   if (ver) drmFreeVersion(ver);
   errno = ENOTSUP; if (!rk) goto fail;
   why = "connector"; errno = 0;
   drmModeRes *res = drmModeGetResources(fd); int pipe = -1;
   for (int i = 0; res && i < res->count_connectors && !vop.crtc; i++) {
      drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);
      if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0 && c->encoder_id) {
         drmModeEncoder *e = drmModeGetEncoder(fd, c->encoder_id);
         if (e && e->crtc_id) { vop.crtc = e->crtc_id; vop.conn = c->connector_id; vop.base = c->modes[0]; }
         if (e) drmModeFreeEncoder(e);
      }
      if (c) drmModeFreeConnector(c);
   }
   for (int i = 0; res && i < res->count_crtcs; i++) if (res->crtcs[i] == vop.crtc) pipe = i;
   if (res) drmModeFreeResources(res);
   if (!vop.crtc || pipe < 0) goto fail;
   vop.pipe = pipe;
   vop.dw = vop.base.hdisplay; vop.dh = vop.dw * 3 / 4;
   if (vop.dh > vop.base.vdisplay) { vop.dh = vop.base.vdisplay; vop.dw = vop.dh * 4 / 3; }
   if (!smooth && (vop.dw > VOP_SIZE || vop.dh > VOP_SIZE)) goto fail; /* 最近傍の拡大（scale.h）が扱える大きさまで */
   vop.old = drmModeGetCrtc(fd, vop.crtc);

   why = "atomic";
   if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) || drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1)) goto fail;
   drmModePlaneRes *pr = drmModeGetPlaneResources(fd);
   for (uint32_t i = 0; pr && i < pr->count_planes && !vop.plane; i++) {
      drmModePlane *p = drmModeGetPlane(fd, pr->planes[i]); uint64_t type = ~0ull;
      if (p && (p->possible_crtcs & (1u << pipe)) && vop_prop(p->plane_id, DRM_MODE_OBJECT_PLANE, "type", &type) && type == DRM_PLANE_TYPE_PRIMARY)
         vop.plane = p->plane_id;
      if (p) drmModeFreePlane(p);
   }
   if (pr) drmModeFreePlaneResources(pr);
   why = "property";
   static const char *sn[4] = { "SRC_X", "SRC_Y", "SRC_W", "SRC_H" }, *dn[4] = { "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H" };
   int ok = vop.plane != 0;
   ok = ok && (vop.p_fb = vop_prop(vop.plane, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL));
   ok = ok && (vop.p_crtc = vop_prop(vop.plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL));
   for (int k = 0; k < 4 && ok; k++)
      ok = (vop.p_src[k] = vop_prop(vop.plane, DRM_MODE_OBJECT_PLANE, sn[k], NULL)) && (vop.p_dst[k] = vop_prop(vop.plane, DRM_MODE_OBJECT_PLANE, dn[k], NULL));
   ok = ok && (vop.c_mode = vop_prop(vop.crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL));
   ok = ok && (vop.c_active = vop_prop(vop.crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL));
   ok = ok && (vop.n_crtc = vop_prop(vop.conn, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL));
   if (!ok) goto fail;

   uint32_t bw = smooth ? VOP_SIZE : vop.dw, bh = smooth ? VOP_SIZE : vop.dh;
   for (int i = 0; i < VOP_NBUF; i++) {
      struct drm_mode_create_dumb c = { .width = bw, .height = bh, .bpp = 16 };
      why = "create dumb"; if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &c)) goto fail;
      vop.handle[i] = c.handle; vop.pitch = c.pitch; vop.size = c.size;
      uint32_t hs[4] = { c.handle }, ps[4] = { c.pitch }, os[4] = { 0 };
      why = "addfb"; if (drmModeAddFB2(fd, bw, bh, DRM_FORMAT_RGB565, hs, ps, os, &vop.fb[i], 0)) goto fail;
      struct drm_mode_map_dumb m = { .handle = c.handle };
      why = "map"; if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m)) goto fail;
      void *p = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
      if (p == MAP_FAILED) goto fail;
      vop.map[i] = p; memset(p, 0, c.size);
   }
   why = "test commit";
   int ret = vop_commit(0, smooth ? 768 : bw, smooth ? 512 : bh, &vop.base, DRM_MODE_ATOMIC_TEST_ONLY);
   if (ret) { errno = -ret; goto fail; }
   VOP_LOG("vop: crtc=%u plane=%u %ux%u buffers=%d scale=%s\n", vop.crtc, vop.plane, vop.base.hdisplay, vop.base.vdisplay, VOP_NBUF, smooth ? "smooth" : "nearest");
   return 1;
fail:
   VOP_LOG("vop: 使用できないため SDL2 で描画します（%s: %s）\n", why, strerror(errno));
   vop_free();
   return 0;
}
#endif
