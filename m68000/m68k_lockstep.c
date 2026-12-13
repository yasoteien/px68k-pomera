/*
 * m68k_lockstep.c: 68000 コアの検証用（M68K_LOCKSTEP=1 でビルドした時だけ組み込む。通常のビルドには含まれない）。
 *
 * 2 つのコア（C68K と Cyclone）が同じ動きをするかを、実際のソフトを動かして比べるための物。
 * コアごとに 1 命令あたりのクロックや割り込みを判定する場所が違うと、同じソフトでも命令の並びが
 * ずれて比べられない。そこで、このモードでは次のようにして、どちらのコアでも時間の進み方を同じにする。
 *
 *  - 1 命令ずつ実行し、1 命令を一定のクロック（LS_COST）、割り込みの受付を LS_IRQ_COST として数える
 *    （コアが報告するクロックは、時間の進み方には使わず、命令ごとの表に記録するだけ）
 *  - 割り込みは、どの命令の前後でも判定する
 *
 * こうして動かすと、2 つのコアで命令の並び・レジスタ・SR がすべて同じになるはずで、違えば命令の動きの
 * 違い（誤りの候補）、同じなら残る違いは命令ごとのクロック（タイミング）だけ、と切り分けられる。
 *
 * 環境変数:
 *   M68K_LS=<プレフィックス> <プレフィックス>.ck  … LS_BLOCK 命令ごとに「区間番号 ハッシュ 割り込みの数」
 *                            <プレフィックス>.ops … 終了時に、命令語ごとの「回数 クロックの合計 最小 最大」と割り込みの集計
 *   M68K_LS_FROM・M68K_LS_TO=<区間番号>
 *                            <プレフィックス>.log … その区間（FROM 以上 TO 未満）の全命令の「番号 PC 命令語 SR D0-D7 A0-A7 もう一方の SP | クロック 割り込みの数」
 *   M68K_LS_OPS_FROM・M68K_LS_OPS_TO=<命令番号>
 *                            .ops の集計を、その範囲（FROM 以上 TO 未満）の命令だけにする
 *
 * retro_m68k_ls_count() は、ここまでに実行した命令の数を返す（計測用の中継コアが、フレームと命令番号の対応を取るのに使う）。
 *
 * Copyright (C) 2026 yasoteien. GPL-2.0（リポジトリの COPYING）。
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifdef M68K_LOCKSTEP

#include <stdio.h>
#include <stdlib.h>
#include "m68000.h"

#define LS_COST     8
#define LS_IRQ_COST 44
#define LS_BLOCK    65536

typedef struct { uint32_t cnt, cyc; uint16_t min, max; } ls_op_t;

static int       ls_init_done;
static FILE     *ls_ck, *ls_log;
static char      ls_prefix[400];
static uint64_t  ls_n;
static uint32_t  ls_hash = 2166136261u;
static uint32_t  ls_blk_irq;
static long      ls_from = -1, ls_to = -1;
static uint64_t  ls_ops_from = 0, ls_ops_to = ~(uint64_t)0;
static uint64_t  ls_win_n;
static ls_op_t  *ls_ops;
static uint64_t  ls_irq_total;
static uint32_t  ls_irq_vect[257];
static uint64_t  ls_stop_slices;

static int ls_irq_taken;	/* 今の 1 ステップの中で受け付けた割り込みの数 */

#define MIX(v) do { ls_hash ^= (uint32_t)(v); ls_hash *= 16777619u; } while (0)

static void ls_note_irq(int vect)
{
	ls_irq_taken++;
	if (ls_n < ls_ops_from || ls_n >= ls_ops_to)
		return;
	ls_irq_total++;
	ls_irq_vect[(vect >= 0 && vect < 256) ? vect : 256]++;
}

unsigned long long retro_m68k_ls_count(void)
{
	return ls_n;
}

