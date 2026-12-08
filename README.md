# petad_dev

petad（常駐する差分ペタショック化）の開発用リポジトリ。

- 正しさの基準: 同じ snapshot に対する oracle `YO-MATERIAL.exe makebook peta_shock` の出力とバイト一致すること。
- やねうら王本体は入れない。`upstream.lock` の作業コピー（oracle と同じもの）を参照してビルドする。
- 本番の petad は SHOGI の `$YOSC/runtime/petad/petad.exe`。GUI（`tools/gui_workflow.py`）が子プロセスとして起動し、1行の命令と1行の JSON 応答でやり取りする。

| フォルダ | 中身 |
|---|---|
| src/ | petad 本体。`solve_pipeline.h`（reference の solve 手順）、`petad_fast_solver.h`（高速版 solver） |
| solver/upstream/ | 本家 solver ヘッダーの写し（`upstream.lock` の SHA と一致させる） |
| test/ | 突き合わせ試験 `solver_diff`、合成ベンチ `solver_bench`（X3 の MSVC でビルド: `testuild_msvc.cmd`） |
| scripts/ | SHOGI での全量検証（`validate_on_shogi.cmd`） |
| tools/ | 差分入力の生成・負荷試験 |
| docs/ | 設計・レビュー・検証記録・分析。高速版は `docs/fast-solver.md` |

ビルド（SHOGI の MSYS2）: `DEFAULT_SOLVER=Ref|Fast|Checked ./build_dev.sh OUT.exe`。GUI は solve の方式を指定しないので、本番はこの既定で解く。

出どころは `PROVENANCE.md`。
