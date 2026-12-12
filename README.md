# petad_dev

petad は将棋の定跡をメモリに保持し、変更された局面を反映してペタショック化する常駐プログラムです。開発時の正しさの基準は、同一入力に対するやねうら王の `makebook peta_shock` と出力がバイト単位で一致することです。

## 開発と本番の境界

このリポジトリには実験、運用資料、試験記録も含みます。公開時は必要なファイルを選び、[由来](PROVENANCE.md)とライセンスを確認してください。公開用に開発履歴を書き換える必要はありません。

| 方式 | 書き出しに使う結果 | 用途 |
|---|---|---|
| Ref | 従来の計算 | 比較基準 |
| Checked | Ref | Fast を子プロセスで実行し、全局面の4配列を照合 |
| Fast | 高速版 | 単独性能の評価。自動移行なし |

Checked の `ok:true` は Ref の計算成功を表します。高速版の一致は `fast_check.identical` と `verified` を別途確認してください。詳細は [Checked の設計・運用](docs/checked-solver.md) を参照してください。

## Windows での開発

MSYS2 の MinGW64、clang、lld、Git、Python 3.12 を使います。`upstream.lock` が指定するやねうら王の作業コピーとビルド済みの `obj-material128` が必要です。配置は既定で `$YOSC/upstream/YaneuraOu` です。別の環境では MSYS2 の `YOSC` を変更してください。

リポジトリ直下で実行します。通常のビルドと小規模試験は採掘を止めずに実施できます。

```bash
bash build.sh
python test/e2e/run.py --petad build/petad_checked.exe
```

- `build.sh` は開発用 Checked を `build/` に作成します。旧版の本番への直接出力は廃止しました。
- 別方式を試す場合は `DEFAULT_SOLVER=Ref bash build_dev.sh build/ref.exe` のように出力先を明示します。直接呼び出す場合の既定は Ref です。
- [E2E](test/e2e/run.py) は固定した小規模入力で全量、差分、異常時の動作を確認します。`--oracle PATH` で実際の基準エンジンとも比較できます。

## 認定と配備

SHOGI では採掘を保存終了し、空きメモリ 12 GiB 以上と定跡の10倍以上の空きディスクを確認してから `scripts\validate_on_shogi.cmd` を実行します。Windows では候補の小規模 E2E を先に実行します。失敗した場合は作業先の `e2e.log` を確認してください。

全量試験は長時間かかります。[2026-12-13 の実測](docs/reports/windows-20261213.md)は約97分でした。停止時間には保存と再開の時間も加わります。認定は `CERTIFIED.json` とハッシュが一致する実行ファイルだけが対象です。再ビルドしたファイルに認定を引き継ぎません。

## 開発資料

- [高速版のアルゴリズムと検証](docs/fast-solver.md)・[差分更新設計](docs/INCREMENTAL_PETA_DESIGN.md)
- [障害試験](docs/reports/checked-hardening-20261212.md)・[追加レビュー](docs/reports/checked-review-fixes-20261212.md)
- `src/` は本体、`solver/upstream/` は照合用の写しです。`solver/fast/candidates/` と `analysis/` は研究記録です。
- `test/solver_diff/` はソルバー単体の差分試験、`test/integration/` は常駐処理と検証スクリプトの試験です。

Linux では `YANEURAOU` に固定コミットのクリーンな作業コピーを、`WORK` にリポジトリ外の専用作業先を設定します。

```bash
bash test/linux/build_linux.sh "${WORK:?}" release
python3 test/integration/run_tests.py --bin "$WORK/bin" --work "$WORK/it"
python3 test/integration/test_validate.py --linux-work "$WORK" --work "$WORK/vt"
```
