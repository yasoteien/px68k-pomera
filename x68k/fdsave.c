/*
 * fdsave.c: FD イメージの保存（px68k-pomera で追加）。説明は fdsave.h
 *
 * Copyright (C) 2026 yasoteien
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifdef PX68K_POMERA
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "fdsave.h"

extern void px68k_log_warn(const char *msg); /* libretro.c */

struct FDSAVE {
	int fd, err;                 /* err: 最初に起きた誤り（errno） */
	char path[PATH_MAX];         /* シンボリックリンクをたどった先 */
	char tmp[PATH_MAX + 16];
};

static int denied;

int FDSave_Denied(void) { return denied; }

void FDSave_Check(const char *filename)
{
	char path[PATH_MAX], msg[PATH_MAX + 128], *slash;

	if (!realpath(filename, path)) return;
	if (!access(path, W_OK)) {
		slash = strrchr(path, '/');
		*slash = '\0';
		if (!access(path[0] ? path : "/", W_OK | X_OK)) return;
	}
	snprintf(msg, sizeof msg, "FD イメージまたはそのディレクトリが書き込み禁止のため、FD に書き込んだ内容は保存されません: %s\n", filename);
	px68k_log_warn(msg);
}

static int write_all(int fd, const void *data, size_t length)
{
	const char *p = data;
	while (length) {
		ssize_t n = write(fd, p, length);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) return n < 0 ? errno : EIO;
		p += n; length -= (size_t)n;
	}
	return 0;
}

FDSAVE *FDSave_Begin(const char *filename)
{
	struct stat st;
	char *slash;
	FDSAVE *s = calloc(1, sizeof *s);

	if (!s) return NULL;
	s->fd = -1;
	if (!realpath(filename, s->path)) { s->err = errno; snprintf(s->path, sizeof s->path, "%s", filename); return s; }
	/* 名前の変更はディレクトリの権限だけでできてしまうので、書き込み禁止のファイルはここで断る */
	if (stat(s->path, &st) || access(s->path, W_OK)) { s->err = errno; return s; }
	if (!S_ISREG(st.st_mode)) { s->err = EINVAL; return s; }
	slash = strrchr(s->path, '/');
	snprintf(s->tmp, sizeof s->tmp, "%.*s/.%s.x68tmp", (int)(slash - s->path), s->path, slash + 1);
	unlink(s->tmp); /* 前に保存の途中で止まったときの残り */
	s->fd = open(s->tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (s->fd < 0) { s->err = errno; s->tmp[0] = '\0'; return s; }
	if (fchown(s->fd, st.st_uid, st.st_gid)) { /* 所有者が違う時は変えられない。権限だけをそろえる */ }
	if (fchmod(s->fd, st.st_mode & 07777)) s->err = errno;
	return s;
}

void FDSave_Write(FDSAVE *s, const void *data, size_t length)
{
	if (s && !s->err) s->err = write_all(s->fd, data, length);
}

int FDSave_End(FDSAVE *s, size_t keep_from)
{
	int ok, fd;

	if (!s) { px68k_log_warn("FD イメージを保存できませんでした: メモリ不足\n"); return 0; }
	if (!s->err) {
		fd = open(s->path, O_RDONLY | O_CLOEXEC);
		if (fd < 0) s->err = errno;
		else {
			char buf[65536];
			ssize_t n;
			if (lseek(fd, (off_t)keep_from, SEEK_SET) < 0) s->err = errno;
			while (!s->err && (n = read(fd, buf, sizeof buf)) != 0) {
				if (n < 0) { if (errno != EINTR) s->err = errno; }
				else s->err = write_all(s->fd, buf, (size_t)n);
			}
			close(fd);
		}
	}
	if (!s->err && fsync(s->fd)) s->err = errno;
	if (s->fd >= 0 && close(s->fd) && !s->err) s->err = errno;
	if (!s->err && rename(s->tmp, s->path)) s->err = errno;
	ok = !s->err;
	denied = s->err == EACCES || s->err == EPERM || s->err == EROFS;
	if (ok) { /* 名前の変更も記録させる */
		char *slash = strrchr(s->path, '/');
		*slash = '\0';
		fd = open(s->path[0] ? s->path : "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (fd >= 0) { fsync(fd); close(fd); }
	} else {
		char msg[PATH_MAX + 256];
		if (s->tmp[0]) unlink(s->tmp);
		snprintf(msg, sizeof msg, "FD イメージを保存できませんでした: %s（%s）。元のファイルは変更していません\n", s->path, strerror(s->err));
		px68k_log_warn(msg);
	}
	free(s);
	return ok;
}

#else /* !PX68K_POMERA */
#include <stdlib.h>
#include "common.h"
#include "../libretro/dosio.h"
#include "fdsave.h"

struct FDSAVE { void *fp; int err; };

int FDSave_Denied(void) { return 1; }
void FDSave_Check(const char *filename) { (void)filename; }

FDSAVE *FDSave_Begin(const char *filename)
{
	FDSAVE *s = (FDSAVE *)calloc(1, sizeof(FDSAVE));
	if (!s) return NULL;
	s->fp = file_open(filename);
	if (s->fp) file_seek(s->fp, 0, FSEEK_SET);
	else s->err = 1;
	return s;
}

void FDSave_Write(FDSAVE *s, const void *data, size_t length)
{
	if (s && !s->err && file_lwrite(s->fp, (void *)data, length) != length) s->err = 1;
}

int FDSave_End(FDSAVE *s, size_t keep_from)
{
	int ok;
	(void)keep_from; /* 上書きなので、後ろは元のまま残る */
	if (!s) return 0;
	if (s->fp) file_close(s->fp);
	ok = !s->err;
	free(s);
	return ok;
}
#endif