static void ls_dump(void)
{
	char  path[440];
	FILE *f;
	int   i;

	if (ls_ck)  fclose(ls_ck);
	if (ls_log) fclose(ls_log);
	snprintf(path, sizeof path, "%s.ops", ls_prefix);
	f = fopen(path, "w");
	if (!f)
		return;
	fprintf(f, "N %llu\n", (unsigned long long)ls_n);
	fprintf(f, "WIN %llu\n", (unsigned long long)ls_win_n);
	fprintf(f, "IRQ %llu\n", (unsigned long long)ls_irq_total);
	fprintf(f, "STOPSLICES %llu\n", (unsigned long long)ls_stop_slices);
	for (i = 0; i < 257; i++)
		if (ls_irq_vect[i])
			fprintf(f, "V %d %u\n", i == 256 ? -1 : i, ls_irq_vect[i]);
	for (i = 0; i < 0x10000; i++)
		if (ls_ops[i].cnt)
			fprintf(f, "O %04x %u %u %u %u\n", i, ls_ops[i].cnt, ls_ops[i].cyc, ls_ops[i].min, ls_ops[i].max);
	fclose(f);
}

static void ls_init(void)
{
	const char *p = getenv("M68K_LS");
	char        path[440];

	ls_init_done = 1;
	ls_ops       = (ls_op_t *)calloc(0x10000, sizeof(ls_op_t));
	snprintf(ls_prefix, sizeof ls_prefix, "%s", p ? p : "m68k_ls");
	snprintf(path, sizeof path, "%s.ck", ls_prefix);
	ls_ck = fopen(path, "w");
	if (getenv("M68K_LS_FROM")) ls_from = atol(getenv("M68K_LS_FROM"));
	if (getenv("M68K_LS_TO"))   ls_to   = atol(getenv("M68K_LS_TO"));
	if (getenv("M68K_LS_OPS_FROM")) ls_ops_from = strtoull(getenv("M68K_LS_OPS_FROM"), NULL, 10);
	if (getenv("M68K_LS_OPS_TO"))   ls_ops_to   = strtoull(getenv("M68K_LS_OPS_TO"), NULL, 10);
	if (ls_from >= 0)
	{
		snprintf(path, sizeof path, "%s.log", ls_prefix);
		ls_log = fopen(path, "w");
	}
	atexit(ls_dump);
}

/* ---- コアごとの部分 ---- */

#if defined (HAVE_CYCLONE)

extern int m68k_cyc_irq_taken, m68k_cyc_irq_vect, m68k_cyc_line;

#define LS_STOPPED()  (m68k.state_flags & 1)
#define LS_PC()       (m68k.pc - (unsigned int)m68k.membase)
#define LS_OPCODE()   (*(const uint16_t *)(uintptr_t)m68k.pc)
#define LS_SR()       (CycloneGetSr(&m68k) & 0x271f)
#define LS_D(i)       (m68k.d[i])
#define LS_A(i)       (m68k.a[i])
#define LS_OSP()      (m68k.osp)

static void ls_flush_irq(void)
{
	int before = m68k_cyc_irq_taken;

	CycloneFlushIrq(&m68k);
	if (m68k_cyc_irq_taken != before)
		ls_note_irq(m68k_cyc_irq_vect);
}

/* 1 ステップ: 割り込みの判定、1 命令、割り込みの判定。命令を実行した時は 1 を返し、*cyc にコアが数えたクロックを入れる */
static int ls_step(int *cyc)
{
	ls_flush_irq();
	if (LS_STOPPED())
		return 0;
	m68k.irq    = 0;	/* CycloneRun の先頭の判定は使わない（前後の判定は上と下で行う） */
	m68k.cycles = 1;
	CycloneRun(&m68k);
	*cyc     = 1 - m68k.cycles;
	m68k.irq = (unsigned char)m68k_cyc_line;
	ls_flush_irq();
	return 1;
}

#elif defined (HAVE_C68K)

int32_t my_irqh_callback(int32_t level);

