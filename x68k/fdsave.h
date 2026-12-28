/*
 * fdsave.h: FD イメージの保存（px68k-pomera で追加）
 *
 * PX68K_POMERA: 同じディレクトリの一時ファイルに書き、fsync してから元の名前に変える。途中で止まっても元のファイルは壊れない。
 * そのほか: 従来どおり、元のファイルに上書きする。
 *
 * Copyright (C) 2026 yasoteien
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _WINX68K_FDSAVE_H
#define _WINX68K_FDSAVE_H

#include <stddef.h>

typedef struct FDSAVE FDSAVE;

FDSAVE *FDSave_Begin(const char *filename);
void FDSave_Write(FDSAVE *s, const void *data, size_t length);
/* keep_from: 元のファイルのこの位置から後ろを、そのまま引き継ぐ（イメージの後ろに続くデータを消さないため）。
 * 保存できたら 1、できなければ理由をログに出して 0（元のファイルはそのまま） */
int FDSave_End(FDSAVE *s, size_t keep_from);

#endif
