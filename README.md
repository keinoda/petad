# petad

petad は、将棋の定跡（やねうら王の YBB 形式）をメモリに保持し、採掘で増えた・変わった局面だけを反映してペタショック化する常駐プログラムです。

やねうら王の `makebook peta_shock` は、実行のたびに定跡全体を読み込んでグラフを作り直します。petad は常駐してグラフを持ち続け、新しい snapshot との差分だけを反映します。正しさの基準（oracle）は、**同じ入力に対するやねうら王の `makebook peta_shock` の出力とバイト単位で一致すること**です。

- 約2,481万局面の実際の定跡で、Checked の solve は約155秒でした（2026-12-13、Windows 実機。[記録](docs/reports/windows-20261213.md)）。
- 解く部分（solver）は、やねうら王の solver を改変せずに使う **Ref** と、同じ結果を返すように書いた別実装の **Fast** を持ちます。
- 現在の本番用の構成は **Checked** です。Ref の結果だけを書き出し、Fast を別プロセスで走らせて全局面の結果を照合し、記録を残します。Fast に何が起きても、書き出す結果と常駐プロセスには影響しません。

## 状態

| 項目 | 状態 |
|---|---|
| Checked（Ref の結果を書き出す） | 2026-12-13 に Windows 実機で認定。24,812,661 局面、必須の検査 147 件すべて合格（[記録](docs/reports/windows-20261213.md)） |
| Fast 単独での運用 | 未移行。Checked の照合記録が[基準](docs/checked-solver.md)（§11）を満たすまで移行しない。自動では切り替わらない |
| 対応環境 | 本番は Windows（MSYS2 の clang）。Linux のビルドは試験用 |

認定は、検証したその実行ファイル（SHA-256 が一致するもの）だけが対象です。ソースが同じでも、ビルドし直したファイルは改めて検証が必要です。

## 方式

| 方式 | 書き出しに使う結果 | 用途 |
|---|---|---|
| Ref | やねうら王の solver による計算 | 比較の基準 |
| Checked | Ref | Fast を子プロセスで実行し、全局面の出力4配列を照合して記録する |
| Fast | 高速版 | 単独での性能評価。自動移行なし |

Checked の `ok:true` は Ref の計算が成功したことを表します。Fast との一致は、応答の `fast_check.identical` と `verified` で別に確かめます。詳しくは [Checked の設計・運用](docs/checked-solver.md) を参照してください。

## 使い方

petad は標準入力から1行1命令を受け取り、命令ごとに1行の JSON を返します。

```
threads N | load PATH | apply PATH | solve | write PATH | verify-graph | stats | quit
```

- `load` は snapshot 全体を読み、`apply` は次の snapshot との差分を反映します。`solve` のあと `write` で結果を書き出します。
- 命令と応答の全体は [src/petad.cpp](src/petad.cpp) の冒頭と [docs/checked-solver.md](docs/checked-solver.md)（§4〜§6）にあります。
- 本番では、採掘を管理する GUI が petad を子プロセスとして起動します。GUI と採掘プログラムはこのリポジトリには含みません。

## ビルド

やねうら王のソースは含みません。[upstream.lock](upstream.lock) が指定するコミットの作業コピーを別に用意してください。oracle と petad は、同じ作業コピー・同じ条件でビルドします。

### Windows（MSYS2 MinGW64）

clang、lld、Git、Python 3.12 を使います。環境変数 `YOSC` に、次の配置を持つフォルダーを設定します。

```
$YOSC/upstream/YaneuraOu/                    upstream.lock のコミットの作業コピー
$YOSC/upstream/YaneuraOu/obj-material128/    oracle をビルドしたときのオブジェクト（条件は build_dev.sh の FLAGS）
$YOSC/runtime/...                            本番の oracle・petad・定跡（全量検証のときだけ読む）
```

```bash
export YOSC=/c/path/to/YOSC
bash build.sh
python test/e2e/run.py --petad build/petad_checked.exe
```

- `build.sh` は開発用の Checked を `build/petad_checked.exe` に作ります。本番の場所へは出力しません。
- 別の方式は `DEFAULT_SOLVER=Ref bash build_dev.sh build/ref.exe` のように、出力先を明示して作ります（直接呼ぶ場合の既定は Ref）。
- [小規模 E2E](test/e2e/run.py) は、固定した小さな入力で全量・差分・異常時の動作を確かめます。`--oracle PATH` を付けると、実際の oracle とも比べます。

### Linux（試験用）

`YANEURAOU` に upstream.lock のコミットのクリーンな作業コピーを、`WORK` にリポジトリの外の作業フォルダーを設定します。clang（lld）と g++ を使います。Windows 用 exe の試験には、加えて MinGW-w64 と wine を使います。

```bash
bash test/linux/build_linux.sh "${WORK:?}" release
python3 test/integration/run_tests.py --bin "$WORK/bin" --work "$WORK/it"
python3 test/integration/test_validate.py --linux-work "$WORK" --work "$WORK/vt"
```

`asan`・`tsan`・`mingw` を指定すると、サニタイザー付きと Windows 用（wine で実行）もビルドします。小規模 E2E を Linux で動かす準備は [test/e2e/setup_linux.sh](test/e2e/setup_linux.sh) です。

