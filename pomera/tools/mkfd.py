#!/usr/bin/env python3
# mkfd.py: Human68k の起動用 FD イメージ（2HD・1232KB・XDF 形式）を作る。
#
#   mkfd.py <出力.xdf> --base human302.xdf [指定...]
#     --sys                 ベースから HUMAN.SYS・COMMAND.X を写す（起動に必要。ほかより先に置く）
#     --base-file <ベースのパス>[=<A:のパス>]  ベースのファイルを写す（例 \SYS\FLOAT2.X=\FLOAT2.X）
#     --add <A:のパス>=<ファイル>  手元のファイルを置く（例 \RCP.X=./rcp.x）
#     --dir <A:のパス>=<ディレクトリ>  手元のディレクトリを中身ごと置く
#     --text <A:のパス>=<文>   文を置く（\n で改行、CR LF にして書く。CONFIG.SYS など）
#   mkfd.py --list <イメージ> [<A:のパス>]   中身を一覧する
#   mkfd.py --get <イメージ> <A:のパス> <出力>  1 ファイル取り出す
#   mkfd.py --append <イメージ> <A:のパス>=<ファイル>...  できている FD に足す
#
# ブートセクタ（IPL と BPB）はベースの物を写す。HUMAN.SYS は IPL が読めるよう先頭に連続で置く。
# ファイル名は Human68k の形（基本名 18 文字・拡張子 3 文字まで）。
#
# Copyright (C) 2026 yasoteien. GPL-2.0（リポジトリの COPYING）。
import os
import struct
import sys
import time

SEC = 1024          # 2HD の 1 セクタ
TOTAL = 1232        # 総セクタ数
FAT_SEC = 1         # FAT の始まり（ブートセクタの次）
FAT_LEN = 2         # FAT 1 つのセクタ数
NFATS = 2
ROOT_SEC = FAT_SEC + FAT_LEN * NFATS   # 5
ROOT_ENT = 192
ROOT_LEN = ROOT_ENT * 32 // SEC        # 6
DATA_SEC = ROOT_SEC + ROOT_LEN         # 11（クラスタ 2）
NCLUS = TOTAL - DATA_SEC + 2


