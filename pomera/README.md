# px68k-pomera: Pomera DM250 で動く X68000 エミュレータ

キングジムのポメラ DM250（Rockchip RK3128、Debian 13）で、シャープ X68000 のソフトを動かすためのエミュレータです。uraraworks 氏の px68k-libretro（WebX68k のコア）をポメラ向けに最適化したコアと、Pomera 専用のフロントエンド `px68k-pomera` を組み合わせています。

## できること

- **16MHz（XVI 相当）の設定で、実時間（100%）の速さで動きます。** 起動時の既定値は 16MHz です。
- 画面・音ありでスレッドを CPU コアに固定した状態では、**33MHz まで実時間（100%）の速さを維持できます**。このときのベンチマーク CHA2BEN（チャチャベンチ）は 0433 往復です（参考: XVI 実機 250、X68000 Z 127）。
- テキストコンソールで起動した場合は、GPU を使わずに表示コントローラ（VOP）へ直接出力し、CPU の負荷を抑えています（2026.12.29 以降）。
- **MIDI で外部音源を鳴らせます。** X68000 の MIDI ボード（CZ-6BM1）の出力を USB-MIDI 機器へ送ります。エミュレータの処理が一時的に遅れても、テンポは揺れません。
- **画面がちらつきません。** 動かしている間だけ、液晶のリフレッシュレートを X68000 の画面モード（55.46Hz・61.46Hz など）に合わせます。
- X68000 のフリーソフト（超連射 68K、男弾、SION II・IV、空手道、じょんぐ、ごーじゃすリバーシ、RC-System）と、シャープが無償公開したソフト（SX-WINDOW ver3.1、C Compiler PRO-68K ver2.1［XC］、Workroom SX-68K とそのツール集）を配布元からダウンロードし、起動可能なディスクイメージを作成するスクリプト `x68-get` があります。XC は修正パッチを適用して HDD イメージに格納するため、すぐに C のプログラムをコンパイルできます。
- Human68k の起動用 FD イメージや SASI HDD イメージを作るツール `mkfd.py` が付いています（Python だけで動きます）。

