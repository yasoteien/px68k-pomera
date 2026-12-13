/*
 *  BG.C - BG and sprites
 *  TODO: Check transparent color processing (especially with Text)
 */
/*
 * This file was modified for px68k-pomera by yasoteien (2026-12).
 * Replaces the scan of all 128 sprites on every line with per-line sprite tables
 * updated on sprite register writes (same output).
 * See the section on modifications to the core in pomera/MANUAL.md for details.
 */

#include <string.h>

#include "common.h"
#include "windraw.h"
#include "winx68k.h"
#include "palette.h"
#include "tvram.h"
#include "crtc.h"
#include "bg.h"

#include "m68000.h"

uint8_t	BG[0x8000];
uint8_t	Sprite_Regs[0x800];
uint8_t	BG_Regs[0x12];
static uint16_t BG_CHREND = 0;
static uint16_t	BG_BG0TOP = 0;
static uint16_t	BG_BG0END = 0;
static uint16_t	BG_BG1TOP = 0;
static uint16_t	BG_BG1END = 0;
static uint8_t	BG_CHRSIZE = 16;
static uint32_t BG_AdrMask = 511;
static uint32_t	BG0ScrollX = 0, BG0ScrollY = 0;
static uint32_t	BG1ScrollX = 0, BG1ScrollY = 0;

int32_t	BG_HAdjust = 0;
int32_t	BG_VLINE = 0;

static uint8_t	BGCHR8[8*8*256];
static uint8_t	BGCHR16[16*16*256];

uint16_t	BG_LineBuf[1600];
uint16_t	BG_PriBuf[1600];

uint32_t	VLINEBG = 0;

static void Sprite_RebuildLists(void);
static void Sprite_UpdateList(int n);

int BG_StateAction(StateMem *sm, int load, int data_only)
{
	SFORMAT StateRegs[] = 
	{
		SFARRAY(BG, 0x8000),
		SFARRAY(Sprite_Regs, 0x800),
		SFARRAY(BG_Regs, 0x12),

		SFVAR(BG_CHREND),
		SFVAR(BG_BG0TOP),
		SFVAR(BG_BG0END),
		SFVAR(BG_BG1TOP),
		SFVAR(BG_BG1END),
		SFVAR(BG_CHRSIZE),
		SFVAR(BG_AdrMask),
		SFVAR(BG0ScrollX),
		SFVAR(BG0ScrollY),
		SFVAR(BG1ScrollX),
		SFVAR(BG1ScrollY),

		SFARRAY(BGCHR8, (8 * 8 * 256)),
		SFARRAY(BGCHR16, (16 * 16 * 256)),
		SFARRAY16(BG_PriBuf, 1600),
		SFARRAY16(BG_LineBuf, 1600),

		SFVAR(BG_HAdjust),
		SFVAR(BG_VLINE),
		SFVAR(VLINEBG),

		SFEND
	};

	int ret = PX68KSS_StateAction(sm, load, data_only, StateRegs, "X68K_BG", false);

	if (load)
		Sprite_RebuildLists();

	return ret;
}


void BG_Init(void)
{
	uint32_t i;
	memset(Sprite_Regs, 0, 0x800);
	memset(BG, 0, 0x8000);
	memset(BGCHR8, 0, 8*8*256);
	memset(BGCHR16, 0, 16*16*256);
	memset(BG_LineBuf, 0, 1600*2);
	for (i=0; i<0x12; i++)
		BG_Write(0xeb0800+i, 0);
	BG_CHREND = 0x8000;
	Sprite_RebuildLists();
}

uint8_t FASTCALL BG_Read(uint32_t adr)
{
	if ((adr>=0xeb0000)&&(adr<0xeb0400))
	{
		adr -= 0xeb0000;
#ifndef MSB_FIRST
		adr ^= 1;
#endif
		return Sprite_Regs[adr];
	}
	else if ((adr>=0xeb0800)&&(adr<0xeb0812))
		return BG_Regs[adr-0xeb0800];
	else if ((adr>=0xeb8000)&&(adr<0xec0000))
		return BG[adr-0xeb8000];
	return 0xff;
}

