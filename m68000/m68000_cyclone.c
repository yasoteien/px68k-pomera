/*
 * m68000_cyclone.c: Cyclone（ARM アセンブラで書かれた 68000 コア）を px68k につなぐ。
 *
 * CYCLONE=1 の時だけ、m68000.c の代わりに組み込む（32 ビットの ARM 専用。platform=pomera では既定）。
 * Cyclone 本体は m68000/cyclone/ にある（GPL-2.0 を選んで使う。m68000/cyclone/README.md）。
 *
 * C68K と同じ動きにそろえた所:
 *  - 1 回の実行（スライス）で渡されたクロックを使い切るまで走り、行き過ぎた分は次へ持ち越さない
 *    （libretro.c は渡した分をそのまま消費した物として数える）
 *  - 割り込みの受付で、割り込み線を下げてから周辺機器のコールバックを呼ぶ
 *  - 実行中にメモリハンドラの中で割り込み線が上がったら、その命令の直後に受け付ける
 *  - 32 ビットの読み書きは、上位ワード・下位ワードの順に 16 ビットを 2 回
 *  - 命令フェッチ先の割り当て（64KB ごと）と、PC の上位 8 ビットを無視する扱い
 *
 * Copyright (C) 2026 yasoteien. GPL-2.0（リポジトリの COPYING）。
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "m68000.h"
#include "../x68k/x68kmemory.h"
#include "../x68k/tvram.h"

#ifndef HAVE_CYCLONE
#error "m68000_cyclone.c は CYCLONE=1 の時だけ組み込む"
#endif

struct Cyclone m68k;

int m68000_ICountBk;
int ICount;
int m68000_Executing;

int32_t my_irqh_callback(int32_t level);

/* CycloneRun の中にいる間は 1 */
static int cyc_running;
/* 実行中に割り込み線が上がってスライスを打ち切った時に、退避しておく残りクロック（C68K の CycleSup に当たる） */
static int cyc_sup;

#ifdef M68K_LOCKSTEP
/* 検証用（m68k_lockstep.c）: 受け付けた割り込みの数と最後のベクタ番号、今の割り込み線 */
int m68k_cyc_irq_taken;
int m68k_cyc_irq_vect;
int m68k_cyc_line;
#endif

int m68000_current_icount(void)
{
	return ICount;
}

/*--------------------------------------------------------
	メモリの読み書き
--------------------------------------------------------*/

/* Cyclone は値の上位ビットをクリアせずに渡す事があるので、引数は 32 ビットで受けてここで必要な幅に切り詰める。
 *
 * メイン RAM（$000000〜$BFFFFF）は、ここで直接読み書きする。mem_wrap.c の cpu_readmem24・cpu_writemem24 などが
 * メイン RAM に対して行う事（MEM はワードごとにバイトを入れ替えて持つ。ワードの読み書きは BusErrFlag を 0 にする）
 * と同じで、呼び出しを 1 段減らし、レジスタの退避が要らない形にするための物。使える条件は mem_wrap.c の
 * MEM_RAM_FAST と同じ（WebX68k の監視フックが無く、リトルエンディアン）。それ以外の番地は mem_wrap.c に任せる */
#if defined(PX68K_NO_WEBX68K_HOOKS) && !defined(MSB_FIRST)
#define CYC_RAM_FAST 1
typedef uint16_t __attribute__((may_alias)) cyc_u16;
#define CYC_RAM_END 0x00c00000
#endif

#define CYC_NOINLINE __attribute__((noinline))

static CYC_NOINLINE unsigned int cyc_read8_io(unsigned int a)
{
	return cpu_readmem24(a);
}

static CYC_NOINLINE unsigned int cyc_read16_io(unsigned int a)
{
	return cpu_readmem24_word(a);
}

static CYC_NOINLINE unsigned int cyc_read32_io(unsigned int a)
{
	unsigned int v = cpu_readmem24_word(a) << 16;
	return v | (cpu_readmem24_word(a + 2) & 0xffff);
}

static CYC_NOINLINE void cyc_write8_io(unsigned int a, unsigned int d)
{
	cpu_writemem24(a, d & 0xff);
}