class Fd:
    def __init__(self, data):
        self.d = bytearray(data)
        if len(self.d) != TOTAL * SEC:
            raise SystemExit(f"2HD（{TOTAL * SEC} バイト）のイメージではありません")

    # ---- FAT12 ----
    def fat_get(self, n):
        off = FAT_SEC * SEC + n * 3 // 2
        v = self.d[off] | (self.d[off + 1] << 8)
        return (v >> 4) if n & 1 else (v & 0xfff)

    def fat_set(self, n, val):
        for f in range(NFATS):
            off = (FAT_SEC + f * FAT_LEN) * SEC + n * 3 // 2
            v = self.d[off] | (self.d[off + 1] << 8)
            v = ((v & 0x000f) | (val << 4)) if n & 1 else ((v & 0xf000) | val)
            self.d[off] = v & 0xff
            self.d[off + 1] = (v >> 8) & 0xff

    def chain(self, c):
        out = []
        while 2 <= c < 0xff8 and len(out) < NCLUS:
            out.append(c)
            c = self.fat_get(c)
        return out

    def alloc(self, n):
        """連続した n クラスタを取る（HUMAN.SYS を IPL が読めるよう、先頭から詰める）"""
        run = 0
        for c in range(2, NCLUS):
            run = run + 1 if self.fat_get(c) == 0 else 0
            if run == n:
                first = c - n + 1
                for i in range(n):
                    self.fat_set(first + i, first + i + 1 if i < n - 1 else 0xfff)
                return first
        raise SystemExit("FD の空きが足りません")

    def cl_off(self, c):
        return (DATA_SEC + c - 2) * SEC

    # ---- ディレクトリ ----
    def dir_slots(self, dcl):
        """ディレクトリの 32 バイトの枠の位置の一覧（dcl=0 はルート）"""
        if dcl == 0:
            base = ROOT_SEC * SEC
            return [base + i * 32 for i in range(ROOT_ENT)]
        return [self.cl_off(c) + i * 32 for c in self.chain(dcl) for i in range(SEC // 32)]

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
        """\\A\\B.X → (親のクラスタ, 名前, 見つかった枠 or None)"""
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
            raise SystemExit(f"ベースにありません: {path}")
        _, attr, c, size, _ = hit
        buf = b"".join(self.d[self.cl_off(x):self.cl_off(x) + SEC] for x in self.chain(c))
        return bytes(buf[:size])

    def _free_slot(self, dcl):
        for off in self.dir_slots(dcl):
            if self.d[off] in (0, 0xe5):
                return off
        if dcl == 0:
            raise SystemExit(f"ルートディレクトリがいっぱいです（{ROOT_ENT} 個まで）")
        # サブディレクトリは、空いているクラスタを 1 つ継ぎ足して広げる
        last = self.chain(dcl)[-1]
        for c in range(2, NCLUS):
            if self.fat_get(c) == 0:
                self.fat_set(last, c)
                self.fat_set(c, 0xfff)
                self.d[self.cl_off(c):self.cl_off(c) + SEC] = bytes(SEC)
                return self.cl_off(c)
        raise SystemExit("FD の空きが足りません")

    @staticmethod
    def _name(name):
        """Human68k の名前: 基本名 18 文字まで（8 文字を超えた分は予備の 10 バイト name2 へ）・拡張子 3 文字まで"""
        base, _, ext = name.upper().rpartition(".") if "." in name else (name.upper(), "", "")
        b = base.encode("cp932"); x = ext.encode("cp932")
        if not b or len(b) > 18 or len(x) > 3:
            raise SystemExit(f"Human68k の名前（基本名 18・拡張子 3 文字まで）に収まりません: {name}")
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
        for k in range(1, len(parts)):  # 親のディレクトリが無ければ作る
            self.mkdir("\\" + "\\".join(parts[:k]))
        dcl, name, hit = self.lookup(path)
        if hit:
            raise SystemExit(f"同じ名前がもうあります: {path}")
        n = max(1, -(-len(data) // SEC))
        c = self.alloc(n) if data else 0
        for i in range(n if data else 0):
            chunk = data[i * SEC:(i + 1) * SEC]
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
        self.d[self.cl_off(c):self.cl_off(c) + SEC] = bytes(SEC)
        self._put_entry(dcl, name, 0x10, c, 0)
        # . と ..
        dot = b".       " + b"   " + bytes([0x10]) + bytes(10) + struct.pack("<HHHI", 0, 0, c, 0)
        dotdot = b"..      " + b"   " + bytes([0x10]) + bytes(10) + struct.pack("<HHHI", 0, 0, dcl, 0)
        self.d[self.cl_off(c):self.cl_off(c) + 64] = dot + dotdot
        return c

    def free_bytes(self):
        return sum(1 for c in range(2, NCLUS) if self.fat_get(c) == 0) * SEC


def blank_from(base):
    fd = Fd(bytes(TOTAL * SEC))
    fd.d[0:SEC] = base.d[0:SEC]                       # IPL と BPB
    for f in range(NFATS):                            # FAT の頭（メディアバイト）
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


def main(argv):
    if len(argv) >= 2 and argv[1] == "--append":
        # mkfd.py --append <イメージ> <A:のパス>=<ファイル>...  できている FD に足す（入らなければ何も書かずに失敗）
        img = argv[2]
        fd = Fd(open(img, "rb").read())
        for v in argv[3:]:
            dst, _, src = v.partition("=")
            with open(src, "rb") as f:
                fd.write(dst, f.read())
        with open(img, "wb") as f:
            f.write(fd.d)
        print(f"{img}: 空き {fd.free_bytes()} バイト")
        return
    if len(argv) >= 2 and argv[1] == "--get":
        # mkfd.py --get <イメージ> <A:のパス> <出力のファイル>
        fd = Fd(open(argv[2], "rb").read())
        with open(argv[4], "wb") as f:
            f.write(fd.read(argv[3]))
        return
    if len(argv) >= 2 and argv[1] == "--list":
        fd = Fd(open(argv[2], "rb").read())
        path = argv[3] if len(argv) > 3 else "\\"
        dcl = 0 if path.strip("\\") == "" else fd.lookup(path)[2][2]
        for name, attr, c, size, _ in fd.entries(dcl):
            print(("D" if attr & 0x10 else "F"), f"{size:8d}", name)
        print(f"空き {fd.free_bytes()} バイト")
        return
    if len(argv) < 4 or "--base" not in argv:
        print("".join(l[2:] for l in open(__file__, encoding="utf-8") if l.startswith("# ")))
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
        if a not in ("--base-file", "--add", "--dir", "--text"):
            raise SystemExit(f"知らない指定です: {a}")
        v = args[i + 1]
        i += 2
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
