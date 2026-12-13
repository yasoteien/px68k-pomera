// This file was modified for px68k-pomera by yasoteien (2026-12).
// With PX68K_POMERA, OPM synthesis runs on a separate thread (CPU1) and is added to the
// PCM buffer by OPM_Settle(); X68FMTHREAD=0 keeps synthesis on the core thread.
// See the section on modifications to the core in pomera/MANUAL.md for details.

extern "C" {

#include "common.h"
#include "winx68k.h"
#include "dswin.h"
#include "prop.h"
#include "mfp.h"
#include "adpcm.h"
#include "mercury.h"
#include "fdc.h"
#include "fmg_wrap.h"

#include "opm.h"
#include "opna.h"
void px68k_log_warn(const char *msg); /* libretro.c */
};

/* Pomera 用: FM 音源（OPM）の合成を CPU1 の別スレッドで行う。
 * 計算側の opm は、レジスタ・タイマー・状態の読み出し・割り込みをこれまでどおり受け持ち、Mix だけを呼ばない。
 * 合成側の OPM（sopm）は、計算側と同じ順で「レジスタの書き込み」「Mix の 1 回（サンプル数）」「音量」「リセット」
 * 「CSM のキーオン」をコマンドキューで受け取り、Mix と同じ区切りで MixRaw を呼んで、足す前の値をためる。
 * 計算側は PCM を取り出す前（raudio_callback）に OPM_Settle() で、ためた値を ADPCM 入りの PCM に
 * Mix と同じ式（StoreSample）で足す。区切り・順序・飽和の順を変えないので、出力は同期の時と同じになる。
 * 環境変数 X68FMTHREAD=0 で、これまでどおり計算側で合成する。セーブステートは合成側の状態を持たない
 * （Pomera のフロントエンドはセーブステートを使わない） */
#if defined(PX68K_POMERA)
#define FMQ_THREAD 1
#endif
#ifdef FMQ_THREAD
static void fmq_push(uint8_t type, uint8_t reg, int32_t val);
static int fmq_on;
enum { FMQ_WRITE, FMQ_MIX, FMQ_VOL, FMQ_RESET, FMQ_CSM };
#endif

class MyOPM : public FM::OPM
{
public:
	MyOPM();
	virtual ~MyOPM() {}
	void WriteIO(uint32_t adr, uint8_t data);
	void Count2(uint32_t clock);

private:
	virtual void Intr(bool);
	virtual void TimerA();

public:
	int CurReg;
	uint32_t CurCount;

	int StateAction(StateMem *sm, int load, int data_only);
};


MyOPM::MyOPM()
{
	CurReg = 0;
}

int MyOPM::StateAction(StateMem *sm, int load, int data_only)
{
	SFORMAT StateRegs[] =
	{
		SFVARN(CurReg, "CurReg"),
		SFVARN(CurCount, "CurCount"),

		SFEND
	};

	int ret = PX68KSS_StateAction(sm, load, data_only, StateRegs, "MYOPM", false);
	ret &= FM::OPM::StateAction(sm, load, data_only);

	return(1);
}

void MyOPM::WriteIO(uint32_t adr, uint8_t data)
{
	if( adr&1 )
	{
		if ( CurReg==0x1b ) {
			::ADPCM_SetClock((data>>5)&4);
			::FDC_SetForceReady((data>>6)&1);
		}
		SetReg((int)CurReg, (int)data);
#ifdef FMQ_THREAD
		if (fmq_on) fmq_push(FMQ_WRITE, (uint8_t)CurReg, data);
#endif
	}
	else
		CurReg = (int)data;
}

void MyOPM::Intr(bool f)
{
	if ( f ) ::MFP_Int(12);
}

/* タイマー A がオーバーフローした時（Count の中）。CSM のキーオンを、合成側にも同じ位置で起こす */
void MyOPM::TimerA()
{
	CSMKey();
#ifdef FMQ_THREAD
	if (fmq_on) fmq_push(FMQ_CSM, 0, 0);
#endif
}

void MyOPM::Count2(uint32_t clock)
{
	CurCount += clock;
	Count(CurCount/10);
	CurCount %= 10;
}

static MyOPM* opm = NULL;

#ifdef FMQ_THREAD
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* 合成側。割り込みは計算側だけが出す */
class SynthOPM : public FM::OPM
{
private:
	virtual void Intr(bool) {}
};
static SynthOPM *sopm;

