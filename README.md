# px68k-pomera

Pomera DM250（Debian 13）で動く X68000 エミュレータです。uraraworks 氏の [px68k-libretro](https://github.com/uraraworks/px68k-libretro)（WebX68k のコア）をポメラ向けに最適化したコアと、Pomera 専用のフロントエンドで構成されています。Pomera 用の 68000 の CPU コアには、ARM アセンブリで実装された Cyclone（FinalDave 氏・notaz 氏）を使っています。

- 概要・インストール・ライセンス: [pomera/README.md](pomera/README.md)
- 取扱説明書: [pomera/MANUAL.md](pomera/MANUAL.md)
- `x68-get` で入るソフトと起動のコマンドの一覧: [pomera/SOFTWARE.md](pomera/SOFTWARE.md)
- 上流（px68k-libretro）の README: [README-libretro.MD](README-libretro.MD)・[README-libretro-JP.MD](README-libretro-JP.MD)

ライセンスは GPL-2.0（[COPYING](COPYING)）です。Cyclone は GPL-2.0 と MAME License の二重ライセンスで、このリポジトリでは GPL-2.0 を選んで使っています。fmgen と、同梱している IPL-ROM・CGROM・Human68k には別のライセンス（利用条件）が適用されます。詳しくは [pomera/README.md](pomera/README.md) を参照してください。
