#!/usr/bin/env python3
# mkfd.py: Human68k の起動用 FD イメージ（2HD・1232KB・XDF 形式）を作る。
#
#   mkfd.py <出力.xdf> --base human302.xdf [オプション...]
#     --sys                 ベースから HUMAN.SYS・COMMAND.X をコピーする（起動に必要。ほかのオプションより先に指定する）
#     --base-file <ベースのパス>[=<A:のパス>]  ベースのファイルをコピーする（例 \SYS\FLOAT2.X=\FLOAT2.X）
#     --add <A:のパス>=<ファイル>  ローカルのファイルを追加する（例 \RCP.X=./rcp.x）
#     --dir <A:のパス>=<ディレクトリ>  ローカルのディレクトリを中身ごと追加する
#     --text <A:のパス>=<テキスト>   テキストファイルを書き込む（\n で改行、CRLF で書き込む。CONFIG.SYS など）
#     --image <A:のパス>=<イメージ>[::<元のディレクトリ>]  ほかの FD・HDD イメージの中身をディレクトリツリーごとコピーする。名前は元のバイト列のまま
#                           コピーする。同じ名前のファイルが既にあればコピーしない（先に置いた物を優先する。中身が違う時は知らせる）
#     --replace <A:のパス>=<ファイル>  ファイルを置き換える（無ければ追加する）
#     --replace-text <A:のパス>=<テキスト>  テキストファイルを置き換える（無ければ追加する。書き方は --text と同じ）
#     --mkdir <A:のパス>    空のディレクトリを作る
#   mkfd.py --list <イメージ> [<A:のパス>]   ファイル一覧を表示する
#   mkfd.py --get <イメージ> <A:のパス> <出力>  1 ファイル取り出す
#   mkfd.py --append <イメージ> <A:のパス>=<ファイル>...  既存の FD・HDD イメージに追加する
#   mkfd.py --add-poweroff <イメージ> <POWEROFF.R>  ソフト終了時に電源を切る（AUTOEXEC.BAT の末尾に追加する）
#   mkfd.py --hdd <出力.hdf> [--add・--dir・--text・--image・--replace・--replace-text・--mkdir ...]  40MB の SASI HDD イメージを作る（データ用。起動は FD から）
#
# ブートセクタ（IPL と BPB）はベースからコピーする。HUMAN.SYS は IPL が読めるよう先頭に連続で置く。
# ファイル名は Human68k 形式（基本名 18 文字・拡張子 3 文字まで）。
#
# Copyright (C) 2026 yasoteien. GPL-2.0（リポジトリの COPYING）。
# SPDX-License-Identifier: GPL-2.0-only
import os
import struct
import sys
import time

SEC = 1024          # 2HD の 1 セクタ
TOTAL = 1232        # 総セクタ数
FAT_SEC = 1         # FAT の開始セクタ（ブートセクタの次）
FAT_LEN = 2         # FAT 1 つのセクタ数
NFATS = 2
ROOT_SEC = FAT_SEC + FAT_LEN * NFATS   # 5
ROOT_ENT = 192
ROOT_LEN = ROOT_ENT * 32 // SEC        # 6
DATA_SEC = ROOT_SEC + ROOT_LEN         # 11（クラスタ 2）
NCLUS = TOTAL - DATA_SEC + 2


