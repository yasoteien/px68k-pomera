/*
 *  SASI.C - Shugart Associates System Interface (SASI HDD)
 */
/*
 * This file was modified for px68k-pomera by yasoteien (2026-12).
 * With PX68K_POMERA, keeps the HDD image open instead of opening it for every sector,
 * and adds SASI_CloseImages().
 * See the section on modifications to the core in pomera/MANUAL.md for details.
 */

#include "common.h"
#include "../libretro/dosio.h"
#include "prop.h"
#include "status.h"
#include "../m68000/m68000.h"
#include "ioc.h"
#include "sasi.h"
#include "irqh.h"

static uint8_t SASI_Buf[256];
static uint8_t SASI_Phase        = 0;
static uint32_t SASI_Sector      = 0;
static uint32_t SASI_Blocks      = 0;
static uint8_t SASI_Cmd[6];
static uint8_t SASI_CmdPtr       = 0;
static uint16_t SASI_Device      = 0;
static uint8_t SASI_Unit         = 0;
static int16_t SASI_BufPtr       = 0;
static uint8_t SASI_RW           = 0;
static uint8_t SASI_Stat         = 0;
static uint8_t SASI_Error        = 0;
static uint8_t SASI_SenseStatBuf[4];
static uint8_t SASI_SenseStatPtr = 0;

int SASI_IsAccessing = 0;
/*
 * ゲストが HDD へ書き込んだかどうか (WebX68k向け)。
 * SASI_IsAccessing は読み書き両方で立ちフレームごとにクリアされるが、こちらは
 * 「前回ホストが保存してから書き込みがあったか」なので自動クリアしない。
 */
int SASI_Dirty = 0;

/*
 * 調査用(2026-09-04、docs/STORAGE-SCSI.md参照): x68k/scsi.cのSCSI_HandleRequestHeader
 * 側に足した調査用ログ・独立カウンタと同じ趣旨のものをSASI側にも足す。
 * 「SASI(成功する側)が、同じ場面(2クラスタ目の確保)で実際にどのセクタを読み書き
 * しているか」を、SCSI側と同じ形式で突き合わせるために使う。
 *
 * SASIは実機同様のレジスタ/フェーズ遷移プロトコルであり、SCSI側のような
 * 「26バイト要求ヘッダ」単位ではなく「256バイトセクタ」単位(SASI_Blocksが
 * 1減るたび)で1件とみなす。ログはlog_cb経由(NULLチェック必須、log_cbへ
 * NULLを渡すと落ちる既知の罠があるため必ずガードする)。加えてlog_cbを
 * 一切通さない独立カウンタも積む(「ログが途絶えた=止まった」の誤読を
 * 過去に複数回踏んでいるため、ログ非依存の裏取り経路を必ず用意する)。
 * どちらも挙動そのものには一切影響しない(読み取り専用の観測)。
 */
unsigned int SASIReqTotalCount = 0;		/* SASI_CheckCmdが呼ばれた総回数(コマンド単位) */
unsigned int SASIReadCount = 0;		/* 256バイトセクタの読み出し完了回数 */
unsigned int SASILastReadLba = 0xffffffff;	/* 直近に読み終えた256バイトセクタのLBA */
unsigned int SASIWriteCount = 0;		/* 256バイトセクタの書き込み完了回数 */
unsigned int SASILastWriteLba = 0xffffffff;	/* 直近に書き終えた256バイトセクタのLBA */

/*
 * 調査用(2026-09-04、実行トレース): x68k/mem_wrap.c 側の実行トレースを立ち上げる。
 * SCSI側(x68k/scsi.c)の論理セクタ54(端数、書き戻しが出ない)に対応する、
 * SASI側の「端数」256バイトセクタの読み出しを処理し終えた瞬間にトリガする。
 *
 * 値は試験片(scripts/_gen-sasi-multi.mts で作ったSASIイメージにSRC2.DAT(1500バイト)/
 * DST2.DAT(1500バイト、別パターン)を置き、copy c:\src2.dat c:\dst2.dat を実行)に
 * 固定してある。2026-09-04の実測(このイメージそのもので[SASI-READ]/[SASI-WRITE]の
 * 生ログを確認): 新DST2.DATのデータ領域はSASI論理セクタ732〜737の6セクタ(1500バイト、
 * 256バイト×6=1536バイトの中に収まる)。732〜735は1クラスタ分(1024バイト)の
 * 整列済みセクタで、736がその続きの2クラスタ目の先頭(整列済み、SCSI側の論理セクタ53に
 * 相当)、737がファイル末尾を含む「端数」セクタ(256バイトのうち実データは220バイトのみ、
 * SCSI側の論理セクタ54に相当)。738・739はファイルの実データ範囲を超えており
 * 読み出しはされるが元々書く必要が無いセクタなので、SCSI側の「端数」とは別物であり
 * トリガには使わない。737は実測でREAD後にWRITEもされている(成功する側)。
 */