void FASTCALL BG_Write(uint32_t adr, uint8_t data)
{
	uint32_t bg16chr;
	int v  = 0;
	int s1 = (((BG_Regs[0x11]  &4)?2:1)-((BG_Regs[0x11]  &16)?1:0));
	int s2 = (((CRTC_Regs[0x29]&4)?2:1)-((CRTC_Regs[0x29]&16)?1:0));
	if ( !(BG_Regs[0x11]&16) ) v = ((BG_Regs[0x0f]>>s1)-(CRTC_Regs[0x0d]>>s2));
	if ((adr>=0xeb0000)&&(adr<0xeb0400))
	{
		adr &= 0x3ff;
#ifndef MSB_FIRST
		adr ^= 1;
#endif
		if (Sprite_Regs[adr] != data)
		{

			uint16_t t0, t, *pw;

			v = BG_VLINE - 16 - v;
			/* get YPOS pointer (Sprite_Regs[] is little endian) */
			pw = (uint16_t *)(Sprite_Regs + (adr & 0x3f8) + 2);

#define UPDATE_TDL(t)				\
{						\
	int i;					\
	for (i = 0; i < 16; i++) {		\
		TextDirtyLine[(t)] = 1;		\
		(t) = ((t) + 1) & 0x3ff;	\
	}					\
}

			t = t0 = (*pw + v) & 0x3ff;
			UPDATE_TDL(t);

			Sprite_Regs[adr] = data;
			Sprite_UpdateList(adr >> 3);

			t = (*pw + v) & 0x3ff;
			if (t != t0) {
				UPDATE_TDL(t);
			}

		}
	}
	else if ((adr>=0xeb0800)&&(adr<0xeb0812))
	{
		adr -= 0xeb0800;
		if (BG_Regs[adr]==data) return;	/* return if no data is changed */
		BG_Regs[adr] = data;
		switch(adr)
		{
		case 0x00:
		case 0x01:
			BG0ScrollX = (((uint32_t)BG_Regs[0x00]<<8)+BG_Regs[0x01])&BG_AdrMask;
			TVRAM_SetAllDirty();
			break;
		case 0x02:
		case 0x03:
			BG0ScrollY = (((uint32_t)BG_Regs[0x02]<<8)+BG_Regs[0x03])&BG_AdrMask;
			TVRAM_SetAllDirty();
			break;
		case 0x04:
		case 0x05:
			BG1ScrollX = (((uint32_t)BG_Regs[0x04]<<8)+BG_Regs[0x05])&BG_AdrMask;
			TVRAM_SetAllDirty();
			break;
		case 0x06:
		case 0x07:
			BG1ScrollY = (((uint32_t)BG_Regs[0x06]<<8)+BG_Regs[0x07])&BG_AdrMask;
			TVRAM_SetAllDirty();
			break;

		case 0x08:		/* BG On/Off Changed */
			TVRAM_SetAllDirty();
			break;

		case 0x0d:
			BG_HAdjust = ((int32_t)BG_Regs[0x0d] - (CRTC_HSTART + 4)) * 8; /* Isn't it necessary to divide the horizontal resolution by 1/2? (Tetris) */
			TVRAM_SetAllDirty();
			break;
		case 0x0f:
			BG_VLINE = ((int32_t)BG_Regs[0x0f] - CRTC_VSTART) / ((BG_Regs[0x11] & 4) ? 1 : 2); /* Difference when BG and other elements are misaligned */
			TVRAM_SetAllDirty();
			break;

		case 0x11:		/* BG ScreenRes Changed */
			if (data&3)
			{
				if ((BG_BG0TOP==0x4000)||(BG_BG1TOP==0x4000))
					BG_CHREND = 0x4000;
				else if ((BG_BG0TOP==0x6000)||(BG_BG1TOP==0x6000))
					BG_CHREND = 0x6000;
				else
					BG_CHREND = 0x8000;
			}
			else
				BG_CHREND = 0x2000;
			BG_CHRSIZE = ((data&3)?16:8);
			BG_AdrMask = ((data&3)?1023:511);
			BG_HAdjust = ((int32_t)BG_Regs[0x0d] - (CRTC_HSTART + 4)) * 8; /*Isn't it necessary to divide the horizontal resolution by 1/2? (Tetris) */
			BG_VLINE   = ((int32_t)BG_Regs[0x0f] - CRTC_VSTART) / ((BG_Regs[0x11] & 4) ? 1 : 2); /* Difference when BG and other elements are misaligned */
			break;
		case 0x09:		/* BG Plane Cfg Changed */
			TVRAM_SetAllDirty();
			if (data&0x08)
			{
				if (data&0x30)
				{
					BG_BG1TOP = 0x6000;
					BG_BG1END = 0x8000;
				}
				else
				{
					BG_BG1TOP = 0x4000;
					BG_BG1END = 0x6000;
				}
			}
			else
				BG_BG1TOP = BG_BG1END = 0;
			if (data&0x01)
			{
				if (data&0x06)
				{
					BG_BG0TOP = 0x6000;
					BG_BG0END = 0x8000;
				}
				else
				{
					BG_BG0TOP = 0x4000;
					BG_BG0END = 0x6000;
				}
			}
			else
				BG_BG0TOP = BG_BG0END = 0;
			if (BG_Regs[0x11]&3)
			{
				if ((BG_BG0TOP==0x4000)||(BG_BG1TOP==0x4000))
					BG_CHREND = 0x4000;
				else if ((BG_BG0TOP==0x6000)||(BG_BG1TOP==0x6000))
					BG_CHREND = 0x6000;
				else
					BG_CHREND = 0x8000;
			}
			break;
		case 0x0b:
			break;
		}
	}
	else if ((adr>=0xeb8000)&&(adr<0xec0000))
	{
		adr -= 0xeb8000;
		if (BG[adr]==data) return;			/* return if no data is changed */
		BG[adr] = data;
		if (adr<0x2000)
		{
			BGCHR8[adr*2]   = data>>4;
			BGCHR8[adr*2+1] = data&15;
		}
		bg16chr = ((adr&3)*2)+((adr&0x3c)*4)+((adr&0x40)>>3)+((adr&0x7f80)*2);
		BGCHR16[bg16chr]   = data>>4;
		BGCHR16[bg16chr+1] = data&15;

		if (adr<BG_CHREND)						/* pattern area */
			TVRAM_SetAllDirty();
		if ((adr>=BG_BG1TOP)&&(adr<BG_BG1END))	/* BG1 MAP Area */
			TVRAM_SetAllDirty();
		if ((adr>=BG_BG0TOP)&&(adr<BG_BG0END))	/* BG0 MAP Area */
			TVRAM_SetAllDirty();
	}
}