struct FmqCmd { uint8_t type; uint8_t reg; int32_t val; };
#define FMQ_SIZE     65536 /* コマンドキュー（2 の累乗） */
#define FMRAW_FRAMES 65536 /* 合成した値のリングバッファ（ステレオのサンプル数、2 の累乗） */
static FmqCmd fmq[FMQ_SIZE];
static uint32_t fmq_head, fmq_tail;      /* head は計算側、tail は合成側が進める */
static int32_t fmraw[FMRAW_FRAMES * 2], fmtmp[FMRAW_FRAMES * 2];
static uint32_t fm_produced;              /* 合成し終えたサンプル数（合成側が進める） */
static uint32_t fm_requested, fm_settled; /* 要求した数・PCM に足し終えた数（計算側） */
static uint8_t *fm_settle_ptr, *fm_pbsp, *fm_pbep;
static volatile int fmq_quit;
static pthread_t fmq_th;
static long fmq_full_waits, fm_settle_waits, fm_cmds, fm_settle_slow;

static inline void fm_relax(void)
{
#if defined(__arm__) || defined(__aarch64__)
	__asm__ volatile("yield" ::: "memory");
#else
	sched_yield();
#endif
}

static void fmq_push(uint8_t type, uint8_t reg, int32_t val)
{
	uint32_t h = fmq_head;
	if (h - __atomic_load_n(&fmq_tail, __ATOMIC_ACQUIRE) >= FMQ_SIZE) {
		fmq_full_waits++; /* キューが満杯: 合成側が空けるまで待つ（合成側は止まらずに読み進めている） */
		while (h - __atomic_load_n(&fmq_tail, __ATOMIC_ACQUIRE) >= FMQ_SIZE) fm_relax();
	}
	FmqCmd &c = fmq[h & (FMQ_SIZE - 1)];
	c.type = type; c.reg = reg; c.val = val;
	__atomic_store_n(&fmq_head, h + 1, __ATOMIC_RELEASE);
	fm_cmds++;
}

static void *fmq_main(void *)
{
	cpu_set_t set; CPU_ZERO(&set); CPU_SET(1, &set);
	pthread_setaffinity_np(pthread_self(), sizeof set, &set);
	/* フロントエンドの音声スレッド（CPU1、SCHED_FIFO 40）より低くする。音声の出力を合成より先に動かし、
	 * ALSA への書き込みを遅らせない。音声スレッドは ALSA の書き込み・出力先が null の時の待ち・バッファ不足の待ちで
	 * 必ず眠るので、合成は CPU1 の残りの時間で動ける（Pomera は RT の制限が無効なので、音声スレッドが回り続けると
	 * 合成が止まる）。CPU2 は描画と MIDI のスレッドが使うので置かない。失敗しても続ける */
	struct sched_param sp; sp.sched_priority = 35;
	pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
	uint32_t t = fmq_tail;
	while (!fmq_quit) {
		uint32_t h = __atomic_load_n(&fmq_head, __ATOMIC_ACQUIRE);
		if (t == h) { struct timespec ts = { 0, 100000 }; nanosleep(&ts, NULL); continue; }
		for (; t != h; t++) {
			const FmqCmd &c = fmq[t & (FMQ_SIZE - 1)];
			switch (c.type) {
			case FMQ_WRITE: sopm->SetReg(c.reg, (uint32_t)c.val); break;
			case FMQ_VOL:   sopm->SetVolume(c.val); break;
			case FMQ_RESET: sopm->Reset(); break;
			case FMQ_CSM:   sopm->CSMKey(); break;
			case FMQ_MIX: {
				int n = c.val;
				sopm->MixRaw(fmtmp, n);
				uint32_t p = fm_produced;
				for (int i = 0; i < n; i++, p++) {
					int32_t *r = &fmraw[(p & (FMRAW_FRAMES - 1)) * 2];
					r[0] = fmtmp[2 * i]; r[1] = fmtmp[2 * i + 1];
				}
				__atomic_store_n(&fm_produced, p, __ATOMIC_RELEASE);
				break;
			}
			}
			__atomic_store_n(&fmq_tail, t + 1, __ATOMIC_RELEASE);
		}
	}
	return NULL;
}

static void fmq_report(void)
{
	fprintf(stderr, "[fm] thread cmds=%ld samples=%u settle_waits=%ld settle_slow=%ld queue_full=%ld\n", fm_cmds, fm_settled, fm_settle_waits, fm_settle_slow, fmq_full_waits);
}

static void fmq_start(int clock)
{
	const char *e = getenv("X68FMTHREAD");
	if (e && !strcmp(e, "0")) return;
	sopm = new SynthOPM();
	if (!sopm || !sopm->Init(clock, 44100)) { delete sopm; sopm = NULL; return; }
	fmq_head = fmq_tail = 0; fm_produced = fm_requested = fm_settled = 0;
	fm_settle_ptr = NULL; fmq_quit = 0; fmq_full_waits = fm_settle_waits = fm_cmds = fm_settle_slow = 0;
	if (pthread_create(&fmq_th, NULL, fmq_main, NULL) != 0) { delete sopm; sopm = NULL; return; }
	fmq_on = 1;
	if (getenv("X68FMSTAT")) atexit(fmq_report); /* 試験用: 終了時に統計を出す（フロントエンドは retro_deinit を呼ばないため） */
}