static const uint32_t WEBX68K_SASI_TRACE_TRIGGER_LBA = 737;
extern void webx68k_trace_start(const char *tag);
/* 2026-09-04: [SASI-READ]/[SASI-WRITE]はセクタごとの調査用ログのため、
 * scsi.c側のSCSIVerboseLogと同じホスト設定(webx68k_scsi_verbose_log、
 * 既定0=出さない)で一括オフにする。SASIReadCount/SASIWriteCount等の
 * log_cbを介さないカウンタには一切影響しない。sasi.cにはscsi.cのような
 * 毎フレームのホスト設定キャッシュが無いため、ここでは(呼び出し頻度も
 * セクタ単位でscsi.cのSPCポーリングほど密ではないため)直接呼ぶ。 */
extern int webx68k_scsi_verbose_log(void);

int SASI_StateAction(StateMem *sm, int load, int data_only)
{
	SFORMAT StateRegs[] = 
	{
		SFARRAY(SASI_Cmd, 6),
		SFARRAY(SASI_Buf, 256),
		SFVAR(SASI_Phase),
		SFVAR(SASI_Sector),
		SFVAR(SASI_Blocks),
		SFVAR(SASI_CmdPtr),
		SFVAR(SASI_Device),
		SFVAR(SASI_Unit),
		SFVAR(SASI_BufPtr),
		SFVAR(SASI_RW),
		SFVAR(SASI_Stat),
		SFVAR(SASI_Error),
		SFARRAY(SASI_SenseStatBuf, 4),
		SFVAR(SASI_SenseStatPtr),

		SFEND
	};

	int ret = PX68KSS_StateAction(sm, load, data_only, StateRegs, "X68K_SASI", false);

	/* ステートの読み込みの後は、開いている HDD のイメージを閉じ（書いた分は SD へ）、
	 * 次のアクセスで Config.HDImage から開き直す */
	if (load)
		SASI_CloseImages();

	return ret;
}

int SASI_IsReady(void)
{
	if ( (SASI_Phase==2)||(SASI_Phase==3)||(SASI_Phase==9) )
		return 1;
	return 0;
}

static uint32_t FASTCALL SASI_Int(uint8_t irq)
{
	IRQH_IRQCallBack(irq);
	if (irq==1)
		return ((uint32_t)IOC_IntVect+2);
	return -1;
}

void SASI_Init(void)
{
	SASI_CloseImages();   /* リセット: 次のアクセスで開き直す */
	SASI_Phase = 0;
	SASI_Sector = 0;
	SASI_Blocks = 0;
	SASI_CmdPtr = 0;
	SASI_Device = 0;
	SASI_Unit = 0;
	SASI_BufPtr = 0;
	SASI_RW = 0;
	SASI_Stat = 0;
	SASI_Error = 0;
	SASI_SenseStatPtr = 0;
}

