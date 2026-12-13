# x68-get でダウンロードできるソフト

<!-- この表は pomera/tools/gen_softlist.py が pomera/scripts/x68-get の一覧（SOFTLIST）から生成したものです。修正するときは一覧を編集して再生成してください。 -->

表の「入れるコマンド」でダウンロードし、「起動のコマンド」で起動します。使い方の詳細は [MANUAL.md](MANUAL.md#ソフトをダウンロードする-x68-get) を参照してください。

| 起動のコマンド | ソフト名 | ジャンル・中身 | 入れるコマンド | 備考 |
|---|---|---|---|---|
| `ch68` | 超連射 68K | 縦スクロールシューティング | `x68-get ch68` | HDD を使う（ch68.hdf。リプレイを保存するため）。キーボードかパッド |
| `otoko` | 男弾 | 縦スクロールシューティング（FD 版） | `x68-get otoko` | キーボードかパッド |
| `otoko_g7` | 男弾（新版） | 縦スクロールシューティング（ZMUSIC で音楽あり） | `x68-get otoko_g7` | otoko も一緒にダウンロードする（ZMUSIC などを取り出すため） |
| `sion2` | SION II | 3D シューティング | `x68-get sion2` | ディスク 2 枚（sion2.m3u） |
| `sion4` | SION IV | 3D ポリゴンシューティング | `x68-get sion4` |  |
| `karatedo` | 空手道 | 格闘 | `x68-get karatedo` | パッドが必要 |
| `jong` | じょんぐ | 麻雀 | `x68-get jong` | マウスで操作する |
| `greversi` | ごーじゃすリバーシ | リバーシ | `x68-get greversi` | HDD を使う（greversi.hdf。約 12MB で FD に収まらないため） |
| `rcsystem` | RC-System | MIDI 演奏 | `x68-get rc` | MIDI 機器が必要。曲データは `x68-get rc <曲データディレクトリ>` で追加する |
| `sxwindow` | SX-WINDOW ver3.1 | シャープが無償公開したウインドウシステム | `x68-get sxwindow` | ディスク 2 枚（sxwindow.m3u）。マウスで操作する |
| `xc` | C Compiler PRO-68K ver2.1（XC） | シャープが無償公開した C コンパイラ。修正パッチを適用して C:\XC に置く | `x68-get xc` | HDD を使う（xc.hdf）。プロンプトで作業し、`POWEROFF` で終了する |
| `sxkit` | Workroom SX-68K | SX-WINDOW 開発キット | `x68-get sxkit` | HDD を使う（sxkit.hdf）。ディスク 2 枚（sxkit.m3u）。XC と SX-WINDOW も一緒にダウンロードする。`POWEROFF` で終了する |
| `sxtools` | SX-WINDOW 開発キット用ツール集 | SX-WINDOW 上のインストーラで HDD にインストールして使う | `x68-get sxtools` | sxkit の HDD を使う。ディスク 2 枚（sxtools.m3u）。sxkit も一緒にダウンロードする。`POWEROFF` で終了する |

- 起動のコマンドは、`x68-get` が `~/.local/bin` に作る起動スクリプトです。`~/.local/bin` が PATH に無い時は `x68 <名前>` で起動します（名前は起動のコマンドと同じ。例 `x68 ch68`・`x68 rcsystem`）。
- 「HDD を使う」ソフトは、FD イメージと同じ名前の HDD イメージ（`.hdf`）を C: として接続します。「ディスク 2 枚」のソフトは、`.m3u` の 1 枚目をドライブ 0、2 枚目をドライブ 1 に入れて起動します。