static void fmq_stop(void)
{
	if (!fmq_on) return;
	fmq_quit = 1;
	pthread_join(fmq_th, NULL);
	delete sopm; sopm = NULL;
	fmq_on = 0;
}
#endif

/* 合成側でためた値を、PCM のリングバッファへ足す（PCM を取り出す前に呼ぶ）。合成側が追いつくまで待つ */
void OPM_Settle(void)
{
#ifdef FMQ_THREAD
	if (!fmq_on) return;
	uint32_t need = fm_requested;
	if (need == fm_settled) return;
	uint32_t avail = __atomic_load_n(&fm_produced, __ATOMIC_ACQUIRE);
	if ((int32_t)(avail - need) < 0) {
		/* 合成側が追いつくまで待つ。FM を足さずに進めると出力が同期の時と変わり、音が欠けるので、上限は設けない。
		 * 100ms を超えた時は回数を数え（settle_slow）、初回だけログに出す */
		struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
		int slow = 0;
		fm_settle_waits++;
		for (long spin = 1; (int32_t)((avail = __atomic_load_n(&fm_produced, __ATOMIC_ACQUIRE)) - need) < 0; spin++) {
			fm_relax();
			if (!slow && !(spin & 1023)) {
				clock_gettime(CLOCK_MONOTONIC, &t1);
				if ((t1.tv_sec - t0.tv_sec) * 1000000000L + (t1.tv_nsec - t0.tv_nsec) > 100000000L) {
					slow = 1;
					if (fm_settle_slow++ == 0)
						px68k_log_warn("[fm] FM 音源の合成が 100ms 以上遅れている（合成のスレッドが動けていない）\n");
				}
			}
		}
	}
	int16_t *d = (int16_t *)fm_settle_ptr;
	for (uint32_t i = fm_settled; i != need; i++) {
		if ((uint8_t *)d >= fm_pbep) d = (int16_t *)fm_pbsp;
		static const int32_t zero[2] = { 0, 0 };
		const int32_t *r = (int32_t)(i - avail) < 0 ? &fmraw[(i & (FMRAW_FRAMES - 1)) * 2] : zero;
		/* OPM::Mix の StoreSample と同じ式 */
		int v0 = d[0] + r[0], v1 = d[1] + r[1];
		d[0] = (int16_t)(v0 > 0x7fff ? 0x7fff : (v0 < -0x8000 ? -0x8000 : v0));
		d[1] = (int16_t)(v1 > 0x7fff ? 0x7fff : (v1 < -0x8000 ? -0x8000 : v1));
		d += 2;
	}
	fm_settled = need;
	fm_settle_ptr = (uint8_t *)d;
#endif
}

int OPM_StateAction(StateMem *sm, int load, int data_only)
{
	if (opm)
		return opm->StateAction(sm, load, data_only);

	return 1;
}

int OPM_Init(int clock)
{
	opm = new MyOPM();
	if ( !opm ) return 0;
	if ( !opm->Init(clock, 44100) ) {
		delete opm;
		opm = NULL;
		return 0;
	}
#ifdef FMQ_THREAD
	fmq_start(clock);
#endif
	return 1;
}


void OPM_Cleanup(void)
{
#ifdef FMQ_THREAD
	fmq_stop();
#endif
	delete opm;
	opm = NULL;
}

void OPM_Reset(void)
{
	if ( opm ) opm->Reset();
#ifdef FMQ_THREAD
	if (fmq_on) fmq_push(FMQ_RESET, 0, 0);
#endif
}


uint8_t FASTCALL OPM_Read(void)
{
	if ( opm ) return opm->ReadStatus();
	return 0;
}


void FASTCALL OPM_Write(uint32_t adr, uint8_t data)
{
	if ( opm ) opm->WriteIO(adr, data);
}


void OPM_Update(int16_t *buffer, int length, uint8_t *pbsp, uint8_t *pbep)
{
#ifdef FMQ_THREAD
	if (fmq_on) {
		/* 合成は合成側で行う。足す位置（PCM のリングバッファ上の位置）は計算側で覚え、OPM_Settle() で足す */
		if (fm_requested - fm_settled + (uint32_t)length > FMRAW_FRAMES / 2)
			OPM_Settle();
		if (fm_requested == fm_settled)
			fm_settle_ptr = (uint8_t *)buffer;
		fm_pbsp = pbsp; fm_pbep = pbep;
		fmq_push(FMQ_MIX, 0, length);
		fm_requested += (uint32_t)length;
		return;
	}
#endif
	if ( opm ) opm->Mix((int16_t*)buffer, length, pbsp, pbep);
}


