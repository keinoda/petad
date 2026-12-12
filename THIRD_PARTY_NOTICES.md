# 第三者のソフトウェアの表示

petad 自体のライセンスは GNU General Public License version 3 以降（[LICENSE](LICENSE)。SPDX: `GPL-3.0-or-later`）。
Copyright (C) 2026 478 (shuhei-kc)

「以降」は、このリポジトリで書いたコードについての選択である。やねうら王から移植した部分は、やねうら王のライセンス（GPL v3）に従う。
やねうら王とリンクしてビルドした実行ファイルは、全体として GPL v3 で配布する。

ほかのプロジェクトから写した・移植したコードと、その著作権表示・ライセンスを以下に示す。

## やねうら王

- 配布元: https://github.com/yaneurao/YaneuraOu
- 元にしたコミット: `0f421391ae311df9df57dcfcb2b4a78a1972bdf8`（[upstream.lock](upstream.lock)）
- 著作者: yaneurao（やねうら王プロジェクト）と貢献者。下に挙げた元のファイルには、ファイルごとの著作権表示は無い。
- ライセンス: GNU General Public License version 3（[LICENSE](LICENSE) と同じ本文）。やねうら王の README の記載:

> やねうら王プロジェクトのソースコードはStockfishをそのまま用いている部分が多々あり、Apery/SilentMajorityを参考にしている部分もありますので、やねうら王プロジェクトは、それらのプロジェクトのライセンス(GPLv3)に従うものとします。

使っている箇所:

| このリポジトリ内 | やねうら王の元のファイル | 関係 |
|---|---|---|
| `solver/upstream/peta_shock_solver.h` | `source/book/peta_shock_solver.h` | そのままの写し（改変なし。git の blob `39012f7d5bc75963549875f884ac6099b78259af` と同じバイト）。試験が Ref の solver として使う。petad 本体は、やねうら王の作業コピーにある同じファイルを include する |
| `src/petad.cpp` | `source/book/makebook2025.cpp` | `PetaShock` の `read_book`・`convergence_check`・`make_output_moves`・`write_peta_shock_ybb_book` と YBB の読み書きを、出力が変わらないように移植し、常駐と差分更新のために改変した。移植 2026-10-27、変更 2026-11-04・2026-12-08・2026-12-12・2026-12-13 |
| `src/solve_pipeline.h` | `source/book/makebook2025.cpp` | `PetaShock::solve_repetition_game` の移植（2026-10-27 に `src/petad.cpp` の一部として移植し、2026-12-08 に切り出した）。このファイルには表示のヘッダーを入れていない（下の「ヘッダーを入れていないファイル」） |
| `src/packed_sfen_check.h` | `source/extra/sfen_packer.cpp` | ハフマン符号の表（`huffman_table`）の値と、復号の順序を写している。検査の処理は独自に書いた（2026-12-12） |
| `test/e2e/ybb.py`、`test/fast_check_test/fast_check_test.cpp` | `source/extra/sfen_packer.cpp` | 試験用の PackedSfen の符号化。同じ符号表の値（`huffman_table`。ybb.py は `huffman_table_piecebox` も）を写している。処理は独自に書いた |
| ビルドした実行ファイル | `source/` の全体 | `src/petad.cpp` と試験の道具（`test/tools/ybb_gen.cpp`、`test/e2e/gen_fixture.cpp`）は、やねうら王のヘッダーを include し、やねうら王のオブジェクトとリンクする。実行ファイルはやねうら王の派生物で、GPL v3 に従う |

やねうら王のソースそのものは、上の1ファイルを除いて、このリポジトリには含めていない。

### ヘッダーを入れていないファイル

`src/petad_fast_solver.h`・`src/solve_pipeline.h`・`src/output_compare.h` には、SPDX や著作権表示のヘッダーを入れていない。
この3ファイルのバイトから高速版 solver の識別子（`PETAD_FAST_SOLVER_ID`）を作っていて、1バイトでも変えると、
本番で積んでいる Fast の照合の実績が引き継がれなくなるためである。ライセンスと著作権表示はほかのソースと同じ
（GPL-3.0-or-later、Copyright (C) 2026 478 (shuhei-kc)）で、やねうら王との関係は次のとおり。

- `src/solve_pipeline.h`: 上の表のとおり、`PetaShock::solve_repetition_game` の移植。
- `src/petad_fast_solver.h`: やねうら王の solver（`peta_shock_solver.h`）と同じ結果を返すように書いた別の実装。やねうら王のコードは写していない。出どころは [PROVENANCE.md](PROVENANCE.md)。
- `src/output_compare.h`: 独自に書いたもの。

## xxHash

- 使っている箇所: `src/fingerprint.h` の `xxh64`。XXH64 のアルゴリズム（定数と手順）を、xxHash の仕様と実装に合わせて書き直したもの。
- 配布元: https://github.com/Cyan4973/xxHash
- ライセンス: BSD 2-Clause License

```
xxHash Library
Copyright (c) 2012-2021 Yann Collet
All rights reserved.

BSD 2-Clause License (https://www.opensource.org/licenses/bsd-license.php)

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

* Redistributions of source code must retain the above copyright notice, this
  list of conditions and the following disclaimer.

* Redistributions in binary form must reproduce the above copyright notice, this
  list of conditions and the following disclaimer in the documentation and/or
  other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## 参考にしたもの（コードは含まない）

- YBB（`YANE-BINBOOK-V1`）の形式: やねうら王の `source/book/makebook2025.cpp` と同じ形にしてある。`test/e2e/ybb.py` の YBB の書き出しは、
  形式に合わせて独自に書いた（やねうら王にも petad にも依らない経路で入力を作るため）。
- PackedSfen の駒箱の符号: やねうら王が cshogi に倣っている取り決め（駒箱の金を「後手の成銀」として書く）に合わせてある。cshogi のコードは含まず、依存もしない。