#ifdef PX68K_POMERA
/*
 * Pomera 用: HDD のイメージを開いたままにする（2026-12-13）。
 *
 * 元の形（下の #else）は 256 バイトのセクタごとに file_open → seek → read/write → close
 * をしていた。file_open の実体は libretro の VFS（stdio、fopen "r+b"）で、1 セクタごとに
 * stat・openat・lseek・read（4KB）・close などのシステムコールが続く。
 * ここでは、開いた fd とそのパスの写しを持ち、セクタごとに pread・pwrite を 1 回だけ呼ぶ。
 *
 * 書き込みの届き方: pwrite はセクタごとにすぐカーネル（ページキャッシュ）まで届く。
 * 元の形も毎セクタ close していたので、ここまでは同じ（エミュレータが落ちても失われない）。
 * SD まで届くのは、カーネルの書き戻し（Pomera では dirty_expire 30 秒＋writeback 5 秒）か、
 * fd を閉じる時（イメージの差し替え・取り外し・リセット・ステートの読み込み）と
 * プロセスの終了時の fdatasync。元の形も fsync はしていなかった。
 * 書き込みのたびの fdatasync はしない。Pomera の SD では 1 回 5〜22ms（最大 900ms）かかり、
 * 計算のスレッドで呼ぶと 1 コマの持ち時間（13.7〜18ms）を超えるため。
 *
 * 開けない時の扱いは元の形と同じ: 空のパス・無いファイル・ディレクトリは開けない（読みは
 * 0 埋めで -1、書きは -1）。開けなかった事は覚えず、次のセクタで開き直す。読み書きで
 * 開けなければ読み取りだけで開く（書きは 0 を返す）。EOF を越える読みは 0（読めた分は
 * バッファに残る）、EOF を越える書きはファイルを伸ばす。
 * 元の形と違う点: 同じパスのままファイルを別の物に置き換えられた時（rename など）は、
 * 開いている古いファイルを読み続ける（閉じて開き直すまで）。
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static int  sasi_fd = -1;             /* 開いている HDD のイメージ（1 つだけ持つ） */
static char sasi_fd_path[MAX_PATH];   /* sasi_fd を開いた時のパス（Config.HDImage と照らす） */
static int  sasi_fd_dirty = 0;        /* 最後の fdatasync の後に書いたか */
static int  sasi_atexit_done = 0;

static void sasi_sync_at_exit(void)
{
	/* 終了時: 書いた分を SD へ届ける。閉じない（計算のスレッドがまだ動いている事があるため。
	 * 閉じるのはプロセスの終了に任せる） */
	if (sasi_fd >= 0 && sasi_fd_dirty)
	{
		fdatasync(sasi_fd);
		sasi_fd_dirty = 0;
	}
}

void SASI_CloseImages(void)
{
	if (sasi_fd < 0)
		return;
	if (sasi_fd_dirty)
		fdatasync(sasi_fd);
	close(sasi_fd);
	sasi_fd          = -1;
	sasi_fd_path[0]  = '\0';
	sasi_fd_dirty    = 0;
}

/* 今のコマンドの HDD のイメージの fd を返す。開けなければ -1（覚えない） */
static int sasi_image_fd(void)
{
	unsigned n = (unsigned)SASI_Device * 2 + SASI_Unit;
	const char *path;
	struct stat st;
	int fd;

	if (n >= sizeof(Config.HDImage) / sizeof(Config.HDImage[0]))
		return -1;   /* 元の形は表の外を読んでいた。ここでは開けない扱いにする */
	path = Config.HDImage[n];
	if (sasi_fd >= 0 && strcmp(sasi_fd_path, path) == 0)
		return sasi_fd;
	SASI_CloseImages();
	if (!path[0] || strlen(path) >= sizeof(sasi_fd_path))
		return -1;
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) != 0 || S_ISDIR(st.st_mode))
	{
		close(fd);
		return -1;
	}
	sasi_fd = fd;
	strcpy(sasi_fd_path, path);
	sasi_fd_dirty = 0;
	if (!sasi_atexit_done)
	{
		sasi_atexit_done = 1;
		atexit(sasi_sync_at_exit);
	}
	return fd;
}

static int16_t SASI_Seek(void)
{
	off_t off = (off_t)SASI_Sector << 8;
	size_t got = 0;
	int fd;

	memset(SASI_Buf, 0, 256);
	if ((fd = sasi_image_fd()) < 0)
		return -1;
	while (got < 256)
	{
		ssize_t r = pread(fd, SASI_Buf + got, 256 - got, off + got);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return 0;   /* EOF を越えた・読めない */
		got += (size_t)r;
	}
	return 1;
}

static int16_t SASI_Flush(void)
{
	off_t off = (off_t)SASI_Sector << 8;
	size_t put = 0;
	int fd;

	if ((fd = sasi_image_fd()) < 0)
		return -1;
	while (put < 256)
	{
		ssize_t r = pwrite(fd, SASI_Buf + put, 256 - put, off + put);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return 0;   /* 読み取りだけで開いた・空きが無い */
		put += (size_t)r;
		sasi_fd_dirty = 1;
	}
	return 1;
}