class Fd:
    """FAT のボリューム。既定は 2HD の FD（FAT12・リトルエンディアン）。Hdd が SASI の HDD（FAT16・ビッグエンディアン）"""
    sec, base_off, fat_sec, fat_len, nfats = SEC, 0, FAT_SEC, FAT_LEN, NFATS
    root_sec, root_ent, data_sec, nclus, fat16 = ROOT_SEC, ROOT_ENT, DATA_SEC, NCLUS, False

    def __init__(self, data):
        self.d = bytearray(data)
        if len(self.d) != TOTAL * SEC:
            raise SystemExit(f"2HD（{TOTAL * SEC} バイト）のイメージではありません")

    # ---- FAT12 ----
    def _fat_base(self, f):
        return self.base_off + (self.fat_sec + f * self.fat_len) * self.sec

    def fat_get(self, n):
        if self.fat16:
            off = self._fat_base(0) + n * 2
            return (self.d[off] << 8) | self.d[off + 1]          # Human68k の FAT16 はビッグエンディアン
        off = self._fat_base(0) + n * 3 // 2
        v = self.d[off] | (self.d[off + 1] << 8)
        return (v >> 4) if n & 1 else (v & 0xfff)

    def fat_set(self, n, val):
        for f in range(self.nfats):
            if self.fat16:
                off = self._fat_base(f) + n * 2
                self.d[off] = (val >> 8) & 0xff
                self.d[off + 1] = val & 0xff
                continue
            off = self._fat_base(f) + n * 3 // 2
            v = self.d[off] | (self.d[off + 1] << 8)
            v = ((v & 0x000f) | (val << 4)) if n & 1 else ((v & 0xf000) | val)
            self.d[off] = v & 0xff
            self.d[off + 1] = (v >> 8) & 0xff

    @property
    def eoc(self):
        return 0xffff if self.fat16 else 0xfff

    def chain(self, c):
        out = []
        end = 0xfff8 if self.fat16 else 0xff8
        while 2 <= c < end and len(out) < self.nclus:
            out.append(c)
            c = self.fat_get(c)
        return out

    def alloc(self, n):
        """連続した n クラスタを確保する（HUMAN.SYS を IPL が読めるよう、先頭から詰める）"""
        run = 0
        for c in range(2, self.nclus):
            run = run + 1 if self.fat_get(c) == 0 else 0
            if run == n:
                first = c - n + 1
                for i in range(n):
                    self.fat_set(first + i, first + i + 1 if i < n - 1 else self.eoc)
                return first
        raise SystemExit("イメージの空き容量が不足しています")

    def cl_off(self, c):
        return self.base_off + (self.data_sec + c - 2) * self.sec

    # ---- ディレクトリ ----
    def dir_slots(self, dcl):
        """32 バイトのディレクトリエントリのオフセット一覧（dcl=0 はルート）"""
        if dcl == 0:
            base = self.base_off + self.root_sec * self.sec
            return [base + i * 32 for i in range(self.root_ent)]
        return [self.cl_off(c) + i * 32 for c in self.chain(dcl) for i in range(self.sec // 32)]

    def entries(self, dcl):
        for off in self.dir_slots(dcl):
            e = self.d[off:off + 32]
            if e[0] == 0:
                break
            if e[0] == 0xe5 or e[11] & 0x08:
                continue
            name = (e[0:8] + e[12:22].rstrip(b"\0")).decode("cp932", "replace").rstrip()
            ext = e[8:11].decode("cp932", "replace").rstrip()
            yield (name + ("." + ext if ext else ""), e[11], struct.unpack("<H", e[26:28])[0],
                   struct.unpack("<I", e[28:32])[0], off)

    def lookup(self, path):
        """\\A\\B.X → (親のクラスタ, 名前, 見つかったエントリ or None)"""
        parts = [p for p in path.replace("/", "\\").split("\\") if p]
        dcl = 0
        for i, p in enumerate(parts):
            hit = None
            for name, attr, c, size, off in self.entries(dcl):
                if name.upper() == p.upper():
                    hit = (name, attr, c, size, off)
                    break
            if i == len(parts) - 1:
                return dcl, p, hit
            if not hit or not hit[1] & 0x10:
                raise SystemExit(f"ディレクトリがありません: {path}")
            dcl = hit[2]
        return 0, "", None

    def read(self, path):
        _, _, hit = self.lookup(path)
        if not hit:
            raise SystemExit(f"ベースイメージに見つかりません: {path}")
        _, attr, c, size, _ = hit
        buf = b"".join(self.d[self.cl_off(x):self.cl_off(x) + self.sec] for x in self.chain(c))
        return bytes(buf[:size])

    def _free_slot(self, dcl):
        for off in self.dir_slots(dcl):
            if self.d[off] in (0, 0xe5):
                return off
        if dcl == 0:
            raise SystemExit(f"ルートディレクトリが満杯です（{self.root_ent} 個まで）")
        # サブディレクトリは、空きクラスタを 1 つ追加割り当てして拡張する
        last = self.chain(dcl)[-1]
        for c in range(2, self.nclus):
            if self.fat_get(c) == 0:
                self.fat_set(last, c)
                self.fat_set(c, self.eoc)
                self.d[self.cl_off(c):self.cl_off(c) + self.sec] = bytes(self.sec)
                return self.cl_off(c)
        raise SystemExit("イメージの空き容量が不足しています")

    @staticmethod
    def _name(name):
        """Human68k のファイル名: 基本名 18 文字まで（8 文字を超えた分は予備の 10 バイト name2 へ）・拡張子 3 文字まで"""
        base, _, ext = name.upper().rpartition(".") if "." in name else (name.upper(), "", "")
        b = base.encode("cp932"); x = ext.encode("cp932")
        if not b or len(b) > 18 or len(x) > 3:
            raise SystemExit(f"Human68k のファイル名（基本名 18・拡張子 3 文字まで）に収まりません: {name}")
        return b[:8].ljust(8, b" ") + x.ljust(3, b" "), b[8:18].ljust(10, b"\0")

    def _put_entry(self, dcl, name, attr, cl, size):
        off = self._free_slot(dcl)
        t = time.localtime()
        tm = (t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec // 2)
        dt = ((t.tm_year - 1980) << 9) | (t.tm_mon << 5) | t.tm_mday
        nm, name2 = self._name(name)
        e = nm + bytes([attr]) + name2 + struct.pack("<HHHI", tm, dt, cl, size)
        self.d[off:off + 32] = e

    def write(self, path, data):
        parts = [p for p in path.replace("/", "\\").split("\\") if p]
        for k in range(1, len(parts)):  # 親ディレクトリが無ければ作る
            self.mkdir("\\" + "\\".join(parts[:k]))
        dcl, name, hit = self.lookup(path)
        if hit:
            raise SystemExit(f"同名ファイルが既に存在します: {path}")
        n = max(1, -(-len(data) // self.sec))
        c = self.alloc(n) if data else 0
        for i in range(n if data else 0):
            chunk = data[i * self.sec:(i + 1) * self.sec]
            self.d[self.cl_off(c + i):self.cl_off(c + i) + len(chunk)] = chunk
        self._put_entry(dcl, name, 0x20, c, len(data))

    def mkdir(self, path):
        parts = [p for p in path.replace("/", "\\").split("\\") if p]
        for k in range(1, len(parts)):
            self.mkdir("\\" + "\\".join(parts[:k]))
        dcl, name, hit = self.lookup(path)
        if hit:
            return hit[2]
        c = self.alloc(1)
        self.d[self.cl_off(c):self.cl_off(c) + self.sec] = bytes(self.sec)
        self._put_entry(dcl, name, 0x10, c, 0)
        # . と ..
        dot = b".       " + b"   " + bytes([0x10]) + bytes(10) + struct.pack("<HHHI", 0, 0, c, 0)
        dotdot = b"..      " + b"   " + bytes([0x10]) + bytes(10) + struct.pack("<HHHI", 0, 0, dcl, 0)
        self.d[self.cl_off(c):self.cl_off(c) + 64] = dot + dotdot
        return c

    def _find_raw(self, dcl, e):
        """dcl の中から、名前（8+3+10 バイト）が e と同じエントリを探す（オフセットまたは None）"""
        for off in self.dir_slots(dcl):
            x = self.d[off:off + 32]
            if x[0] == 0:
                return None
            if x[0] != 0xe5 and not x[11] & 0x08 and x[0:11] == e[0:11] and x[12:22] == e[12:22]:
                return off
        return None

    def _put_raw(self, dcl, e, cl, size):
        """ほかのイメージのエントリ e を、名前・属性・日時を変えずに置く（クラスタとサイズだけ書き換える）"""
        off = self._free_slot(dcl)
        self.d[off:off + 32] = bytes(e[0:26]) + struct.pack("<HI", cl, size)

    def copy_from(self, src, src_dcl, dst_dcl):
        """src（別のイメージ）のディレクトリ src_dcl の中身を、このボリュームの dst_dcl へディレクトリツリーごとコピーする。
        名前はディレクトリエントリのバイト列のままコピーする（半角カナ・漢字・小文字を変えないため）。
        同じ名前のファイルが既にあればコピーしない（先に置いた物を優先する）。同じ名前のディレクトリは中身をマージする。
        戻り値は（コピーしたファイル数, 既にあって中身が違うのでコピーしなかったファイル名の一覧）"""
        n, skipped = 0, []
        for off in src.dir_slots(src_dcl):
            e = bytes(src.d[off:off + 32])
            if e[0] == 0:
                break
            if e[0] == 0xe5 or e[11] & 0x08 or e[0:8] in (b".       ", b"..      "):
                continue
            c, size = struct.unpack("<HI", e[26:32])
            hit = self._find_raw(dst_dcl, e)
            if e[11] & 0x10:
                if hit is not None:
                    if not self.d[hit + 11] & 0x10:
                        raise SystemExit("同じ名前のファイルがあるためディレクトリをコピーできません: "
                                         + (e[0:8] + e[12:22].rstrip(b"\0")).decode("cp932", "replace").rstrip())
                    sub = struct.unpack("<H", self.d[hit + 26:hit + 28])[0]
                else:
                    sub = self.alloc(1)
                    self.d[self.cl_off(sub):self.cl_off(sub) + self.sec] = bytes(self.sec)
                    self._put_raw(dst_dcl, e, sub, 0)
                    dot = b".       " + b"   " + bytes([0x10]) + bytes(10) + struct.pack("<HHHI", 0, 0, sub, 0)
                    dotdot = b"..      " + b"   " + bytes([0x10]) + bytes(10) + struct.pack("<HHHI", 0, 0, dst_dcl, 0)
                    self.d[self.cl_off(sub):self.cl_off(sub) + 64] = dot + dotdot
                k, s = self.copy_from(src, c, sub)
                n += k
                skipped += s
                continue
            data = b"".join(src.d[src.cl_off(x):src.cl_off(x) + src.sec] for x in src.chain(c))[:size]
            if len(data) != size:
                raise SystemExit("元のイメージのファイルが壊れています（クラスタが足りません）")
            if hit is not None:
                hc, hs = struct.unpack("<HI", self.d[hit + 26:hit + 32])
                old = b"".join(self.d[self.cl_off(x):self.cl_off(x) + self.sec] for x in self.chain(hc))[:hs]
                if old != data:   # 中身が同じなら黙って飛ばす（HUMAN.SYS など）。違う時は呼び出し側へ知らせる
                    skipped.append((e[0:8] + e[12:22].rstrip(b"\0")).decode("cp932", "replace").rstrip()
                                   + "." + e[8:11].decode("cp932", "replace").rstrip())
                continue
            nc = max(1, -(-size // self.sec)) if size else 0
            cl = self.alloc(nc) if size else 0
            for i in range(nc):
                chunk = data[i * self.sec:(i + 1) * self.sec]
                self.d[self.cl_off(cl + i):self.cl_off(cl + i) + len(chunk)] = chunk
            self._put_raw(dst_dcl, e, cl, size)
            n += 1
        return n, skipped

    def copy_image(self, dst, spec):
        """--image <dst>=<イメージ>[::<元のディレクトリ>] の処理"""
        img, _, sdir = spec.partition("::")
        src = open_vol(open(img, "rb").read())
        if sdir.strip("\\"):
            _, _, hit = src.lookup(sdir)
            if not hit or not hit[1] & 0x10:
                raise SystemExit(f"{img} にディレクトリがありません: {sdir}")
            scl = hit[2]
        else:
            scl = 0
        dcl = self.mkdir(dst) if dst.strip("\\") else 0
        n, skipped = self.copy_from(src, scl, dcl)
        for p in skipped:
            print(f"{img}: {p} は同じ名前の別のファイルが既にあるためコピーしません", file=sys.stderr)
        return n

    def free_bytes(self):
        return sum(1 for c in range(2, self.nclus) if self.fat_get(c) == 0) * self.sec

    def delete(self, path):
        """ファイルを削除する（無ければ何もしない）"""
        _, _, hit = self.lookup(path)
        if not hit:
            return False
        _, attr, c, size, off = hit
        for x in self.chain(c):
            self.fat_set(x, 0)
        self.d[off] = 0xe5
        return True


# ---- SASI の HDD（WebX68k の fat.ts（createFormattedHdd）と同一形式）----
H_BLOCK = 256                 # パーティションテーブルのブロック単位
H_PART_BLOCK = 8              # パーティション開始位置（ブロック単位）
H_SEC = 1024
H_TOTAL = 40960               # 40MB
H_ROOT_ENT = 512
H_SPF = -(-((H_TOTAL + 2) * 2) // H_SEC)


class Hdd(Fd):
    """Human68k 用 SASI HDD。FD から Human68k を起動して、データドライブとして使う（IPL は持たない）"""
    sec, base_off, fat_sec, fat_len, nfats = H_SEC, H_PART_BLOCK * H_BLOCK, 1, H_SPF, 2
    root_sec, root_ent = 1 + 2 * H_SPF, H_ROOT_ENT
    data_sec = 1 + 2 * H_SPF + H_ROOT_ENT * 32 // H_SEC
    nclus = H_TOTAL - (1 + 2 * H_SPF + H_ROOT_ENT * 32 // H_SEC) + 2
    fat16 = True

    def __init__(self, data):
        self.d = bytearray(data)
        if self.d[0x400:0x404] != b"X68K":
            raise SystemExit("Human68k 用 SASI HDD イメージではありません")

    @classmethod
    def blank(cls):
        img = bytearray(H_PART_BLOCK * H_BLOCK + H_TOTAL * H_SEC)
        img[0x400:0x404] = b"X68K"
        img[0x404:0x408] = struct.pack(">I", len(img) // H_BLOCK)
        e = 0x410
        img[e:e + 8] = b"Human68k"                         # この名前でないと Human68k が認識しない
        start = H_PART_BLOCK
        img[e + 9:e + 12] = start.to_bytes(3, "big")
        img[e + 12:e + 16] = struct.pack(">I", H_TOTAL * H_SEC // H_BLOCK)
        p = H_PART_BLOCK * H_BLOCK
        img[p:p + 2] = b"\x60\x00"
        img[p + 2:p + 18] = b"Human68k HDD    "
        img[p + 0x12:p + 0x14] = struct.pack(">H", H_SEC)
        img[p + 0x14] = 1                                  # 1 セクタ＝1 クラスタ
        img[p + 0x15] = 2
        img[p + 0x16:p + 0x18] = struct.pack(">H", 1)
        img[p + 0x18:p + 0x1a] = struct.pack(">H", H_ROOT_ENT)
        img[p + 0x1a:p + 0x1c] = struct.pack(">H", H_TOTAL)
        img[p + 0x1c] = 0xf8
        img[p + 0x1d] = H_SPF
        img[p + 510:p + 512] = b"\x55\xaa"
        for f in range(2):
            fo = p + (1 + f * H_SPF) * H_SEC
            img[fo:fo + 4] = b"\xff\xf8\xff\xff"
        return cls(img)


def open_vol(data):
    return Hdd(data) if len(data) > TOTAL * SEC and data[0x400:0x404] == b"X68K" else Fd(data)


def blank_from(base):
    fd = Fd(bytes(TOTAL * SEC))
    fd.d[0:SEC] = base.d[0:SEC]                       # IPL と BPB
    for f in range(NFATS):                            # FAT の先頭（メディアバイト）
        off = (FAT_SEC + f * FAT_LEN) * SEC
        fd.d[off:off + 3] = base.d[off:off + 3]
    return fd


def add_tree(fd, dst, src):
    fd.mkdir(dst)
    for name in sorted(os.listdir(src)):
        p = os.path.join(src, name)
        if os.path.isdir(p):
            add_tree(fd, dst + "\\" + name, p)
        else:
            with open(p, "rb") as f:
                fd.write(dst + "\\" + name, f.read())


def common_opt(fd, a, v):
    """FD・HDD の作成で共通のオプション（--image・--replace・--replace-text・--mkdir）。処理したら True"""
    if a == "--image":
        dst, _, spec = v.partition("=")
        fd.copy_image(dst, spec)
    elif a == "--replace":
        dst, _, src = v.partition("=")
        with open(src, "rb") as f:
            data = f.read()
        fd.delete(dst)
        fd.write(dst, data)
    elif a == "--replace-text":
        dst, _, src = v.partition("=")
        fd.delete(dst)
        fd.write(dst, src.replace("\\n", "\n").replace("\n", "\r\n").encode("cp932"))
    elif a == "--mkdir":
        fd.mkdir(v)
    else:
        return False
    return True


def main(argv):
    if len(argv) >= 2 and argv[1] == "--append":
        # mkfd.py --append <イメージ> <A:のパス>=<ファイル>...  既存の FD・HDD イメージに追加する（容量不足時は書き込まずに終了）
        img = argv[2]
        fd = open_vol(open(img, "rb").read())
        for v in argv[3:]:
            dst, _, src = v.partition("=")
            with open(src, "rb") as f:
                fd.write(dst, f.read())
        with open(img, "wb") as f:
            f.write(fd.d)
        print(f"{img}: 空き {fd.free_bytes()} バイト")
        return
    if len(argv) >= 2 and argv[1] == "--add-poweroff":
        # mkfd.py --add-poweroff <イメージ> <POWEROFF.R>
        #   A:\POWEROFF.R を置き、AUTOEXEC.BAT の末尾に A:\POWEROFF.R の行を追加する（ソフト終了時に電源を切る）
        img = argv[2]
        fd = open_vol(open(img, "rb").read())
        fd.delete("\\POWEROFF.R")
        fd.write("\\POWEROFF.R", open(argv[3], "rb").read())
        _, _, hit = fd.lookup("\\AUTOEXEC.BAT")
        old = fd.read("\\AUTOEXEC.BAT") if hit else b""
        old = old.split(b"\x1a")[0]                      # EOF マーカー（^Z）より後は捨てる
        if b"POWEROFF" not in old.upper():
            if old and not old.endswith(b"\n"):
                old += b"\r\n"                          # 最後の行に改行が無い時は追加する
            fd.delete("\\AUTOEXEC.BAT")
            fd.write("\\AUTOEXEC.BAT", old + b"A:\\POWEROFF.R\r\n")
        with open(img, "wb") as f:
            f.write(fd.d)
        print(f"{img}: 自動電源断（POWEROFF.R）を追加しました（空き {fd.free_bytes()} バイト）")
        return
    if len(argv) >= 2 and argv[1] == "--get":
        # mkfd.py --get <イメージ> <A:のパス> <出力ファイル>
        fd = open_vol(open(argv[2], "rb").read())
        with open(argv[4], "wb") as f:
            f.write(fd.read(argv[3]))
        return
    if len(argv) >= 2 and argv[1] == "--list":
        fd = open_vol(open(argv[2], "rb").read())
        path = argv[3] if len(argv) > 3 else "\\"
        dcl = 0 if path.strip("\\") == "" else fd.lookup(path)[2][2]
        for name, attr, c, size, _ in fd.entries(dcl):
            print(("D" if attr & 0x10 else "F"), f"{size:8d}", name)
        print(f"空き {fd.free_bytes()} バイト")
        return
    if len(argv) >= 3 and argv[1] == "--hdd":
        # mkfd.py --hdd <出力.hdf> [--add・--dir・--text ...]  40MB の SASI HDD イメージを作る
        out = argv[2]
        fd = Hdd.blank()
        args = argv[3:]
        i = 0
        while i < len(args):
            a, v = args[i], args[i + 1]
            i += 2
            dst, _, src = v.partition("=")
            if a == "--add":
                with open(src, "rb") as f:
                    fd.write(dst, f.read())
            elif a == "--dir":
                add_tree(fd, dst, src)
            elif a == "--text":
                fd.write(dst, src.replace("\\n", "\n").replace("\n", "\r\n").encode("cp932"))
            elif not common_opt(fd, a, v):
                raise SystemExit(f"不明なオプションです: {a}")
        with open(out, "wb") as f:
            f.write(fd.d)
        print(f"{out}: 空き {fd.free_bytes()} バイト")
        return
    if len(argv) < 4 or "--base" not in argv:
        head = open(__file__, encoding="utf-8").read().split("import os")[0]
        print("".join(l[2:] + "\n" for l in head.splitlines() if l.startswith("# ")))
        raise SystemExit(2)
    out = argv[1]
    base = Fd(open(argv[argv.index("--base") + 1], "rb").read())
    fd = blank_from(base)
    args = argv[2:]
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--base":
            i += 2
            continue
        if a == "--sys":
            fd.write("\\HUMAN.SYS", base.read("\\HUMAN.SYS"))
            fd.write("\\COMMAND.X", base.read("\\COMMAND.X"))
            i += 1
            continue
        if a not in ("--base-file", "--add", "--dir", "--text", "--image", "--replace", "--replace-text", "--mkdir"):
            raise SystemExit(f"不明なオプションです: {a}")
        v = args[i + 1]
        i += 2
        if common_opt(fd, a, v):
            continue
        if a == "--base-file":
            src_p, _, dst_p = v.partition("=")
            fd.write(dst_p or src_p, base.read(src_p))
            continue
        dst, _, src = v.partition("=")
        if a == "--add":
            with open(src, "rb") as f:
                fd.write(dst, f.read())
        elif a == "--dir":
            add_tree(fd, dst, src)
        elif a == "--text":
            fd.write(dst, src.replace("\\n", "\n").replace("\n", "\r\n").encode("cp932"))
    with open(out, "wb") as f:
        f.write(fd.d)
    print(f"{out}: 空き {fd.free_bytes()} バイト")


if __name__ == "__main__":
    main(sys.argv)
