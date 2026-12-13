# Cyclone 68000（px68k-pomera に取り込んだ物）

Cyclone は、ARM のアセンブラで書かれた 68000 のエミュレータです。C++ で書かれた生成器が `Cyclone.s` を出力します。

- 取得元: https://github.com/notaz/cyclone68000
- 取り込んだ commit: `fe89d4e2fb7b876ec71d7a8ce66affbbdf91104d`（2026-09-20、"fix build on newer armasm"）
- 著作権: Copyright (c) 2004,2011 FinalDave、Copyright (c) 2005-2011 Gražvydas "notaz" Ignotas

## ライセンス

Cyclone は GNU General Public License version 2.0 と MAME License の二重ライセンスで、利用者がどちらかを選べます（`License.txt`）。
**px68k-pomera では GPL-2.0 を選んで使います**（px68k-pomera 全体が GPL-2.0 のため）。GPL-2.0 の全文は `License-GPLv2.txt` です。

## ファイル

| ファイル | 内容 |
|---|---|
| `Main.cpp` `Ea.cpp` `Op*.cpp` `app.h` `Disa/` `Makefile` | 生成器のソース（取得元のまま） |
| `Cyclone.h` | C から呼ぶためのヘッダ（取得元のまま） |
| `config.h` | 取得元の設定（そのまま。参照用） |
| `config_px68k.h` | px68k-pomera 用の設定（変えた値はファイルの先頭に記載） |
| `Cyclone.s` | `config_px68k.h` で生成したアセンブラ（生成物。手で書き換えない） |
| `Cyclone.txt` `License.txt` `License-GPLv2.txt` | 取得元の説明とライセンス |

取得元の `tests/`・`tools/` は取り込んでいません。

## 生成のしかた

生成器は、生成するだけなら x86 など ARM 以外の機械でも動きます。

```
cd m68000/cyclone
make CONFIG_FILE=config_px68k.h
make clean      # 生成器とオブジェクトを消す（Cyclone.s も消えるので、消す前に退避する）
```

`make` は `cyclone_gen` をビルドして実行し、`Cyclone.s` を出力します。リポジトリの `Cyclone.s` は、Debian 13（g++ 14.2）でこの手順で生成した物です。

## 組み込み

- `CYCLONE=1` を指定すると、68000 コアが C68K から Cyclone に替わります（32 ビットの ARM 専用。この設定の生成物は ARMv6T2 以降の命令を使います）。
  Pomera 用（`platform=pomera`）は Cyclone が既定で、ほかの platform の既定は C68K のままです。
  Pomera 用を C68K でビルドする時は、`pomera/` で `make CYCLONE=0`、.deb は `CYCLONE=0 ./mkdeb.sh <バージョン>`。
- px68k とのつなぎは `m68000/m68000_cyclone.c` です。
- C68K と動きを比べるための検証用モード（`M68K_LOCKSTEP=1`）は `m68000/m68k_lockstep.c` です。

## C68K との違い

命令の動きは、実際のソフト 8 本（合計 約 8.8 億命令）を動かして C68K と比べ、確かめています（`M68K_LOCKSTEP=1` の検証用モード）。違いは次のとおりです。

- 1 命令ごとのクロックと、割り込みの受付のクロックの数え方が違います（例: `AND.L Dn,Dn` は C68K が 6、Cyclone が 8。
  ベクタ番号つきの割り込みの受付は C68K が 4、Cyclone が 44。どちらも 68000 の資料の値は Cyclone の方）。
  そのため、同じソフトでも処理の進み方がわずかに変わります（チャチャベンチの 16MHz の値は C68K で 0210、Cyclone で 0209）。
- SR を書き換えて割り込みマスクを下げた時、Cyclone はその命令の直後に割り込みを受け付けます（C68K は最大 200 クロック後）。
- STOP は、割り込みを受け付けた時だけ解けます（C68K は、割り込みの線の状態が書き換わるだけで解けます）。
- `NEGX.L` で X フラグが 1 の時の C・X フラグが違います。C68K は 0 にしますが、68000 では 1 になり、Cyclone は 1 にします。
- 奇数番地への分岐でアドレスエラーの例外を、SR の T ビットでトレースの例外を起こします（C68K は起こしません）。