void FASTCALL OPM_Timer(uint32_t step)
{
	if ( opm ) opm->Count2(step);
}


void OPM_SetVolume(uint8_t vol)
{
	int v = (vol)?((16-vol)*4):192;		// ���Τ��餤���ʤ�
	if ( opm ) opm->SetVolume(-v);
#ifdef FMQ_THREAD
	if (fmq_on) fmq_push(FMQ_VOL, 0, -v);
#endif
}


// ----------------------------------------------------------
// ---------------------------- YMF288 (�����Ǥޏ������ꏢ�)
// ----------------------------------------------------------
// TODO : ROMEO��288��á����

class YMF288 : public FM::Y288
{
public:
	YMF288();
	virtual ~YMF288() {}
	void WriteIO(uint32_t adr, uint8_t data);
	uint8_t ReadIO(uint32_t adr);
	void Count2(uint32_t clock);
	void SetInt(int f) { IntrFlag = f; };
private:
	virtual void Intr(bool);
	int CurReg[2];
	uint32_t CurCount;
	int IntrFlag;
};

YMF288::YMF288()
{
	CurReg[0] = 0;
	CurReg[1] = 0;
	IntrFlag = 0;
}

void YMF288::WriteIO(uint32_t adr, uint8_t data)
{
	if( adr&1 )
		SetReg(((adr&2)?(CurReg[1]+0x100):CurReg[0]), (int)data);
   else
		CurReg[(adr>>1)&1] = (int)data;
}


uint8_t YMF288::ReadIO(uint32_t adr)
{
	if ( adr&1 )
		return GetReg(((adr&2)?(CurReg[1]+0x100):CurReg[0]));
   return ((adr)?(ReadStatusEx()):(ReadStatus()));
}

void YMF288::Intr(bool f)
{
   if ( (f)&&(IntrFlag) )
      ::Mcry_Int();
}


void YMF288::Count2(uint32_t clock)
{
	CurCount += clock;
	Count(CurCount/10);
	CurCount %= 10;
}

static YMF288* ymf288a = NULL;
static YMF288* ymf288b = NULL;

int M288_Init(int clock, const char* path)
{
	ymf288a = new YMF288();
	ymf288b = new YMF288();
	if ( (!ymf288a)||(!ymf288b) )
      goto error;
   if ( (!ymf288a->Init(clock, 44100, path))||(!ymf288b->Init(clock, 44100, path)) )
      goto error;
	ymf288a->SetInt(1);
	ymf288b->SetInt(0);
	return 1;

error:
   M288_Cleanup();
   return 0;
}


void M288_Cleanup(void)
{
	delete ymf288a;
	delete ymf288b;
	ymf288a = ymf288b = NULL;
}

void M288_Reset(void)
{
	if ( ymf288a ) ymf288a->Reset();
	if ( ymf288b ) ymf288b->Reset();
}


uint8_t FASTCALL M288_Read(uint16_t adr)
{
	if ( adr<=3 )
   {
		if ( ymf288a )
			return ymf288a->ReadIO(adr);
	}
   else
   {
		if ( ymf288b )
			return ymf288b->ReadIO(adr&3);
	}
   return 0;
}


void FASTCALL M288_Write(uint32_t adr, uint8_t data)
{
	if ( adr<=3 )
   {
      if ( ymf288a )
         ymf288a->WriteIO(adr, data);
	}
   else
   {
		if ( ymf288b )
         ymf288b->WriteIO(adr&3, data);
	}
}


void M288_Update(int16_t *buffer, size_t length)
{
	if ( ymf288a ) ymf288a->Mix((int16_t*)buffer, length);
	if ( ymf288b ) ymf288b->Mix((int16_t*)buffer, length);
}


void FASTCALL M288_Timer(uint32_t step)
{
	if ( ymf288a ) ymf288a->Count2(step);
	if ( ymf288b ) ymf288b->Count2(step);
}


void M288_SetVolume(uint8_t vol)
{
	int v1 = (vol)?((16-vol)*4-24):192;		// ���Τ��餤���ʤ�
	int v2 = (vol)?((16-vol)*4):192;		// �����������
	if ( ymf288a ) {
		ymf288a->SetVolumeFM(-v1);
		ymf288a->SetVolumePSG(-v2);
	}
	if ( ymf288b ) {
		ymf288b->SetVolumeFM(-v1);
		ymf288b->SetVolumePSG(-v2);
	}
}