struct SPRITECTRLTBL {
	uint16_t	sprite_posx;
	uint16_t	sprite_posy;
	uint16_t	sprite_ctrl;
	uint8_t	sprite_ply;
	uint8_t	dummy;
} __attribute__ ((packed));
typedef struct SPRITECTRLTBL SPRITECTRLTBL_T;

/*
 * 走査線ごとに載るスプライトの一覧。
 * 元は走査線ごと・優先度ごとに 128 個すべての Y を見ていた。
 * Y の判定 (VLINEBG - BG_VLINE + 16 - (posy & 0x3ff)) <= 15（uint32）は、
 * key = VLINEBG - BG_VLINE + 16 とすると posy <= key <= posy + 15 と同じなので、
 * key ごとに載るスプライトのビット（128 ビット）を持っておく。
 * 表は Sprite_Regs の書き込みのたびに差分で更新する。X の判定・パターンの向きなどは描く時に今の値を読む。
 */
#define SPR_KEY_MAX	(1024 + 15)
static uint32_t	Spr_LineMask[SPR_KEY_MAX][4];	/* key ごと: bit n = スプライト n が載る */
static uint32_t	Spr_PriMask[4][4];		/* 優先度ごと: bit n = スプライト n の PRW がその優先度 */
static uint16_t	Spr_PosY[128];			/* 表に入れた posy & 0x3ff */
static uint8_t	Spr_Pri[128];			/* 表に入れた PRW & 3 */
static const uint32_t Spr_NoMask[4] = { 0, 0, 0, 0 };

static void Sprite_SetLines(int n, uint32_t posy, int on)
{
	uint32_t bit = 1u << (n & 31);
	int w = n >> 5;
	uint32_t k;

	for (k = posy; k < posy + 16; k++) {
		if (on)
			Spr_LineMask[k][w] |= bit;
		else
			Spr_LineMask[k][w] &= ~bit;
	}
}