static CYC_NOINLINE void cyc_write16_io(unsigned int a, unsigned int d)
{
	cpu_writemem24_word(a, d & 0xffff);
}

static CYC_NOINLINE void cyc_write32_io(unsigned int a, unsigned int d)
{
	cpu_writemem24_word(a, d >> 16);
	cpu_writemem24_word(a + 2, d & 0xffff);
}

static unsigned int cyc_read8(unsigned int a)
{
#ifdef CYC_RAM_FAST
	uint32_t m = a & 0x00ffffff;
	if (m < CYC_RAM_END)
		return MEM[m ^ 1];
#endif
	return cyc_read8_io(a);
}

static unsigned int cyc_read16(unsigned int a)
{
#ifdef CYC_RAM_FAST
	uint32_t m = a & 0x00ffffff;
	if (!(a & 1) && m < CYC_RAM_END)
	{
		BusErrFlag = 0;
		return *(const cyc_u16 *)(MEM + m);
	}
#endif
	return cyc_read16_io(a);
}

static unsigned int cyc_read32(unsigned int a)
{
#ifdef CYC_RAM_FAST
	uint32_t m = a & 0x00ffffff;
	if (!(a & 1) && m < CYC_RAM_END - 2)
	{
		const cyc_u16 *p = (const cyc_u16 *)(MEM + m);
		BusErrFlag = 0;
		return ((unsigned int)p[0] << 16) | p[1];
	}
#endif
	return cyc_read32_io(a);
}

static void cyc_write8(unsigned int a, unsigned int d)
{
#ifdef CYC_RAM_FAST
	uint32_t m = a & 0x00ffffff;
	if (m < CYC_RAM_END)
	{
		BusErrFlag   = 0;
		MEM[m ^ 1] = (uint8_t)d;
		return;
	}
#endif
	cyc_write8_io(a, d);
}

static void cyc_write16(unsigned int a, unsigned int d)
{
#ifdef CYC_RAM_FAST
	uint32_t m = a & 0x00ffffff;
	if (!(a & 1) && m < CYC_RAM_END)
	{
		BusErrFlag = 0;
		*(cyc_u16 *)(MEM + m) = (uint16_t)d;
		return;
	}
#endif
	cyc_write16_io(a, d);
}

static void cyc_write32(unsigned int a, unsigned int d)
{
#ifdef CYC_RAM_FAST
	uint32_t m = a & 0x00ffffff;
	if (!(a & 1) && m < CYC_RAM_END - 2)
	{
		cyc_u16 *p = (cyc_u16 *)(MEM + m);
		BusErrFlag = 0;
		p[0]       = (uint16_t)(d >> 16);
		p[1]       = (uint16_t)d;
		return;
	}
#endif
	cyc_write32_io(a, d);
}

/*--------------------------------------------------------
	命令フェッチ
--------------------------------------------------------*/

/* 命令を置けない番地（I/O など）へ飛んだ時に読ませる場所。不当命令（$4AFC）で埋めてある。
 * 68000 の不当命令例外になる（C68K は不定の番地を読みに行く） */
#define CYC_ILLEGAL_WORDS (0x8000 + 8)
static uint16_t cyc_illegal[CYC_ILLEGAL_WORDS];

/* 24 ビットの番地から、「ホスト側のアドレス − 68000 の番地」を返す。割り当ては C68k_Set_Fetch（m68000.c）と同じ */
static uintptr_t cyc_fetch_base(uint32_t a)
{
	uint32_t bank = a >> 16;

	if (bank < 0xc0)
		return (uintptr_t)MEM;
	if (bank >= 0xfc)
		return (uintptr_t)IPL - 0xfc0000;
	if (bank < 0xc8)
		return (uintptr_t)GVRAM - 0xc00000;
	if (bank >= 0xe0 && bank < 0xe8)
		return (uintptr_t)TVRAM - 0xe00000;
	if (a >= 0xea0000 && a < 0xea2000)
		return (uintptr_t)SCSIIPL - 0xea0000;
	if (a >= 0xed0000 && a < 0xed4000)
		return (uintptr_t)SRAM - 0xed0000;
	if (bank >= 0xf0 && bank < 0xfc)
		return (uintptr_t)FONT - 0xf00000;
	return (uintptr_t)cyc_illegal - (a & 0x00ff0000);
}

