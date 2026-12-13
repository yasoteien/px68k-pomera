/*
 * This file was modified for px68k-pomera by yasoteien (2026-12).
 * Declares SASI_CloseImages().
 * See the section on modifications to the core in pomera/MANUAL.md for details.
 */

#ifndef _WINX68K_SASI_H
#define _WINX68K_SASI_H

#include <stdint.h>
#include "common.h"

void SASI_Init(void);
uint8_t FASTCALL SASI_Read(uint32_t adr);
void FASTCALL SASI_Write(uint32_t adr, uint8_t data);
int SASI_IsReady(void);
int SASI_StateAction(StateMem *sm, int load, int data_only);
/* 開いたままの HDD のイメージを閉じる（書いた分は fdatasync してから）。次のアクセスで開き直す。
 * Pomera 用の組み立て（PX68K_POMERA）だけで働き、それ以外では何もしない */
void SASI_CloseImages(void);

/* Misc: HDD(SASI)アクセスランプ用。データ転送が発生したフレームで1になる。
 * WebX68k向け。retro_run() の毎フレーム先頭で0クリアされる想定。 */
extern int SASI_IsAccessing;
extern int SASI_Dirty;

#endif /* _WINX68K_SASI_H */