#else /* !PX68K_POMERA */

void SASI_CloseImages(void) { }

static int16_t SASI_Seek(void)
{
	void *fp;

	memset(SASI_Buf, 0, 256);
	if (!(fp = file_open(Config.HDImage[SASI_Device*2+SASI_Unit])))
	{
		memset(SASI_Buf, 0, 256);
		return -1;
	}
	if (file_seek(fp, SASI_Sector<<8, FSEEK_SET)!=(SASI_Sector<<8)) 
		goto error;
	if (file_lread(fp, SASI_Buf, 256)!=256)
		goto error;
	file_close(fp);

	return 1;

error:
	file_close(fp);
	return 0;
}

static int16_t SASI_Flush(void)
{
	void *fp = file_open(Config.HDImage[SASI_Device*2+SASI_Unit]);
	if (!fp) return -1;
	if (file_seek(fp, SASI_Sector<<8, FSEEK_SET)!=(SASI_Sector<<8))
		goto error;
	if (file_lwrite(fp, SASI_Buf, 256)!=256)
		goto error;
	file_close(fp);

	return 1;

error:
	file_close(fp);
	return 0;
}
#endif /* PX68K_POMERA */

uint8_t FASTCALL SASI_Read(uint32_t adr)
{
	uint8_t ret = 0;
	int16_t result;

	if (adr==0xe96003)
	{
		if (SASI_Phase)
			ret |= 2;		/* Busy */
		if (SASI_Phase>1)
			ret |= 1;		/* Req  */
		if (SASI_Phase==2)
			ret |= 8;		/* C/D  */
		if ((SASI_Phase==3)&&(SASI_RW))	/* SASI_RW=1:Read */
			ret |= 4;		/* I/O */
		if (SASI_Phase==9)		/* Phase=9:SenseStatus中 */
			ret |= 4;		/* I/O */
		if ((SASI_Phase==4)||(SASI_Phase==5))
			ret |= 0x0c;		/* I/O & C/D */
		if (SASI_Phase==5)
			ret |= 0x10;		/* MSG */
	}
	else if (adr ==0xe96001)
	{
		if ((SASI_Phase==3)&&(SASI_RW))
		{
			SASI_IsAccessing = 1;
			ret = SASI_Buf[SASI_BufPtr++];
			if (SASI_BufPtr==256)
			{
				SASI_Blocks--;
				/* 調査用(2026-09-04): 256バイトセクタ1件ぶんの読み出しが
				 * 完了した瞬間。SASI_SectorはSASI_Sector++より前、
				 * SASI_BufはSASI_Seek()で上書きされる前なので、
				 * 「今読み終えたセクタ」の内容をそのまま観測できる。 */
				SASIReadCount++;
				SASILastReadLba = SASI_Sector;
				if (SASI_Sector == WEBX68K_SASI_TRACE_TRIGGER_LBA)
					webx68k_trace_start("SASI");
				if (log_cb && webx68k_scsi_verbose_log())
					log_cb(RETRO_LOG_INFO,
						"[SASI-READ] lba=%u blocks_left=%u"
						" buf[0..15]=%02x %02x %02x %02x %02x %02x %02x %02x"
						" %02x %02x %02x %02x %02x %02x %02x %02x\n",
						(unsigned)SASI_Sector, (unsigned)SASI_Blocks,
						SASI_Buf[0], SASI_Buf[1], SASI_Buf[2], SASI_Buf[3],
						SASI_Buf[4], SASI_Buf[5], SASI_Buf[6], SASI_Buf[7],
						SASI_Buf[8], SASI_Buf[9], SASI_Buf[10], SASI_Buf[11],
						SASI_Buf[12], SASI_Buf[13], SASI_Buf[14], SASI_Buf[15]);
				if (SASI_Blocks)
				{
					SASI_Sector++;
					SASI_BufPtr = 0;
					result = SASI_Seek();
					if (!result)
					{
						SASI_Error = 0x0f;
						SASI_Phase++;
					}
				}
				else
					SASI_Phase++;
			}
		}
		else if (SASI_Phase==4) /* Status Phase */
		{
			if (SASI_Error)
				ret = 0x02;
			else
				ret = SASI_Stat;
			SASI_Phase++;
		}
		else if (SASI_Phase==5) /* MessagePhase */
			SASI_Phase = 0;		/* Just return 0. Return to BusFree */
		else if (SASI_Phase==9)	/* DataPhase(SenseStatExclusive) */
		{
			ret = SASI_SenseStatBuf[SASI_SenseStatPtr++];
			if (SASI_SenseStatPtr==4)
			{
				SASI_Error = 0;
				SASI_Phase = 4;	/* StatusPhaseへ */
			}
		}
		if (SASI_Phase==4)
		{
			IOC_IntStat|=0x10;
			if (IOC_IntStat&8) IRQH_Int(1, &SASI_Int);
		}
	}

	StatBar_HDD((SASI_Phase)?2:0);

	return ret;
}