/* PC が大きく動いた時に Cyclone から呼ばれる。引数と戻り値は「ホスト側のベースアドレス + 68000 の PC」 */
static unsigned int cyc_checkpc(unsigned int pc)
{
	uint32_t  a    = pc - (unsigned int)m68k.membase;	/* 68000 の PC（上位 8 ビットが付いている事がある） */
	uintptr_t base = cyc_fetch_base(a & 0x00ffffff);

	base        -= a & 0xff000000;			/* 上位 8 ビットを打ち消す（C68K の SET_PC と同じ） */
	m68k.membase = (int)base;
	return (unsigned int)(base + a);
}

/*--------------------------------------------------------
	割り込み
--------------------------------------------------------*/

/* 割り込みを受け付ける時に Cyclone から呼ばれる。ベクタ番号（-1 はオートベクタ）を返す */
static int cyc_irq_callback(int level)
{
	int vect;

	m68k.irq = 0;	/* C68K と同じく、割り込み線を下げてから周辺機器へ知らせる。残っている要求は IRQH が上げ直す */
#ifdef M68K_LOCKSTEP
	m68k_cyc_line = 0;
#endif
	vect     = (int)my_irqh_callback(level);
#ifdef M68K_LOCKSTEP
	m68k_cyc_irq_taken++;
	m68k_cyc_irq_vect = vect;
#endif
	return vect;
}

void m68000_set_irq_line(int irqline, int state)
{
	(void)state;
	m68k.irq = (unsigned char)irqline;

#ifdef M68K_LOCKSTEP
	m68k_cyc_line = irqline;
#endif
	/* 実行中（メモリハンドラか、割り込み受付のコールバックの中）に、今の割り込みマスクより高いレベル（またはレベル 7）の割り込み線が
	 * 上がった時は、残りクロックを退避してスライスを打ち切る。今の命令が終わると CycloneRun から戻るので、
	 * m68000_execute が残りを戻して入り直し、CycloneRun の先頭で割り込みを受け付ける。
	 * メモリハンドラの中では、m68k.cycles は今の命令を引く前の残りクロックになっている
	 * （config_px68k.h の MEMHANDLERS_NEED_CYCLES・MEMHANDLERS_CHANGE_CYCLES・INT_ACK_*）。 */
	if (cyc_running && m68k.cycles > 0 && (irqline == 7 || irqline > (m68k.srh & 7)))
	{
		cyc_sup    += m68k.cycles;
		m68k.cycles = 0;
	}
}

/*--------------------------------------------------------
	初期化・リセット・実行
--------------------------------------------------------*/

void m68000_init(void)
{
	int i;

	memset(&m68k, 0, sizeof(m68k));
	for (i = 0; i < CYC_ILLEGAL_WORDS; i++)
		cyc_illegal[i] = 0x4afc;

	m68k.read8   = cyc_read8;
	m68k.read16  = cyc_read16;
	m68k.read32  = cyc_read32;
	m68k.fetch8  = cyc_read8;
	m68k.fetch16 = cyc_read16;
	m68k.fetch32 = cyc_read32;
	m68k.write8  = (void (*)(unsigned int, unsigned char))cyc_write8;
	m68k.write16 = (void (*)(unsigned int, unsigned short))cyc_write16;
	m68k.write32 = cyc_write32;
	m68k.checkpc = cyc_checkpc;
	m68k.IrqCallback = cyc_irq_callback;

	CycloneInit();
}

void m68000_reset(void)
{
	/* C68k_Reset はレジスタとフラグも 0 にするので、そろえる */
	memset(m68k.d, 0, sizeof(m68k.d));
	memset(m68k.a, 0, sizeof(m68k.a));
	m68k.flags = 0;
	m68k.xc    = 0;
	cyc_sup    = 0;
	/* SR=$2700、STOP 状態の解除、割り込み線を下げる、SSP と PC をベクタから読む */
	CycloneReset(&m68k);
}

