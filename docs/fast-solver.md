# 高速版 solver（src/petad_fast_solver.h）

`petad_fast::solve` は `petad::solve_reference`（2026-11-04 版 petad の solve と同じ手順）と、成否・エラー文・出力4配列（selected / keep_ties / vd_value / vd_depth）が同じになるように書いた別実装。upstream の solver ヘッダーは使わない。

## 出どころ

- Fable 5.2 による3回目の依頼（2026-12-08、6件）の候補 r3-bold-2 をそのまま使っている。
- 依頼のスクリプトと生の出力（候補の説明と証明を含む）、採用しなかった候補のヘッダーは、公開版のリポジトリには入れていない（`PROVENANCE.md`）。

## 何を変えたか（要点）

- φ(v)=v^1 の対称性で、player 1 側の positive・avoid_checks・certify を player 0 側の像として省く。値と方策は局面単位で持つ。
- 相互王手と cores は、被王手局面とその子だけの部分グラフで求める（全状態 Kosaraju 3回が不要）。
- leaf は局面ごとに1イベント（最大値）へ畳み、level 降順・局面昇順の計数ソートで reference と同じ admit 順にする。
- 証明で「決して失敗しない」と示した検査（solve 内の正値循環、canonical certify、ties の2回目）は省く。このうち solve 内の正値循環と ties の2回目は、`-DPETAD_FAST_PARANOID` で実行させられる。
- 正値循環の SCC は局面単位の Tarjan で、根を「距離が未確定か 9999 以上の局面」に限る。限れない経路（signed depth の戻し）では全域を見る。

## 確かめたこと（2026-12-08、開発機・MSVC）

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

## 確かめたこと（2026-12-09、Linux・clang++ 18.1.3 / g++ 13.3）

クラウドの Linux（4コア）で確かめた。本番機の MSYS2 の clang とは版が違う。petad と oracle は `-flto` なしでビルドし、`test/e2e` だけは `-flto` 付きのビルドでも通した。

突き合わせ試験 `test/solver_diff`（`CXX=clang++ test/stress_candidate.sh`。乱数の分布が標準ライブラリで違うので、開発機とは別の入力になる）:

| ビルド | 件数 | 結果 |
|---|---|---|
| clang++、本番と同じ最適化フラグ（`-O3 -ffast-math -march=corei7-avx` など、`-flto` も）、seed 21・22 | 124.0万 | 一致 |
| 同じフラグに `-DPETAD_FAST_PARANOID`、seed 23 | 62.0万 | 一致（省いた検査は一度も失敗しない） |
| g++、`-O1 -fsanitize=address,undefined -D_GLIBCXX_ASSERTIONS`、seed 31 | 3.7万 | 一致。sanitizer の報告なし |

上の2行（186.1万件）は、解けた入力のうち、王手循環の core があるもの 約12.4万件、同点の制限があるもの 約5.2万件、signed depth の戻し経路を通るもの 2,952件を含む。`solver_diff` と `solver_bench` は、g++ と clang++ の `-Wall -Wextra` で警告が出ない。

petad 全体（`src/petad.cpp` を clang++ で mingw 向けにビルドし、wine で動かした。oracle は同じ commit のやねうら王を Linux 向けにビルドしたもの。手順は `test/e2e/setup_linux.sh`）。
当時の版の結果である。2026-12-12 以降の版では、wine 上の Checked の検査は `setup_failed` になり、「checked で fast が ref と一致」の項目だけが失敗する
（wine は Job のメモリ上限を保持しないため。README の「ビルド」）:

| 試験 | 規模 | 結果 |
|---|---|---|
| `test/e2e`（小さな局面16組、生成した定跡3本、失敗の経路） | 1,601項目 | 全部通過。ref / safe / fast / checked のどの方式でも、出力は oracle とバイト一致 |
| 同じ試験を、petad も oracle も `-flto` 付きでビルドして（`FLAGS_EXTRA=-flto test/e2e/setup_linux.sh`） | 1,601項目 | 全部通過。oracle の出力は `-flto` なしのものと同じ（expected.json と一致） |
| 生成器（`test/e2e/gen_fixture.cpp`）で作った定跡を load → ref で solve → write、fast は solve-compare | 229本、計39.3万局面（1本 400〜3,000局面） | 全部、出力が oracle とバイト一致し、fast は ref と一致。224本に depth が 9999 に飽和する局面、163本に王手循環の core、3本に同点の制限がある |
| 不具合の注入（1か所ずつ壊してビルドし、e2e に通す） | petad.cpp に14種、高速版 solver に4種 | petad.cpp の14種は全部 e2e が検出。高速版は2種を検出 |

高速版に注入した残りの2種（正値循環による同点の制限を外す、signed depth の戻し経路で方策を保証手に戻さない）は、e2e の定跡では通らない経路なので検出できない。どちらも `solver_diff` は最初の段（random、12局面）で不一致を出す。solver を変えたときは `solver_diff` が要る。

## Windows 実機での追加検証（2026-12-13）

本番機での認定の対象は、開発用リポジトリの commit ec88397（版 2026.12.12-checked2）からビルドした Checked の実行ファイルだけである。MSYS2 clang 22.1.8、LTO 有効。
24,812,661 局面で、全量・差分・異常時の出力が oracle と一致した。[実測と適用範囲](reports/windows-20261213.md)。

その後の変更（版 2026.12.13-checked3）では、`src/petad_fast_solver.h` と、Fast の識別子の材料である `src/solve_pipeline.h`・`src/output_compare.h` は変えていない。
この版も、同じ日に開発機で全量検証を通し、認定した。[実測と適用範囲](reports/windows-20261213-checked3.md)。

## 引き続き未確認の経路

- 「Conflicting positive guarantees」「Cannot interrupt own checks」の経路。生成器では reference でも一度も起きない。
- 実際の局面のグラフで、signed depth の戻し経路、depth が 9999 に届く長い一本道、双方が王手を続ける循環を通ること。e2e の定跡には無い（前の2つは `solver_diff` の合成グラフにはある）。

## 本番への入れ方

petad は起動時の solve 方式をビルド時に決める（`DEFAULT_SOLVER=Ref|Fast|Checked build_dev.sh OUT.exe`）。GUI は方式を指定しない。

1. 本番機で全量検証（`scripts/validate_full.py`。oracle・本番 petad・候補の ref/fast/checked・apply の経路が全部一致すること）。2026-12-13 に実施し、認定した。
2. `DEFAULT_SOLVER=Checked` で本番に入れる。2026-12-13 に認定した Checked が、本番機で稼働している。書き出しは ref の結果のままで、fast の一致は応答の `fast_check` と、世代ごとの記録（`petad_checked_log`）に残る。食い違っても失敗にはしない。
   2026-12-12 から、fast は別プロセスで走る（fast に何が起きても ref の結果と常駐に波及しない）。仕組み・設定・入れ方・戻し方は `docs/checked-solver.md`。
3. 定跡ごと（label ごと。例: book1・book2・book3）の各世代の記録が `docs/checked-solver.md` §11 の基準を満たしたら、`DEFAULT_SOLVER=Fast` への切り替えを検討する。自動では切り替わらない（判定は `scripts/fast_migration_report.py`、切り替えは人が別の exe を検証して配備する）。