static void Sprite_UpdateList(int n)
{
	SPRITECTRLTBL_T *sctp = &((SPRITECTRLTBL_T *)Sprite_Regs)[n];
	uint32_t posy = sctp->sprite_posy & 0x3ff;
	uint8_t pri = sctp->sprite_ply & 3;
	uint32_t bit = 1u << (n & 31);
	int w = n >> 5;

	if (posy != Spr_PosY[n]) {
		Sprite_SetLines(n, Spr_PosY[n], 0);
		Sprite_SetLines(n, posy, 1);
		Spr_PosY[n] = (uint16_t)posy;
	}
	if (pri != Spr_Pri[n]) {
		Spr_PriMask[Spr_Pri[n]][w] &= ~bit;
		Spr_PriMask[pri][w] |= bit;
		Spr_Pri[n] = pri;
	}
}

static void Sprite_RebuildLists(void)
{
	SPRITECTRLTBL_T *sct = (SPRITECTRLTBL_T *)Sprite_Regs;
	int n;

	memset(Spr_LineMask, 0, sizeof(Spr_LineMask));
	memset(Spr_PriMask, 0, sizeof(Spr_PriMask));
	for (n = 0; n < 128; n++) {
		Spr_PosY[n] = sct[n].sprite_posy & 0x3ff;
		Spr_Pri[n] = sct[n].sprite_ply & 3;
		Sprite_SetLines(n, Spr_PosY[n], 1);
		Spr_PriMask[Spr_Pri[n]][n >> 5] |= 1u << (n & 31);
	}
}

/* その走査線に載るスプライトのビット（32 ビット × 4）を返す */
static INLINE const uint32_t *Sprite_LineMask(void)
{
	uint32_t key = VLINEBG - (uint32_t)BG_VLINE + 16;
	return (key < SPR_KEY_MAX) ? Spr_LineMask[key] : Spr_NoMask;
}

static INLINE void Sprite_DrawLineMcr(int pri, const uint32_t *line)
{
	SPRITECTRLTBL_T *sct = (SPRITECTRLTBL_T *)Sprite_Regs;
	uint32_t y;
	uint32_t t;
	int n, w;

	/* 元と同じく番号の大きい方から描く */
	for (w = 3; w >= 0; --w) {
		uint32_t m = line[w] & Spr_PriMask[pri][w];
		while (m) {
			int b = 31 - __builtin_clz(m);
			SPRITECTRLTBL_T *sctp;

			m &= ~(1u << b);
			n = (w << 5) + b;
			sctp = &sct[n];

			t = (sctp->sprite_posx + BG_HAdjust) & 0x3ff;
			if (t >= TextDotX + 16)
				continue;

			y = sctp->sprite_posy & 0x3ff;
			y -= VLINEBG;
			y += BG_VLINE;
			y = -y;
			y += 16;

			if (y <= 15) {
				uint8_t *p;
				uint32_t pal;
				int i, d;

				if (sctp->sprite_ctrl < 0x4000) {
					p = &BGCHR16[((sctp->sprite_ctrl * 256) & 0xffff)  + (y * 16)];
					d = 1;
				} else  if ((sctp->sprite_ctrl - 0x4000) & 0x8000) {
					p = &BGCHR16[((sctp->sprite_ctrl * 256) & 0xffff) + (((y * 16) & 0xff) ^ 0xf0) + 15];
					d = -1;
				} else if ((int16_t)(sctp->sprite_ctrl) >= 0x4000) {
					p = &BGCHR16[((sctp->sprite_ctrl * 256) & 0xffff) + (y * 16) + 15];
					d = -1;
				}  else {
					p = &BGCHR16[((sctp->sprite_ctrl << 8) & 0xffff)  + (((y * 16) & 0xff) ^ 0xf0)];
					d = 1;
				}

				for (i = 0; i < 16; i++, t++, p += d) {
					pal = *p & 0xf;
					if (pal) {
						pal |= (sctp->sprite_ctrl >> 4) & 0xf0;
						if (BG_PriBuf[t] >= n * 8) {
							BG_LineBuf[t] = TextPal[pal];
							Text_TrFlag[t] |= 2;
							BG_PriBuf[t] = n * 8;
						}
					}
				}
			}
		}
	}
}