void m68000_exit(void)
{
}

int m68000_execute(int cycles)
{
	int left;

	if (cycles <= 0)
		return -cycles;

	m68k.cycles = cycles;
	cyc_sup     = 0;
	cyc_running = 1;
	for (;;)
	{
		/* 先頭で割り込みを判定し、残りクロックが 0 以下になるまで命令を実行する。STOP 中は何もせず残りを 0 にする */
		CycloneRun(&m68k);
		if (!cyc_sup)
			break;
		/* 実行中に割り込み線が上がってスライスを打ち切った。残りを戻して続ける */
		m68k.cycles += cyc_sup;
		cyc_sup      = 0;
		if (m68k.cycles <= 0)
			break;
	}
	cyc_running = 0;
	left        = m68k.cycles;

	/* スライスの終わりでも割り込みを判定する（C68K の C68k_Exec の終わりと同じ）。
	 * 最後の命令が割り込みマスクを下げた時に、周辺機器の処理へ進む前に受け付けるため */
	CycloneFlushIrq(&m68k);

	return cycles - left;
}

/*--------------------------------------------------------
	レジスタの読み書き
--------------------------------------------------------*/

uint32_t m68000_get_reg(int regnum)
{
	switch (regnum)
	{
	case M68K_PC:  return m68k.pc - (unsigned int)m68k.membase;
	case M68K_USP: return (m68k.srh & 0x20) ? m68k.osp : m68k.a[7];
	case M68K_MSP: return (m68k.srh & 0x20) ? m68k.a[7] : m68k.osp;
	case M68K_SR:  return CycloneGetSr(&m68k);
	case M68K_D0: case M68K_D1: case M68K_D2: case M68K_D3:
	case M68K_D4: case M68K_D5: case M68K_D6: case M68K_D7:
		return m68k.d[regnum - M68K_D0];
	case M68K_A0: case M68K_A1: case M68K_A2: case M68K_A3:
	case M68K_A4: case M68K_A5: case M68K_A6: case M68K_A7:
		return m68k.a[regnum - M68K_A0];
	default:
		return 0;
	}
}

void m68000_set_reg(int regnum, uint32_t val)
{
	switch (regnum)
	{
	case M68K_PC:
		m68k.pc = cyc_checkpc(val + (unsigned int)m68k.membase);
		break;
	case M68K_USP:
		if (m68k.srh & 0x20) m68k.osp = val; else m68k.a[7] = val;
		break;
	case M68K_MSP:
		if (m68k.srh & 0x20) m68k.a[7] = val; else m68k.osp = val;
		break;
	case M68K_SR:
		/* 実行中（メモリハンドラの中）に呼んでも、Cyclone がレジスタに持っているフラグには反映されない */
		CycloneSetSr(&m68k, val);
		break;
	case M68K_D0: case M68K_D1: case M68K_D2: case M68K_D3:
	case M68K_D4: case M68K_D5: case M68K_D6: case M68K_D7:
		m68k.d[regnum - M68K_D0] = val;
		break;
	case M68K_A0: case M68K_A1: case M68K_A2: case M68K_A3:
	case M68K_A4: case M68K_A5: case M68K_A6: case M68K_A7:
		m68k.a[regnum - M68K_A0] = val;
		break;
	default:
		break;
	}
}

/*--------------------------------------------------------
	セーブステート
--------------------------------------------------------*/

int m68000_StateAction(StateMem *sm, int load, int data_only)
{
	int     ret;
	uint8_t buf[0x80];	/* CyclonePack・CycloneUnpack の形式（レジスタ、PC、SR、割り込み線、もう一方の SP、状態） */
	SFORMAT StateRegs[] =
	{
		SFARRAYN(buf, sizeof(buf), "CYCLONE"),
		SFEND
	};

	memset(buf, 0, sizeof(buf));
	if (!load)
		CyclonePack(&m68k, buf);

	ret = PX68KSS_StateAction(sm, load, data_only, StateRegs, "CYCLONE_CPU", false);

	if (load)
		CycloneUnpack(&m68k, buf);

	return ret;
}
