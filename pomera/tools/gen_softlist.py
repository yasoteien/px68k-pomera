#!/usr/bin/env python3
# gen_softlist.py: x68-get の中のソフトの一覧（正本）から、ソフトごとの起動の表 pomera/SOFTWARE.md を作る。
#
#   python3 pomera/tools/gen_softlist.py           pomera/SOFTWARE.md を書き出す
#   python3 pomera/tools/gen_softlist.py --check   pomera/SOFTWARE.md が一覧と一致するかだけを確かめる（違えば終了コード 1）
#
# Copyright (C) 2026 yasoteien. GPL-2.0（リポジトリの COPYING）。
# SPDX-License-Identifier: GPL-2.0-only
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
X68GET = os.path.join(HERE, "..", "scripts", "x68-get")
OUT = os.path.join(HERE, "..", "SOFTWARE.md")


def load():
    src = open(X68GET, encoding="utf-8").read()
    m = re.search(r"^SOFTLIST='\n(.*?)^'$", src, re.S | re.M)
    if not m:
        sys.exit("gen_softlist: x68-get に SOFTLIST が見つかりません")
    rows = []
    for line in m.group(1).splitlines():
        if not line.strip():
            continue
        f = line.split("|")
        if len(f) != 5:
            sys.exit("gen_softlist: 欄の数が 5 ではありません: " + line)
        rows.append(f)
    # 一覧と、x68-get が実際に入れられるソフト（NAMES と rc、get_<名前>）を突き合わせる
    n = re.search(r'^NAMES="([^"]*)"', src, re.M)
    if not n:
        sys.exit("gen_softlist: x68-get に NAMES が見つかりません")
    names = set(n.group(1).split()) | {"rc"}
    listed = [r[0] for r in rows]
    if len(set(listed)) != len(listed) or set(listed) != names:
        sys.exit("gen_softlist: 一覧と NAMES（と rc）が一致しません: 一覧だけ %s、NAMES だけ %s"
                 % (sorted(set(listed) - names), sorted(names - set(listed))))
    for name in listed:
        if not re.search(r"^get_%s\(\)" % re.escape(name), src, re.M):
            sys.exit("gen_softlist: get_%s が x68-get にありません" % name)
    return rows


def cell(s):
    # 「`」で囲んだコード以外の < > は、HTML のタグと見なされないように書き換える
    parts = s.replace("|", "\\|").split("`")
    for i in range(0, len(parts), 2):
        parts[i] = parts[i].replace("<", "&lt;").replace(">", "&gt;")
    return "`".join(parts)


def render(rows):
    out = [
        "# x68-get でダウンロードできるソフト",
        "",
        "<!-- この表は pomera/tools/gen_softlist.py が pomera/scripts/x68-get の一覧（SOFTLIST）から生成したものです。修正するときは一覧を編集して再生成してください。 -->",
        "",
        "表の「入れるコマンド」でダウンロードし、「起動のコマンド」で起動します。使い方の詳細は [MANUAL.md](MANUAL.md#ソフトをダウンロードする-x68-get) を参照してください。",
        "",
        "| 起動のコマンド | ソフト名 | ジャンル・中身 | 入れるコマンド | 備考 |",
        "|---|---|---|---|---|",
    ]
    for name, launch, title, genre, note in rows:
        out.append("| `%s` | %s | %s | `x68-get %s` | %s |"
                   % (launch, cell(title), cell(genre), name, cell(note)))
    out += [
        "",
        "- 起動のコマンドは、`x68-get` が `~/.local/bin` に作る起動スクリプトです。`~/.local/bin` が PATH に無い時は `x68 <名前>` で起動します（名前は起動のコマンドと同じ。例 `x68 ch68`・`x68 rcsystem`）。",
        "- 「HDD を使う」ソフトは、FD イメージと同じ名前の HDD イメージ（`.hdf`）を C: として接続します。「ディスク 2 枚」のソフトは、`.m3u` の 1 枚目をドライブ 0、2 枚目をドライブ 1 に入れて起動します。",
        "",
    ]
    return "\n".join(out)


def main():
    text = render(load())
    if sys.argv[1:] == ["--check"]:
        cur = open(OUT, encoding="utf-8").read() if os.path.exists(OUT) else ""
        if cur != text:
            sys.exit("gen_softlist: SOFTWARE.md が一覧と一致しません。python3 pomera/tools/gen_softlist.py で作り直してください")
        return
    with open(OUT, "w", encoding="utf-8") as f:
        f.write(text)
    print("gen_softlist: %s（%d 本）" % (os.path.normpath(OUT), text.count("\n| `")))


if __name__ == "__main__":
    main()
