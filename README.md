# petad_dev

petad（常駐する差分ペタショック化）の開発用リポジトリ。

- 正しさの基準: 同じ snapshot に対する oracle `YO-MATERIAL.exe makebook peta_shock` の出力とバイト一致すること。
- やねうら王本体は入れない。`upstream.lock` の作業コピー（oracle と同じもの）を参照してビルドする。
- 本番の petad は SHOGI の `$YOSC/runtime/petad/petad.exe`。GUI（`tools/gui_workflow.py`）が子プロセスとして起動し、1行の命令と1行の JSON 応答でやり取りする。

| フォルダ | 中身 |
|---|---|
| src/ | petad 本体。`solve_pipeline.h`（reference の solve 手順）、`petad_fast_solver.h`（高速版 solver）、`fast_check.h`（checked 方式: 高速版を別プロセスで走らせて突き合わせる）、`ledger.h`（世代ごとの記録）、`platform.h`（OS 依存の部分） |
| solver/upstream/ | 本家 solver ヘッダーの写し（`upstream.lock` の SHA と一致させる） |
| test/ | 突き合わせ試験 `solver_diff`、合成ベンチ `solver_bench`（X3 の MSVC でビルド: `test\build_msvc.cmd`）。`fast_check_test`（checked 方式の単体試験）、`scale_check`（本番規模の合成グラフで、別プロセスでの検査の時間とメモリを測る）、`integration/`（常駐させて動かす結合試験。Linux）、`linux/`（Linux でのビルド）、`tools/ybb_gen`（合成 snapshot） |
| scripts/ | SHOGI での全量検証と認定（`validate_on_shogi.cmd`）、Fast 単独移行の判定（`fast_migration_report.py`） |
| tools/ | 差分入力の生成・負荷試験 |
| docs/ | 設計・レビュー・検証記録・分析。高速版は `docs/fast-solver.md`、checked 方式と本番への入れ方は `docs/checked-solver.md`、経緯と試験結果は `docs/reports/` |

ビルド（SHOGI の MSYS2）: `DEFAULT_SOLVER=Ref|Fast|Checked ./build_dev.sh OUT.exe`。GUI は solve の方式を指定しないので、本番はこの既定で解く。
本番へ入れる exe は、`scripts/validate_on_shogi.cmd` が認定（`CERTIFIED.json`）したものに限る（`docs/checked-solver.md` §8・§10）。

Linux での試験（本番のデータ・exe は使わない。upstream は読むだけ）:

```
test/linux/build_linux.sh WORK release asan tsan mingw      # oracle・petad・試験用の道具をビルド
python3 test/integration/run_tests.py --bin WORK/bin --work WORK/it [--variant asan|tsan|mingw]
python3 test/integration/test_validate.py --linux-work WORK --work WORK/vt   # 検証スクリプト自身の試験
```

出どころは `PROVENANCE.md`。
