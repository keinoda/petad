# 初回コミットの出どころ

初回コミットは、2026-12-08 時点で本番に使われている petad の中身をそのまま写したもの。
本番機（SHOGI）の作業フォルダー（以下 `$YOSC`）から取った。

| リポジトリ内 | 元の場所 | SHA-256 |
|---|---|---|
| src/petad.cpp | tools/petad/petad.cpp（2026-11-04 02:45） | 5f48b034eb6e5da710d02b9605a85ca1319710c6595583f39b1529be56114b58 |
| build.sh（初回のみ。現在は開発用ラッパー） | tools/petad/build.sh | d65af0a9e29d15be9f80e00c0b11e7b91bd77657fbfc8aad1928d2ad394cf927 |
| tools/drive.py | tools/petad/drive.py | 8255db9ab17fb81171af9355df86e46bcf72eba02148f3f06f16684b493c0589 |
| tools/load_test.py | tools/petad/load_test.py | ce6953535adc9ca4ee6f2f21692ae9b97be6eaa060838ef473f484c0156d5391 |
| tools/make_variant.py | tools/petad/make_variant.py | 02c3682d509fbb82b0a2dead75052cbc848fab9726d947ef63f86c2ae975eb17 |
| solver/upstream/peta_shock_solver.h | upstream/YaneuraOu/source/book/peta_shock_solver.h（0f42139） | 23120b611b4b80e2742d64caed67333a595a794b9694af7cd8babe6f384edf64 |
| docs/*.md, docs/reports/* | YOSC 直下と reports/ | — |
| docs/analysis/fable-r2-synthesis.md | Fable 5.2 による検討24件の統合（2026-12-06） | — |

本番のバイナリ（リポジトリには入れない）:

| ファイル | 日時 | SHA-256 |
|---|---|---|
| runtime/petad/petad.exe | 2026-11-04 02:45 | c258409e37179a10fb5b62ea5ef4f9a5abb6b4f007c168f5a1cd3927fa1bb930 |
| runtime/material128/YO-MATERIAL.exe（oracle） | 2026-10-27 09:32 | 62ce95367e494aedc92a598d77c945d7bb97e0e0a4bf8521c493c4c9248bc4cd |

oracle との全量一致の記録は 2026-10-27 のもの（docs/reports/petad-tests-20261027.md）しかない。
11-04 の petad.cpp・petad.exe で一致を確かめた記録は見つかっていない。

## 後から加えたもの

| リポジトリ内 | 出どころ |
|---|---|
| src/petad_fast_solver.h | Fable 5.2 の3回目（2026-12-08）の候補 r3-bold-2 をそのまま（`solver/fast/candidates/r3-bold-2.h` と同じ）。選定の根拠は docs/fast-solver.md |
| src/platform.h、fast_check.h、output_compare.h、fingerprint.h、graph_io.h、ledger.h、build_info.h、packed_sfen_check.h | 2026-12-12 の checked 方式の改良で新しく書いたもの（docs/reports/checked-hardening-20261212.md）。src/petad.cpp は 11-04 版に、この改良の変更を加えたもの。Ref の solve の手順（solve_pipeline.h の solve_reference）と solver/upstream は変えていない |
| test/fast_check_test、test/graph_replay、test/integration、test/linux、test/tools、scripts/fast_migration_report.py、scripts/build_defines.sh | 同じ改良で加えた試験と道具 |
| test/e2e/ | e54dd1c 系列から統合。small.txt は手書き、ほかは gen_fixture.cpp で生成。expected.json は固定した upstream の Linux oracle の出力ハッシュ。apply 失敗後は Checked の再計算禁止仕様に合わせた。 |
