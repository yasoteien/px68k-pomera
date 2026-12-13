/*
 * drmhz: Pomera 液晶のリフレッシュレートを取得・変更するツール。
 *   drmhz info          … 接続されている画面・現在のモード・モード一覧を表示する
 *   drmhz set <Hz>      … ピクセルクロックは維持し、垂直総ライン数（vtotal。足りなければ htotal）を調整して <Hz> にする
 *   drmhz reset         … 液晶の既定モード（一覧の先頭、通常 60Hz）に戻す
 *   drmhz measure       … 垂直同期を 3 秒間数えて、リフレッシュレートを実測する（set・reset の後にも実測する）
 * 表示内容（コンソール画面）はそのままに、リフレッシュレートだけを変える。
 *
 * Copyright (C) 2026 yasoteien
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

static void show(const char *tag, const drmModeModeInfo *m)
{
   double hz = (double)m->clock * 1000.0 / ((double)m->htotal * m->vtotal);
   printf("%s %s clock=%ukHz h=%u/%u/%u/%u v=%u/%u/%u/%u vrefresh=%u (%.3fHz) flags=%#x type=%#x\n", tag, m->name, m->clock,
          m->hdisplay, m->hsync_start, m->hsync_end, m->htotal, m->vdisplay, m->vsync_start, m->vsync_end, m->vtotal,
          m->vrefresh, hz, m->flags, m->type);
}

int main(int argc, char **argv)
{
   const char *cmd = argc > 1 ? argv[1] : "info";
   for (int card = 0; card < 4; card++) {
      char path[32]; snprintf(path, sizeof path, "/dev/dri/card%d", card);
      int fd = open(path, O_RDWR | O_CLOEXEC);
      if (fd < 0) continue;
      drmModeRes *res = drmModeGetResources(fd);
      if (!res || res->count_connectors == 0) { if (res) drmModeFreeResources(res); close(fd); continue; }
      for (int i = 0; i < res->count_connectors; i++) {
         drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);
         if (!c || c->connection != DRM_MODE_CONNECTED || c->count_modes == 0) { if (c) drmModeFreeConnector(c); continue; }
         drmModeEncoder *e = c->encoder_id ? drmModeGetEncoder(fd, c->encoder_id) : NULL;
         drmModeCrtc *crtc = (e && e->crtc_id) ? drmModeGetCrtc(fd, e->crtc_id) : NULL;
         printf("%s connector=%u type=%u crtc=%u fb=%u master=%d\n", path, c->connector_id, c->connector_type,
                crtc ? crtc->crtc_id : 0, crtc ? crtc->buffer_id : 0, drmIsMaster(fd));
         if (crtc && crtc->mode_valid) show("current", &crtc->mode);
         for (int m = 0; m < c->count_modes; m++) { char t[24]; snprintf(t, sizeof t, "mode[%d]", m); show(t, &c->modes[m]); }
         if (crtc && (!strcmp(cmd, "set") || !strcmp(cmd, "reset"))) {
            drmModeModeInfo mode = !strcmp(cmd, "reset") ? c->modes[0] : crtc->mode;
            if (!strcmp(cmd, "set")) {
               double hz = argc > 2 ? atof(argv[2]) : 60.0;
               /* 既定モードを基準にする */
               mode = c->modes[0];
               /* ピクセルクロックは既定のまま（VOP が生成できるクロックは離散的なため）、垂直総ライン数（vtotal）でリフレッシュレートを合わせる。
                * vtotal が下限に達する（周波数を上げる）時は htotal を縮める */
               int vt = (int)(mode.clock * 1000.0 / (mode.htotal * hz) + 0.5);
               int vmin = mode.vdisplay + (mode.vtotal - mode.vsync_start) + 3; /* フロントポーチは最低 3 ライン */
               if (vt >= vmin) {
                  int back = mode.vtotal - mode.vsync_start; /* 同期パルス幅とバックポーチは変えない */
                  mode.vtotal = vt; mode.vsync_start = vt - back; mode.vsync_end = mode.vsync_start + (c->modes[0].vsync_end - c->modes[0].vsync_start);
               } else {
                  int ht = (int)(mode.clock * 1000.0 / (mode.vtotal * hz) + 0.5);
                  int hback = mode.htotal - mode.hsync_start;
                  mode.htotal = ht; mode.hsync_start = ht - hback; mode.hsync_end = mode.hsync_start + (c->modes[0].hsync_end - c->modes[0].hsync_start);
               }
               mode.vrefresh = (unsigned)(hz + 0.5);
               snprintf(mode.name, sizeof mode.name, "%ux%u@%.2f", mode.hdisplay, mode.vdisplay, hz);
               mode.type = DRM_MODE_TYPE_USERDEF;
            }
            int r = drmModeSetCrtc(fd, crtc->crtc_id, crtc->buffer_id, 0, 0, &c->connector_id, 1, &mode);
            printf("setcrtc %s -> %d\n", mode.name, r);
            drmModeCrtc *after = drmModeGetCrtc(fd, crtc->crtc_id);
            if (after) { show("after", &after->mode); drmModeFreeCrtc(after); }
         }
         if (!strcmp(cmd, "measure") || !strcmp(cmd, "set") || !strcmp(cmd, "reset")) {
            /* 垂直同期を 3 秒間数えて、リフレッシュレートを実測する */
            drmVBlank vb; memset(&vb, 0, sizeof vb);
            vb.request.type = DRM_VBLANK_RELATIVE; vb.request.sequence = 1;
            if (drmWaitVBlank(fd, &vb) == 0) {
               unsigned s0 = vb.reply.sequence; double t0 = vb.reply.tval_sec + vb.reply.tval_usec / 1e6, t1 = t0; unsigned s1 = s0;
               while (t1 - t0 < 3.0) { memset(&vb, 0, sizeof vb); vb.request.type = DRM_VBLANK_RELATIVE; vb.request.sequence = 1;
                  if (drmWaitVBlank(fd, &vb)) break; s1 = vb.reply.sequence; t1 = vb.reply.tval_sec + vb.reply.tval_usec / 1e6; }
               printf("measured %.3fHz (%u vblanks in %.3fs)\n", (s1 - s0) / (t1 - t0), s1 - s0, t1 - t0);
            } else printf("measure: drmWaitVBlank failed\n");
         }
         if (crtc) drmModeFreeCrtc(crtc);
         if (e) drmModeFreeEncoder(e);
         drmModeFreeConnector(c);
      }
      drmModeFreeResources(res);
      close(fd);
   }
   return 0;
}
