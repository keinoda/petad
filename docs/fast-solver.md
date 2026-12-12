# 高速版 solver（src/petad_fast_solver.h）

`petad_fast::solve` は `petad::solve_reference`（2026-11-04 版 petad の solve と同じ手順）と、成否・エラー文・出力4配列（selected / keep_ties / vd_value / vd_depth）が同じになるように書いた別実装。upstream の solver ヘッダーは使わない。

## 出どころ

- Fable 5.2 による3回目の依頼（`analysis/fable_r3.py`、2026-12-08、6件 $12.77）の候補 r3-bold-2 をそのまま使っている。
- 説明と証明は `analysis/r3/out/r3-bold-2.md`。他の候補は `solver/fast/candidates/`（bold-1 は出力上限で途中切れ）。

## 何を変えたか（要点）

- φ(v)=v^1 の対称性で、player 1 側の positive・avoid_checks・certify を player 0 側の像として省く。値と方策は局面単位で持つ。
- 相互王手と cores は、被王手局面とその子だけの部分グラフで求める（全状態 Kosaraju 3回が不要）。
- leaf は局面ごとに1イベント（最大値）へ畳み、level 降順・局面昇順の計数ソートで reference と同じ admit 順にする。
- 証明で「決して失敗しない」と示した検査（solve 内の正値循環、canonical certify、ties の2回目）は省く。このうち solve 内の正値循環と ties の2回目は、`-DPETAD_FAST_PARANOID` で実行させられる。
- 正値循環の SCC は局面単位の Tarjan で、根を「距離が未確定か 9999 以上の局面」に限る。限れない経路（signed depth の戻し）では全域を見る。

## 確かめたこと（2026-12-08、X3・MSVC）

突き合わせ試験 `test/solver_diff`（reference と safe・fast の成否・エラー文・4配列）:

| 試験 | 件数 | 結果 |
|---|---|---|
| 短い試験（seed 11、12/40/200局面） | 6万 | 一致 |
| random（seed 21〜23、12/40/200局面、2000局面） | 96万 | 一致 |
| edge（範囲外の leaf・同じ子への重複手・自己ループ多め） | 90万 | 一致 |
| chain（1万〜2万局面の一本道と、その先の循環） | 1,000 | 一致 |
| 長い試験（random・edge・chain）を `-DPETAD_FAST_PARANOID` で | 186.1万 | 一致（省いた検査は一度も失敗しない） |

長い試験は計 186.1万件。解けた入力のうち、王手循環の core があるもの 約12.4万件、同点の制限（keep_ties=0）があるもの 約5.2万件、signed depth の戻し経路を通るもの 2,983件、有限の depth が 9000〜9998 になるもの 166件を含む。

合成ベンチ `test/solver_bench`（300万局面、1方式ずつ別プロセス）:

| 形 | reference | fast | solve で増えた確保量 ref → fast |
|---|---|---|---|
| 既定（王手 3%、戻り 0.2%） | 19.9秒 | 0.96秒 | 311MB → 79MB |
| 王手 10%、戻り 5%、同点多め（core 272） | 15.9秒 | 0.80秒 | 312MB → 80MB |

## まだ確かめていないこと

- 本番の clang ビルド（`build_dev.sh`）。X3 では MSVC の構文確認と試験だけ。
- 本番規模の実データ（2,480万局面）での oracle とのバイト一致と、実際の秒数。`scripts/validate_on_shogi.cmd` を SHOGI で、採掘を止めて動かす。
- 「Conflicting positive guarantees」「Cannot interrupt own checks」の経路。生成器では reference でも一度も起きない。

## 本番への入れ方

petad は起動時の solve 方式をビルド時に決める（`DEFAULT_SOLVER=Ref|Fast|Checked build_dev.sh OUT.exe`）。GUI は方式を指定しない。

1. SHOGI で全量検証（oracle・本番 petad・dev の ref/fast/checked・apply の経路が全部一致すること）。
2. `DEFAULT_SOLVER=Checked` で本番に入れる。書き出しは ref の結果のままで、fast の一致は応答の `fast_check` と、世代ごとの記録（`petad_checked_log`）に残る。食い違っても失敗にはしない。
   2026-12-12 から、fast は別プロセスで走る（fast に何が起きても ref の結果と常駐に波及しない）。仕組み・設定・入れ方・戻し方は `docs/checked-solver.md`。
3. book1/book2/book3 の各世代の記録が `docs/checked-solver.md` §11 の基準を満たしたら、`DEFAULT_SOLVER=Fast` への切り替えを検討する。自動では切り替わらない（判定は `scripts/fast_migration_report.py`、切り替えは人が別の exe を検証して配備する）。