wine は Job のメモリ上限を保持しないため、wine 上の Checked は Fast の子プロセスを動かさず、検査は `setup_failed` で終わります（上限を確認できなければ動かさない、という仕様どおりの動作です）。このため、wine で小規模 E2E を動かすと「checked で fast が ref と一致」の項目だけが失敗します。試験に限って上限の確認を省くには、`setup_linux.sh` が作る `wine-run` の環境変数に `PETAD_ENABLE_TEST_HOOKS=1 PETAD_TEST_TRUST_JOB=1` を足します。

## 全量検証と認定（Windows 実機）

本番機で、実際の定跡と oracle を使って候補の実行ファイルを検証します。採掘を保存して終了し、空きメモリ 12 GiB 以上と、定跡の10倍以上の空きディスクを確かめてから実行します。

```
set YOSC=C:\path\to\YOSC
scripts\validate_on_shogi.cmd
```

- 候補を1つビルドし、そのファイル自体を検証します。先に小規模 E2E を実行し、失敗したら全量には進みません。
- 必須の検査がすべて実行されて合格したときだけ `CERTIFIED.json` を出します。1つでも省略・不合格があれば `NOT_CERTIFIED.json` です。
- 全量の試験は長時間かかります（2026-12-13 の実測は約97分）。
- スクリプトは検証までで、本番への配備はしません。入れ方と戻し方は [docs/checked-solver.md](docs/checked-solver.md) §10 にあります。
- Python の場所は環境変数 `PY` で指定できます（既定は `py`）。スクリプト名の SHOGI は、開発時の本番機の名前です。

## 資料

| 資料 | 内容 |
|---|---|
| [docs/checked-solver.md](docs/checked-solver.md) | Checked の動作の保証、仕組み、設定、記録、検証と認定、配備と切り戻し、Fast 移行の判定基準、既知の限界 |
| [docs/fast-solver.md](docs/fast-solver.md) | 高速版 solver の出どころ、アルゴリズムの要点、検証 |
| [docs/INCREMENTAL_PETA_DESIGN.md](docs/INCREMENTAL_PETA_DESIGN.md) | 差分更新の設計と実装（[要件メモ](docs/INCREMENTAL_PETA.md)、[レビュー](docs/INCREMENTAL_PETA_REVIEW.md)） |
| [docs/analysis/fable-r2-synthesis.md](docs/analysis/fable-r2-synthesis.md) | solve の手順の分析（省略できる検査の証明など。ソースのコメントが参照している） |
| [docs/reports/](docs/reports/) | 検証記録: [2026-10-27 の試験](docs/reports/petad-tests-20261027.md)、[障害試験](docs/reports/checked-hardening-20261212.md)、[追加レビューへの対応](docs/reports/checked-review-fixes-20261212.md)、[Windows 実機での認定](docs/reports/windows-20261213.md) |
| [PROVENANCE.md](PROVENANCE.md) | 各ファイルの出どころ、公開版に含めなかったもの、記録に出てくるコミット ID の対応 |

設計資料と検証記録は、書かれた時点の内容のまま収めています。読むときは次の点に注意してください。

- `petad_dev` は、公開前の開発用リポジトリの名前です。記録に出てくるコミット ID は開発用リポジトリのもので、このリポジトリとの対応は [PROVENANCE.md](PROVENANCE.md) にあります。
- SHOGI は本番機、X3 は開発機の名前です。
- `tools/petad/`、`runtime/`、`reports/` などのパスは、本番機の作業フォルダー（`$YOSC`）の中の場所です。このリポジトリに無いファイルを指していることがあります。

## フォルダー構成

| フォルダー | 中身 |
|---|---|
| `src/` | petad 本体 |
| `solver/upstream/` | やねうら王の solver ヘッダーの写し（やねうら王なしの試験と、upstream.lock との照合に使う） |
| `scripts/` | 全量検証、Fast 移行の判定（報告のみ）、ビルド識別情報の埋め込み |
| `test/solver_diff/`、`test/solver_bench/` | solver 単体の突き合わせ試験と合成ベンチ |
| `test/e2e/` | 小さな定跡での petad 全体の回帰試験 |
| `test/integration/`、`test/fast_check_test/`、`test/scale_check/` | 常駐処理・隔離した検査・検証スクリプトの試験、本番規模の合成データでの試験 |
| `tools/` | 差分入力の生成と負荷試験（初期の道具） |

## ライセンス

GNU General Public License version 3（[LICENSE](LICENSE)）。

petad は[やねうら王](https://github.com/yaneurao/YaneuraOu)（GPL v3）のソースを取り込んでビルドし、そのオブジェクトとリンクします。`solver/upstream/peta_shock_solver.h` は、やねうら王のファイルをそのまま写したものです。`src/petad.cpp` の読み込み・変換・書き出しは、やねうら王の `makebook2025.cpp` の処理を、意味を変えずに移植したものです。

`src/petad_fast_solver.h` は、生成 AI が書いた候補を突き合わせ試験で選び、そのまま組み込んだものです。経緯は [docs/fast-solver.md](docs/fast-solver.md) と [PROVENANCE.md](PROVENANCE.md) に記録しています。
