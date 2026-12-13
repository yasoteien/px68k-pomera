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

- `Makefile.common` で `CYCLONE=1` を指定すると、68000 コアが C68K から Cyclone に替わります（32 ビットの ARM 専用。既定は C68K）。
  Pomera 用は `pomera/` で `make CYCLONE=1`、.deb は `CYCLONE=1 ./mkdeb.sh <バージョン>`。
- px68k とのつなぎは `m68000/m68000_cyclone.c` です。
- C68K と動きを比べるための検証用モード（`M68K_LOCKSTEP=1`）は `m68000/m68k_lockstep.c` です。

## C68K との違い

命令の動きは、実際のソフト（3 本、合計 3.3 億命令）で C68K と比べて確かめています。違いは次のとおりです。

- 1 命令ごとのクロックの数え方が違います（Cyclone の方が 68000 の実機の値に近い）。そのため、同じソフトでも
  処理の進み方がわずかに変わります（チャチャベンチの 16MHz の値は C68K で 0210、Cyclone で 0209）。
- `NEGX.L` で X フラグが 1 の時の C・X フラグが違います。C68K は 0 にしますが、68000 では 1 になり、Cyclone は 1 にします。
- 奇数番地への分岐でアドレスエラーの例外を、SR の T ビットでトレースの例外を起こします（C68K は起こしません）。