/* Check the command. To be honest, the description in InsideX68k is not enough ^^;.
* As for what is not described,
* - C2h (initialization?). No parameters other than Unit. Write 10 pieces of data in DataPhase.
* - 06h (format?). Logical block specified (specified every 21h). 6 is specified for the number of blocks.
*/
static void SASI_CheckCmd(void)
{
	int16_t result;
	SASI_Unit = (SASI_Cmd[1]>>5) & 1;

	/* 調査用(2026-09-04): log_cbを一切通さない独立カウンタ。コマンド単位(6バイト
	 * コマンドを1回受理するたび)でインクリメントする。SCSI側のSCSIReqTotalCountと
	 * 同じ「本当に要求が来なくなったか」を確かめるための裏取り用途。 */
	SASIReqTotalCount++;

	switch(SASI_Cmd[0])
   {
      case 0x00:					/* Test Drive Ready */
         if (Config.HDImage[SASI_Device*2+SASI_Unit][0])
            SASI_Stat = 0;
         else
         {
            SASI_Stat = 0x02;
            SASI_Error = 0x7f;
         }
         SASI_Phase += 2;
         break;
      case 0x01: /* Recalibrate */
         if (Config.HDImage[SASI_Device*2+SASI_Unit][0])
         {
            SASI_Sector = 0;
            SASI_Stat = 0;
         }
         else
         {
            SASI_Stat = 0x02;
            SASI_Error = 0x7f;
         }
         SASI_Phase += 2;
         break;
      case 0x03: /* Request Sense Status */
         SASI_SenseStatBuf[0] = SASI_Error;
         SASI_SenseStatBuf[1] = (uint8_t)((SASI_Unit<<5)|((SASI_Sector>>16)&0x1f));
         SASI_SenseStatBuf[2] = (uint8_t)(SASI_Sector>>8);
         SASI_SenseStatBuf[3] = (uint8_t)SASI_Sector;
         SASI_Error = 0;
         SASI_Phase=9;
         SASI_Stat = 0;
         SASI_SenseStatPtr = 0;
         break;
      case 0x04: /* Format Drive */
         SASI_Phase += 2;
         SASI_Stat = 0;
         break;
      case 0x08:					/* Read Data */
         SASI_Sector = (((uint32_t)SASI_Cmd[1]&0x1f)<<16)|(((uint32_t)SASI_Cmd[2])<<8)|((uint32_t)SASI_Cmd[3]);
         SASI_Blocks = (uint32_t)SASI_Cmd[4];
         SASI_Phase++;
         SASI_RW = 1;
         SASI_BufPtr = 0;
         SASI_Stat = 0;
         result = SASI_Seek();
         if ( (result==0)||(result==-1) )
            SASI_Error = 0x0f;
         break;
      case 0x0a:					/* Write Data */
         SASI_Sector = (((uint32_t)SASI_Cmd[1]&0x1f)<<16)|(((uint32_t)SASI_Cmd[2])<<8)|((uint32_t)SASI_Cmd[3]);
         SASI_Blocks = (uint32_t)SASI_Cmd[4];
         SASI_Phase++;
         SASI_RW = 0;
         SASI_BufPtr = 0;
         SASI_Stat = 0;
         SASI_Dirty = 1;
         memset(SASI_Buf, 0, 256);
         result = SASI_Seek();
         if ( (result==0)||(result==-1) )
            SASI_Error = 0x0f;
         break;
      case 0x0b:					/* Seek */
         if (Config.HDImage[SASI_Device*2+SASI_Unit][0])
            SASI_Stat = 0;
         else
         {
            SASI_Stat = 0x02;
            SASI_Error = 0x7f;
         }
         SASI_Phase += 2;
         break;
      case 0xc2:
         SASI_Phase = 10;
         SASI_SenseStatPtr = 0;
         if (Config.HDImage[SASI_Device*2+SASI_Unit][0])
            SASI_Stat = 0;
         else
         {
            SASI_Stat = 0x02;
            SASI_Error = 0x7f;
         }
         break;
      default:
         SASI_Phase += 2;
   }
}

