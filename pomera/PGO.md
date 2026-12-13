# PGO（プロファイルを使った最適化）で組む

Pomera 用のコア（`px68k_libretro.so`）は、Pomera で実際に動かして集めたプロファイル（`.gcda`）を使って組めます。既定では使いません。使う時だけ `PGO=use` を付けます。

## プロファイルを使って組む

`pomera/pgo/` に置いたプロファイルで組みます。

```sh
cd pomera
make clean
PGO=use CROSS=arm-linux-gnueabihf- SYSROOT_LIB=/usr/lib/arm-linux-gnueabihf ./mkdeb.sh <バージョン>
```

- `pomera/pgo/` のプロファイルは、次の条件で集めた物です。
  - ソース: commit 782c919
  - コンパイラ: `arm-linux-gnueabihf-gcc` 14.2.0（Debian 14.2.0-19）
  - 68000 コア: Cyclone（Pomera 用の既定）
- プロファイルを集めた時からソースが変わっていると、`-Werror=coverage-mismatch` で組み立てが止まります。その時は、下の手順でプロファイルを集め直してください。
- コンパイラの版が違うと、プロファイルは使われません。
- `.gcda` のファイル名は、ソースの木からの相対パスで決まります（`-fprofile-prefix-path`）。そのため、木をどこに置いても使えます。
- PGO を付けた物と付けない物は、同じ生成物（`.o`）を使い回せません。切り替える時は `make clean` してから組みます（`mkdeb.sh` は clean しません）。

## プロファイルを集める

1. プロファイルを書き出す版を組みます。`PGO_DIR` には、**Pomera の上で** `.gcda` を書き出す場所を絶対パスで指定します。

   ```sh
   cd pomera
   make clean
   PGO=gen PGO_DIR=/home/<ユーザー>/work/pgo-data CROSS=arm-linux-gnueabihf- SYSROOT_LIB=/usr/lib/arm-linux-gnueabihf ./mkdeb.sh <バージョン>
   ```

2. できた .deb を Pomera に入れ、普段どおりに動かします。終了した時に `PGO_DIR` に `.gcda` が書き出されます。何度動かしても、同じファイルに足し込まれます。計数のぶん動きが遅くなりますが、画面なし（`--headless --seconds <秒>`）で動かしても、画面に出して遊んでも構いません。

   `pomera/pgo/` のプロファイルは、次の 3 本を画面なし・音なし（`X68AUDIO=null`）・16MHz で動かして集めました。

   | ソフト | 動かした時間 | 内容 |
   |---|---|---|
   | 超連射 68K | 80 秒 | ゲーム中（入力を自動で入れて遊ばせた） |
   | チャチャベンチ | 25 秒 | ベンチの本体 |
   | RCP のパネル（rc_hightime） | 60 秒 | 曲の再生中 |

   入力を自動で入れる道具は、このリポジトリには含みません。

3. `PGO_DIR` の `.gcda` をすべて `pomera/pgo/` に写します（前の物は消して入れ替えます）。
4. 上の「プロファイルを使って組む」の手順で組み直します。

FM 音源の合成は別のスレッドで動くので、計数は `-fprofile-update=atomic` で取ります。