#ifdef SPRITE_VERIFY
static void Sprite_DrawLineMcr_Ref(int pri)
{
	SPRITECTRLTBL_T *sct = (SPRITECTRLTBL_T *)Sprite_Regs;
	uint32_t y;
	uint32_t t;
	int n;

	for (n = 127; n >= 0; --n) {
		if ((sct[n].sprite_ply & 3) == pri) {
			SPRITECTRLTBL_T *sctp = &sct[n];

			t = (sctp->sprite_posx + BG_HAdjust) & 0x3ff;
			if (t >= TextDotX + 16)
				continue;

			y = sctp->sprite_posy & 0x3ff;
			y -= VLINEBG;
			y += BG_VLINE;
			y = -y;
			y += 16;

			/* add y, 16; jnc .spline_lpcnt */
			if (y <= 15) {
				uint8_t *p;
				uint32_t pal;
				int i, d;
				
				if (sctp->sprite_ctrl < 0x4000) {
					p = &BGCHR16[((sctp->sprite_ctrl * 256) & 0xffff)  + (y * 16)];
					d = 1;
				} else  if ((sctp->sprite_ctrl - 0x4000) & 0x8000) {
					p = &BGCHR16[((sctp->sprite_ctrl * 256) & 0xffff) + (((y * 16) & 0xff) ^ 0xf0) + 15];
					d = -1;
				} else if ((int16_t)(sctp->sprite_ctrl) >= 0x4000) {
					p = &BGCHR16[((sctp->sprite_ctrl * 256) & 0xffff) + (y * 16) + 15];
					d = -1;
				}  else {
					p = &BGCHR16[((sctp->sprite_ctrl << 8) & 0xffff)  + (((y * 16) & 0xff) ^ 0xf0)];
					d = 1;
				}

				for (i = 0; i < 16; i++, t++, p += d) {
					pal = *p & 0xf;
					if (pal) {
						pal |= (sctp->sprite_ctrl >> 4) & 0xf0;
						if (BG_PriBuf[t] >= n * 8) {
							BG_LineBuf[t] = TextPal[pal];
							Text_TrFlag[t] |= 2;
							BG_PriBuf[t] = n * 8;
						}
					}
				}
			}
		}
	}
}

#endif

#define BG_DRAWLINE_LOOPY(cnt) \
{ \
	bl = bl << 4;							\
	for (j = 0; j < cnt; j++, esi += d, edi++) {			\
		dat = *esi | bl;					\
		if (dat == 0)						\
			continue;					\
		if ((dat & 0xf) || !(Text_TrFlag[edi + 1] & 2)) {	\
			BG_LineBuf[1 + edi] = TextPal[dat];		\
			Text_TrFlag[edi + 1] |= 2;			\
		}							\
	}								\
}

#define BG_DRAWLINE_LOOPY_NG(cnt) \
{  \
	bl = bl << 4;					    \
        for (j = 0; j < cnt; j++, esi += d, edi++) {	    \
                dat = *esi & 0xf;			    \
		if (dat) {				    \
			dat |= bl;			    \
                        BG_LineBuf[1 + edi] = TextPal[dat]; \
			Text_TrFlag[edi + 1] |= 2;	    \
                }					    \
        }						    \
}

static void bg_drawline_loopx8(uint16_t BGTOP, uint32_t BGScrollX, uint32_t BGScrollY, int32_t adjust, int ng)
{
       uint8_t dat, bl;
       int i, j, d;
       uint16_t si;
       uint8_t *esi;
       uint32_t ebp = ((BGScrollY + VLINEBG - BG_VLINE) & 7) << 3;
       uint32_t edx = BGTOP + (((BGScrollY + VLINEBG - BG_VLINE) & 0x1f8) << 4);
       uint32_t edi = ((BGScrollX - adjust) & 7) ^ 15;
       uint32_t ecx = ((BGScrollX - adjust) & 0x1f8) >> 2;

       for (i = TextDotX >> 3; i >= 0; i--) {
               bl = BG[ecx + edx];
               si = (uint16_t)BG[ecx + edx + 1] << 6;

               if (bl < 0x40) {
                       esi = &BGCHR8[si + ebp];
                       d = +1;
               } else if ((bl - 0x40) & 0x80) {
                       esi = &BGCHR8[si + 0x3f - ebp];
                       d = -1;
               } else if ((int8_t)bl >= 0x40) {
                       esi = &BGCHR8[si + ebp + 7];
                       d = -1;
               } else {
                       esi = &BGCHR8[si + 0x38 - ebp];
                       d = +1;
               }
	       if (ng) {
		       BG_DRAWLINE_LOOPY_NG(8);
	       } else {
		       BG_DRAWLINE_LOOPY(8);
	       }
               ecx += 2;
               ecx &= 0x7f;
       }
}