void FASTCALL SASI_Write(uint32_t adr, uint8_t data)
{
	int16_t result;
	int i;
	uint8_t bit;

	if ( (adr==0xe96007)&&(SASI_Phase==0) )
	{
		SASI_Device = 0x7f;
		if (data)
		{
			for (i=0, bit=1; bit; i++, bit<<=1)
			{
				if (data&bit)
				{
					SASI_Device = i;
					break;
				}
			}
		}
		if ( (Config.HDImage[SASI_Device*2][0])||(Config.HDImage[SASI_Device*2+1][0]) )
		{
			SASI_Phase++;
			SASI_CmdPtr = 0;
		}
		else
			SASI_Phase = 0;
	}
	else if ( (adr==0xe96003)&&(SASI_Phase==1) )
		SASI_Phase++;
	else if (adr==0xe96005) /* SASI Reset */
	{
		SASI_Phase = 0;
		SASI_Sector = 0;
		SASI_Blocks = 0;
		SASI_CmdPtr = 0;
		SASI_Device = 0;
		SASI_Unit = 0;
		SASI_BufPtr = 0;
		SASI_RW = 0;
		SASI_Stat = 0;
		SASI_Error = 0;
		SASI_SenseStatPtr = 0;
	}
	else if (adr==0xe96001)
	{
		if (SASI_Phase==2)
		{
			SASI_Cmd[SASI_CmdPtr++] = data;
			if (SASI_CmdPtr==6)
				SASI_CheckCmd();
		}
		else if ((SASI_Phase==3) && (!SASI_RW))
		{
			SASI_IsAccessing = 1;
			SASI_Buf[SASI_BufPtr++] = data;
			if (SASI_BufPtr==256)
			{
				result = SASI_Flush();
				SASI_Blocks--;
				/* 調査用(2026-09-04): 256バイトセクタ1件ぶんの書き込み(Flush)が
				 * 完了した瞬間。SASI_Sector/SASI_Bufはまだ更新前(次のセクタへ
				 * 進む前)なので、「今書き終えたセクタ」の内容を観測できる。 */
				SASIWriteCount++;
				SASILastWriteLba = SASI_Sector;
				if (log_cb && webx68k_scsi_verbose_log())
					log_cb(RETRO_LOG_INFO,
						"[SASI-WRITE] lba=%u blocks_left=%u flush_result=%d"
						" buf[0..15]=%02x %02x %02x %02x %02x %02x %02x %02x"
						" %02x %02x %02x %02x %02x %02x %02x %02x\n",
						(unsigned)SASI_Sector, (unsigned)SASI_Blocks, (int)result,
						SASI_Buf[0], SASI_Buf[1], SASI_Buf[2], SASI_Buf[3],
						SASI_Buf[4], SASI_Buf[5], SASI_Buf[6], SASI_Buf[7],
						SASI_Buf[8], SASI_Buf[9], SASI_Buf[10], SASI_Buf[11],
						SASI_Buf[12], SASI_Buf[13], SASI_Buf[14], SASI_Buf[15]);
				if (SASI_Blocks)
				{
					SASI_Sector++;
					SASI_BufPtr = 0;
					result = SASI_Seek();
					if (!result)
					{
						SASI_Error = 0x0f;
						SASI_Phase++;
					}
				}
				else
					SASI_Phase++;
			}
		}
		else if (SASI_Phase==10)
		{
			SASI_SenseStatPtr++;
			if (SASI_SenseStatPtr==10)
				SASI_Phase = 4;
		}
		if (SASI_Phase==4)
		{
			IOC_IntStat|=0x10;
			if (IOC_IntStat&8) IRQH_Int(1, &SASI_Int);
		}
	}
	StatBar_HDD((SASI_Phase)?2:0);
}
