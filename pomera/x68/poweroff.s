* POWEROFF.R: X68000 の電源を切る（Pomera 用フロントエンドではエミュレータも終了する）
*   システムポート $E8E00F に $00・$0F・$0F の順に書く（NetBSD/x68k の dopoweroff と同じ手順）
*   Human68k の .R 形式（そのまま実行される機械語）。32 バイト
*
* Copyright (C) 2026 yasoteien. GPL-2.0（リポジトリの COPYING）。
* SPDX-License-Identifier: GPL-2.0-only
	clr.l	-(sp)			* 42A7
	dc.w	$FF20			* DOS _SUPER（スーパーバイザモードへ）
	addq.l	#4,sp			* 588F
	move.b	#$00,$00E8E00F		* 13FC 0000 00E8 E00F
	move.b	#$0F,$00E8E00F		* 13FC 000F 00E8 E00F
	move.b	#$0F,$00E8E00F		* 13FC 000F 00E8 E00F
loop:	bra.s	loop			* 60FE（電源が切れるまで待つ）