static void bg_drawline_loopx16(uint16_t BGTOP, uint32_t BGScrollX, uint32_t BGScrollY, int32_t adjust, int ng)
{
       uint16_t si;
       uint8_t dat, bl;
       int i, j, d;
       uint8_t *esi;
       uint32_t ebp = ((BGScrollY + VLINEBG - BG_VLINE) & 15) << 4;
       uint32_t edx = BGTOP + (((BGScrollY + VLINEBG - BG_VLINE) & 0x3f0) << 3);
       uint32_t edi = ((BGScrollX - adjust) & 15) ^ 15;
       uint32_t ecx = ((BGScrollX - adjust) & 0x3f0) >> 3;

       for (i = TextDotX >> 4; i >= 0; i--) {
		bl = BG[ecx + edx];
		si = BG[ecx + edx + 1] << 8;

		if (bl < 0x40) {
			esi = &BGCHR16[si + ebp];
			d = +1;
		} else if ((bl - 0x40) & 0x80) {
			esi = &BGCHR16[si + 0xff - ebp];
			d = -1;
		} else if ((int8_t)bl >= 0x40) {
			esi = &BGCHR16[si + ebp + 15];
			d = -1;
		} else {
			esi = &BGCHR16[si + 0xf0 - ebp];
			d = +1;
		}
		if (ng) {
			BG_DRAWLINE_LOOPY_NG(16);
		} else {
			BG_DRAWLINE_LOOPY(16);
		}
		ecx += 2;
		ecx &= 0x7f;
	}
}

static INLINE void BG_DrawLineMcr8(uint16_t BGTOP, uint32_t BGScrollX, uint32_t BGScrollY)
{
   bg_drawline_loopx8(BGTOP, BGScrollX, BGScrollY, BG_HAdjust, 0);
}

static INLINE void BG_DrawLineMcr16(uint16_t BGTOP, uint32_t BGScrollX, uint32_t BGScrollY)
{
	bg_drawline_loopx16(BGTOP, BGScrollX, BGScrollY, BG_HAdjust, 0);
}

static INLINE void
BG_DrawLineMcr8_ng(uint16_t BGTOP, uint32_t BGScrollX, uint32_t BGScrollY)
{
   bg_drawline_loopx8(BGTOP, BGScrollX, BGScrollY, BG_HAdjust, 1);
}

static INLINE void BG_DrawLineMcr16_ng(uint16_t BGTOP,
      uint32_t BGScrollX, uint32_t BGScrollY)
{
   bg_drawline_loopx16(BGTOP, BGScrollX, BGScrollY, 0, 1);
}

#ifdef SPRITE_VERIFY
/*
 * 検証用（既定では組み込まない）: 走査線ごと・優先度ごとに、一覧で描いた結果と元の総当たりで描いた結果を比べる。
 * 画面には元の処理の結果を残す。不一致の数は終了時に stderr へ出す。
 */
#include <stdio.h>
static unsigned long spr_v_calls, spr_v_hits, spr_v_set_bad, spr_v_buf_bad, spr_v_drew;
static uint16_t spr_v_line[1600], spr_v_pri[1600];
static uint8_t spr_v_tr[1040];
static uint16_t spr_v_line2[1600], spr_v_pri2[1600];
static uint8_t spr_v_tr2[1040];