詳しい使い方は [MANUAL.md](MANUAL.md)（取扱説明書）を参照してください。設計の理由は MANUAL.md の[「構成」](MANUAL.md#構成)、計測値は[「クロックと動作速度の目安」](MANUAL.md#クロックと動作速度の目安)にあります。変更履歴は [CHANGELOG.md](CHANGELOG.md) にあります。

## 必要なもの

| 種類 | 内容 |
|---|---|
| 本体 | Pomera DM250（Debian 13。[pomera-dm250-image](https://github.com/yasoteien/pomera-dm250-image) の SD イメージで確認） |
| 実行に必要なパッケージ | `libsdl2-2.0-0`、`libasound2t64`、`libdrm2`、`python3`、`alsa-utils`、`keyd`（キーボードの入力に使います） |
| ソフトのダウンロードに必要なパッケージ | `lhasa`（LZH の展開）、`curl` |
| ビルドに必要なパッケージ（Pomera 上でビルドする場合） | `gcc`、`g++`、`make`、`libsdl2-dev`、`libasound2-dev`、`libdrm-dev` |
| 所属グループ | `video`・`render`・`input`・`audio` |
| 音（任意） | USB オーディオインターフェース |
| MIDI（任意） | USB-MIDI 機器と外部の MIDI 音源 |
| パッド（任意） | USB ゲームパッド |

音声・MIDI・コア実行のスレッドはリアルタイム優先度（SCHED_FIFO）で動かします。`audio` グループに rtprio 50 までの権限が必要です（pomera-dm250-image の 2026.12.12.1 以降は設定済みです）。

## インストール

### apt でインストールする

[pomera-dm250-image](https://github.com/yasoteien/pomera-dm250-image) の SD イメージには、[pomera-kernel](https://github.com/yasoteien/pomera-kernel) の apt リポジトリが設定されています。次のコマンドでインストールでき、以降は `sudo apt upgrade` で更新されます。

```bash
sudo apt update
sudo apt install px68k-pomera
```

### .deb パッケージからインストールする

[GitHub の Releases](https://github.com/yasoteien/px68k-pomera/releases) から `px68k-pomera_<バージョン>_armhf.deb` をダウンロードし、Pomera で次のように実行します。依存するパッケージも自動でインストールされます。

```bash
sudo apt install ./px68k-pomera_<バージョン>_armhf.deb
```

### ソースからビルドする

Pomera の SD イメージには gcc が入っていないため、別の Debian 機でクロスコンパイルし、.deb パッケージにして Pomera へコピーする方法をおすすめします。armhf のクロスコンパイラ（`gcc-arm-linux-gnueabihf`・`g++-arm-linux-gnueabihf`）と、armhf 版の開発用パッケージ（`libsdl2-dev:armhf`、`libasound2-dev:armhf`、`libdrm-dev:armhf`）をインストールしてから、次のように実行します。

```bash
git clone https://github.com/yasoteien/px68k-pomera.git
cd px68k-pomera/pomera
CROSS=arm-linux-gnueabihf- SYSROOT_LIB=/usr/lib/arm-linux-gnueabihf ./mkdeb.sh <バージョン>
```

`mkdeb.sh` は `make install` の結果を `px68k-pomera_<バージョン>_armhf.deb` にまとめます。できた .deb を Pomera へコピーし、上と同じ `sudo apt install ./px68k-pomera_<バージョン>_armhf.deb` でインストールします。

Pomera 上でビルドする場合は、`gcc`・`g++`・`make`・`libsdl2-dev`・`libasound2-dev`・`libdrm-dev` をインストールしてから `make && sudo make install` を実行します（この手順は動作を確認していません）。インストール先は `PREFIX`（既定は `/usr`）と `DESTDIR` で変えられます。

| インストール先 | 内容 |
|---|---|
| `/usr/bin/` | `px68k-pomera`、`drmhz`、`x68`、`x68-get` |
| `/usr/lib/px68k-pomera/` | コア `px68k_libretro.so`、`system/`（ROM・Human68k）、`tools/mkfd.py`、`x68/POWEROFF.R` |
| `/usr/share/doc/px68k-pomera/` | この README、MANUAL.md、CHANGELOG.md、COPYING、fmgen の readme、Cyclone の README とライセンス |

## 最初の起動

テキストコンソール（X を起動していない状態）で操作します。

1. Human68k を起動します。`A>` が出たら X68000 のコマンドが使えます。

   ```bash
   x68
   ```

   終了するときは、Human68k で `POWEROFF` と入力するか、ESC を 2 秒押し続けます。

2. ダウンロードできるソフトの一覧を見ます。

   ```bash
   x68-get list
   ```

3. 超連射 68K をダウンロードして起動します。

   ```bash
   x68-get ch68
   ch68
   ```

   `x68-get` は、ソフトの名前だけで起動できるスクリプトを `~/.local/bin` に作成します（`~/.local/bin` が PATH に無い場合は追加するか、`x68 ch68` で起動します）。

   ほかのソフトの名前と起動のコマンドは [SOFTWARE.md](SOFTWARE.md) の表にあります。

MIDI 音源を鳴らす場合は、`amidi -l` で MIDI デバイス名を調べ、`X68MIDI` で指定します。

```bash
X68MIDI=hw:1,0,0 x68 rcsystem
```

### x68 で直接起動する

| コマンド | 動作 |
|---|---|
| `x68` | Human68k 3.02 だけで起動します。`POWEROFF` と入力すると終了します |
| `x68 <FD イメージ>`・`x68 <.m3u>` | 指定した FD イメージまたは `.m3u` で起動します。同じ名前の `.hdf` があれば C: として接続します |
| `x68 <名前> 24` | クロックを指定して起動します（既定 16MHz。Human68k だけの時は `x68 human 24`） |

音声・MIDI の設定は環境変数 `X68AUDIO`・`X68MIDI`・`X68MIDITYPE` で、そのほかのオプションは `X68OPTS` で指定します。どの状態からでも、ESC を 2 秒押し続けるか、パッドの SELECT と START を同時に 2 秒押すと終了します。詳しくは MANUAL.md の「[起動する: x68](MANUAL.md#起動する-x68)」を参照してください。

## ライセンス

- このリポジトリのコード（コアへの改変と `pomera/` 以下のフロントエンド・スクリプト・ツール）は **GPL-2.0** です（リポジトリの `COPYING`）。
- 68000 の CPU コア Cyclone（`m68000/cyclone/`）は、[notaz/cyclone68000](https://github.com/notaz/cyclone68000) の commit `fe89d4e` を取り込んだものです（Copyright (c) 2004,2011 FinalDave、Copyright (c) 2005-2011 Gražvydas "notaz" Ignotas）。GPL-2.0 と MAME License の二重ライセンスで、このリポジトリでは **GPL-2.0** を選んで使っています（`m68000/cyclone/License.txt`・`License-GPLv2.txt`）。
- コアの元になったけろぴー（WinX68k）と fmgen には、それぞれ独自の条件があります。fmgen は「由来を明記する」「配布はフリーソフトとする」「改変したソースを配布するときは改変の内容を明示する」「`fmgen/readme.txt` を改変せずに添付する」などが条件です。このリポジトリは無償で、ソースを付けて配布しています。改変の内容は [MANUAL.md の「コアへの改変内容」](MANUAL.md#コアへの改変内容) に一覧があります。
- `pomera/system/` の IPL-ROM・CGROM・Human68k 3.02 は、シャープ株式会社ほか権利各社のご好意により無償公開されたソフトウェアです。利用条件は [`pomera/system/許諾条件.txt`](system/許諾条件.txt) のとおりで、**シャープ X シリーズとそのエミュレータ上でのみ利用でき、営利を目的とする行為は禁止されています**。
- `x68-get` でダウンロードするソフトはこのリポジトリに含まれていません。各作品の利用条件は、ダウンロード時に `~/x68k/docs/<名前>/` に保存される説明書に従ってください。

## 謝辞

このエミュレータは、多くの方の成果の上に成り立っています。

- けんじょ氏: X68000 エミュレータ「けろぴー」（WinX68k）
- NONAKA Kimihiro 氏: けろぴーを UNIX/X11 へ移植した xkeropi
- hissorii 氏: けろぴーを移植した PX68K
- kenyahiro 氏: PX68K への新しい C68K コアの取り込み
- uraraworks 氏: WebX68k とそのコアである px68k-libretro（このリポジトリのベース）
- cisc 氏: FM 音源の実装 fmgen
- FinalDave 氏・notaz 氏: ARM 向けの 68000 CPU コア Cyclone（Pomera 用）
- Stephane Dallongeville 氏ほか: 68000 の CPU コア C68K（Yabause 由来）
- Karl Stenerud 氏: 68000 の CPU コア Musashi
- シャープ株式会社ほか権利各社と、X68000 のソフトを無償公開した作者の皆様