#define LS_STOPPED()  (C68K.Status & C68K_HALTED)
#define LS_PC()       (C68k_Get_PC(&C68K))
#define LS_OPCODE()   (*(const uint16_t *)C68K.PC)
#define LS_SR()       (C68k_Get_SR(&C68K) & 0x271f)
#define LS_D(i)       (C68K.D[i])
#define LS_A(i)       (C68K.A[i])
#define LS_OSP()      (C68K.USP)

static int32_t FASTCALL ls_c68k_irq_callback(int32_t level)
{
	int32_t vect = my_irqh_callback(level);

	ls_note_irq(vect);
	return vect;
}

static int ls_step(int *cyc)
{
	int was_stopped = LS_STOPPED() != 0;
	int irq_before  = ls_irq_taken;
	int used;

	C68K.Interrupt_CallBack = ls_c68k_irq_callback;
	/* C68k_Exec(1): 先頭で割り込みを判定し、STOP 中でなければ 1 命令を実行し、終わりでも割り込みを判定する */
	used = C68k_Exec(&C68K, 1);
	if (was_stopped && LS_STOPPED())
		return 0;
	if (was_stopped && ls_irq_taken == irq_before)
	{
		/* 割り込みを受け付けていないのに STOP が解除された（C68K は C68k_Set_IRQ が呼ばれると必ず解除する） */
		static int warned;
		if (!warned) { warned = 1; fprintf(stderr, "lockstep: C68K woke from STOP without taking an interrupt\n"); }
	}
	*cyc = used;
	return 1;
}

#else
#error "M68K_LOCKSTEP は C68K か Cyclone で使う"
#endif

int m68k_lockstep_execute(int cycles)
{
	int left = cycles;

	if (!ls_init_done)
		ls_init();

	while (left > 0)
	{
		uint32_t pc, op, sr, osp, d[8], a[8];
		int      i, cyc = 0, ran;
		long     blk = (long)(ls_n / LS_BLOCK);
		int      logging = ls_log && blk >= ls_from && blk < ls_to;

		pc  = LS_PC();
		op  = LS_OPCODE();
		sr  = LS_SR();
		osp = LS_OSP();
		for (i = 0; i < 8; i++) { d[i] = LS_D(i); a[i] = LS_A(i); }

		ls_irq_taken = 0;
		ran          = ls_step(&cyc);
		left        -= ls_irq_taken * LS_IRQ_COST;
		ls_blk_irq  += ls_irq_taken;
		if (!ran)
		{
			/* STOP 中: 割り込みが来るまで、このスライスの残りを使い切る */
			ls_stop_slices++;
			break;
		}
		left -= LS_COST;

		MIX(pc); MIX(op); MIX(sr); MIX(osp);
		for (i = 0; i < 8; i++) { MIX(d[i]); MIX(a[i]); }
		MIX(ls_irq_taken);

		if (ls_n >= ls_ops_from && ls_n < ls_ops_to)
			ls_win_n++;
		if (!ls_irq_taken && ls_n >= ls_ops_from && ls_n < ls_ops_to)
		{
			ls_op_t *o = &ls_ops[op & 0xffff];
			if (!o->cnt || cyc < o->min) o->min = (uint16_t)cyc;
			if (cyc > o->max) o->max = (uint16_t)cyc;
			o->cnt++;
			o->cyc += (uint32_t)cyc;
		}
		if (logging)
		{
			fprintf(ls_log, "%llu %06x %04x %04x", (unsigned long long)ls_n, pc, op, sr);
			for (i = 0; i < 8; i++) fprintf(ls_log, " %08x", d[i]);
			for (i = 0; i < 8; i++) fprintf(ls_log, " %08x", a[i]);
			fprintf(ls_log, " %08x | %d %d\n", osp, cyc, ls_irq_taken);
		}

		ls_n++;
		if ((ls_n % LS_BLOCK) == 0)
		{
			if (ls_ck) fprintf(ls_ck, "%ld %08x %u\n", blk, ls_hash, ls_blk_irq);
			ls_hash    = 2166136261u;
			ls_blk_irq = 0;
		}
	}
	return cycles;
}

#endif /* M68K_LOCKSTEP */