static void Sprite_VerifyDraw(int pri, const uint32_t *line)
{
	SPRITECTRLTBL_T *sct = (SPRITECTRLTBL_T *)Sprite_Regs;
	uint32_t want[4] = { 0, 0, 0, 0 };
	int n, w;

	spr_v_calls++;
	for (n = 0; n < 128; n++) {
		uint32_t y;
		if ((sct[n].sprite_ply & 3) != pri)
			continue;
		y = sct[n].sprite_posy & 0x3ff;
		y -= VLINEBG;
		y += BG_VLINE;
		y = -y;
		y += 16;
		if (y <= 15)
			want[n >> 5] |= 1u << (n & 31);
	}
	for (w = 0; w < 4; w++) {
		if (want[w])
			spr_v_hits++;
		if (want[w] != (line[w] & Spr_PriMask[pri][w])) {
			if (spr_v_set_bad++ < 20)
				fprintf(stderr, "SPRITE_VERIFY set mismatch pri=%d w=%d want=%08x got=%08x VLINEBG=%u BG_VLINE=%d\n",
				        pri, w, want[w], line[w] & Spr_PriMask[pri][w], VLINEBG, BG_VLINE);
		}
	}

	memcpy(spr_v_line, BG_LineBuf, sizeof(spr_v_line));
	memcpy(spr_v_pri, BG_PriBuf, sizeof(spr_v_pri));
	memcpy(spr_v_tr, Text_TrFlag, sizeof(spr_v_tr));
	Sprite_DrawLineMcr(pri, line);
	memcpy(spr_v_line2, BG_LineBuf, sizeof(spr_v_line2));
	memcpy(spr_v_pri2, BG_PriBuf, sizeof(spr_v_pri2));
	memcpy(spr_v_tr2, Text_TrFlag, sizeof(spr_v_tr2));
	memcpy(BG_LineBuf, spr_v_line, sizeof(spr_v_line));
	memcpy(BG_PriBuf, spr_v_pri, sizeof(spr_v_pri));
	memcpy(Text_TrFlag, spr_v_tr, sizeof(spr_v_tr));
	Sprite_DrawLineMcr_Ref(pri);
	if (memcmp(spr_v_line, BG_LineBuf, sizeof(spr_v_line)))
		spr_v_drew++;
	if (memcmp(spr_v_line2, BG_LineBuf, sizeof(spr_v_line2)) || memcmp(spr_v_pri2, BG_PriBuf, sizeof(spr_v_pri2))
	    || memcmp(spr_v_tr2, Text_TrFlag, sizeof(spr_v_tr2))) {
		if (spr_v_buf_bad++ < 20)
			fprintf(stderr, "SPRITE_VERIFY buffer mismatch pri=%d VLINEBG=%u\n", pri, VLINEBG);
	}
}

static void __attribute__((destructor)) Sprite_VerifyReport(void)
{
	fprintf(stderr, "SPRITE_VERIFY calls=%lu words_with_sprites=%lu drew=%lu set_mismatch=%lu buffer_mismatch=%lu\n",
	        spr_v_calls, spr_v_hits, spr_v_drew, spr_v_set_bad, spr_v_buf_bad);
}
#define SPRITE_DRAW(pri, line)	Sprite_VerifyDraw((pri), (line))
#else
#define SPRITE_DRAW(pri, line)	Sprite_DrawLineMcr((pri), (line))
#endif

void FASTCALL BG_DrawLine(int opaq, int gd)
{
	int i;
	const uint32_t *line;
	void (*func8)(uint16_t, uint32_t, uint32_t), (*func16)(uint16_t, uint32_t, uint32_t);

	if (opaq)
   {
		for (i = 16; i < TextDotX + 16; ++i)
      {
			BG_LineBuf[i] = TextPal[0];
			BG_PriBuf[i] = 0xffff;
		}
	}
   else
   {
		for (i = 16; i < TextDotX + 16; ++i)
			BG_PriBuf[i] = 0xffff;
	}

	func8 = (gd)? BG_DrawLineMcr8 : BG_DrawLineMcr8_ng;
	func16 = (gd)? BG_DrawLineMcr16 : BG_DrawLineMcr16_ng;

	line = Sprite_LineMask();

	SPRITE_DRAW(1, line);
	if ((BG_Regs[9] & 8) && (BG_CHRSIZE == 8)) /* BG1 on */
		(*func8)(BG_BG1TOP, BG1ScrollX, BG1ScrollY);
	SPRITE_DRAW(2, line);
	if (BG_Regs[9] & 1)
   { /* BG0 on */
		if (BG_CHRSIZE == 8)
			(*func8)(BG_BG0TOP, BG0ScrollX, BG0ScrollY);
      else
			(*func16)(BG_BG0TOP, BG0ScrollX, BG0ScrollY);
	}
	SPRITE_DRAW(3, line);
}
