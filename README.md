# petad

petad は、将棋の定跡（やねうら王の YBB 形式）をメモリに保持し、増えた・変わった局面だけを反映してペタショック化する常駐プログラムです。数千万局面の定跡でも、直した手や掘り足した局面を、次の対局や数局後までに反映できます。

やねうら王の `makebook peta_shock` は、実行のたびに定跡全体を読み込んでグラフを作り直します。petad は常駐してグラフを持ち続け、新しい snapshot との差分だけを反映します。正しさの基準は、**同じ入力に対するやねうら王の `makebook peta_shock` の出力とバイト単位で一致すること**です。

- 約2,481万局面の実際の定跡で、新しい snapshot の反映から書き出しまで約2分でした（Windows の開発機、3スレッド、採掘なし。増えたのは55局面）。最初の読み込みは約3分半です。同じ機械での `makebook peta_shock` は約15分でした（2スレッド）。[記録](docs/reports/windows-20261213-checked3.md)
- 解く部分（solver）は、やねうら王の solver を改変せずに使う **Ref** と、同じ結果を返すように書いた別実装の **Fast** を持ちます。
- 本番用の構成は **Checked** です。Ref の結果だけを書き出し、Fast を別プロセスで走らせて全局面の結果を照合し、記録を残します。Fast に何が起きても、書き出す結果と常駐プロセスには影響しません。

本番は Windows（MSYS2 の clang）で動かします。Linux のビルドは試験用で、petad の動作を手元で確かめるにはこちらが手軽です。

## 用語

| 用語 | 意味 |
|---|---|
| YBB | やねうら王の定跡のバイナリ形式（`YANE-BINBOOK-V1`） |
| snapshot | ある時点の定跡全体を書き出した YBB ファイル |
| 世代 | petad が snapshot を1つ反映した状態。`load`・`apply` が成功するたびに進む |
| 採掘 | 定跡の局面を探索して増やす作業。採掘プログラムと、それを管理する GUI はこのリポジトリには含みません |
| ペタショック化 | やねうら王の `makebook peta_shock`。定跡全体をグラフとして、末端の評価値から各局面の最善手と評価値を求め直す処理 |
| oracle | 正しさの基準にする、やねうら王のビルド（MATERIAL 版、128bit ハッシュキー。Windows では `YO-MATERIAL.exe`） |
| `YOSC` | Windows のビルドと全量検証が使う環境変数。やねうら王の作業コピー（`upstream/YaneuraOu`）を置くフォルダーを指す。本番機では、本番の配置（`runtime`）もここにある |
| Job | Windows のジョブオブジェクト。Checked は、Fast の子プロセスをこれに入れてメモリ上限を掛ける |
| ledger（記録） | Checked の solve 1回ごとに1行残す照合の記録（`petad_checked_log/ledger-<label>.jsonl`） |
| breaker | 子プロセスの異常が続いたときに、Fast の検査を休む仕組み |
| 本番機・開発機 | 採掘と GUI が動いている Windows の機械と、開発に使った別の Windows の機械 |

## クイックスタート（Linux）

必要なもの: clang（lld を含む）、g++、make、git、python3（3.8 以上）。CPU は AVX2 と BMI2 に対応していること。

```bash
git clone https://github.com/yaneurao/YaneuraOu.git ~/YaneuraOu
git -C ~/YaneuraOu checkout --detach 0f421391ae311df9df57dcfcb2b4a78a1972bdf8
export YANEURAOU=~/YaneuraOu WORK=~/petad-work      # WORK はリポジトリの外に置く

# 以下は petad のリポジトリの直下で実行する
bash test/linux/build_linux.sh "$WORK" release                                          # 約2分
python3 test/e2e/run.py --petad "$WORK/bin/petad_release" --oracle "$WORK/bin/oracle"   # 数十秒
```

`build_linux.sh` は、oracle（`$WORK/bin/oracle`）、起動時の方式が Checked の `petad_release`、Ref の `petad_ref_release`、試験用の道具を作ります。[小規模 E2E](test/e2e/run.py) は、固定した小さな入力で全量・差分・異常時の動作を確かめます。

手で動かすには、小さな入力を作って命令を送ります。

```bash
python3 test/e2e/ybb.py test/e2e/fixtures/opening.txt "$WORK/a.ybb"
rm -f "$WORK/out.ybb"   # write は既にあるファイルに上書きしない
printf 'load %s\nsolve\nwrite %s\nquit\n' "$WORK/a.ybb" "$WORK/out.ybb" | "$WORK/bin/petad_release"
```

起動直後の1行と、命令ごとの1行の JSON が出ます。`$WORK/out.ybb` が、同じ入力に対する `makebook peta_shock` の出力と同じバイト列になります。記録は、既定では実行ファイルと同じフォルダーの `petad_checked_log/` に書かれます。

## 方式

| 方式 | 書き出しに使う結果 | 用途 |
|---|---|---|
| Ref | やねうら王の solver による計算 | 比較の基準 |
| Checked | Ref | Fast を子プロセスで実行し、全局面の出力4配列を照合して記録する |
| Fast | 高速版 | 単独での性能評価。自動移行なし |
| safe | Ref から、必ず成功する検査を1回省いたもの | 試験用。`solver safe` 命令でだけ選べる |
| [incremental](docs/incremental-solve.md) | 前回の結果を一部再利用し、残りを Fast で計算 | 試験用。`solver incremental` を指定してから、同じプロセスで `apply` と `solve` を繰り返す |

起動時の方式はビルド時に決めます（`DEFAULT_SOLVER=Ref|Fast|Checked`）。応答の JSON では小文字（`"solver":"checked"`）で表します。

Checked の `ok:true` は Ref の計算が成功したことを表します。Fast との一致は、応答の `fast_check.identical` と `verified` で別に確かめます。詳しくは [Checked の設計・運用](docs/checked-solver.md) を参照してください。

## 使い方

petad は標準入力から1行1命令を受け取り、命令ごとに1行の JSON を返します。起動直後には `{"ok":true,"cmd":"ready","solver":…,"version":…,"git":…}` を1行出します。失敗した命令は `{"ok":false,"cmd":…,"error":…}` を返します。

| 命令 | 動作 |
|---|---|
| `threads N` | 使うスレッド数（既定 4） |
| `load PATH` | snapshot 全体を読む |
| `apply PATH` | 次の snapshot との差分を反映する |
| `solve` | ペタショック化の計算をする |
| `write PATH` | 結果を YBB で書き出す。既にあるファイルは上書きしません |
| `stats` | 局面数・世代・メモリなどの状態 |
| `quit` | 終了する（応答はありません） |

- ほかの命令: `verify-graph`・`check-retro`（差分で作ったグラフの検査）、`solver ref|safe|fast|checked|incremental`（方式の切り替え）、`solve-compare`（Ref とも解いて一致を確かめる）、`version`、`config`、`fast-timeout`、`fast-memory-limit`、`solve-budget`、`fast-check reset`。
- 起動時の引数（常駐せずに終わる）: `--version`、`--fingerprint FILE`、`--replay-graph FILE`。
- `write` は `PATH.tmp` に書いてから改名します。残っていた `PATH.tmp` は置き換えるので、複数の petad から同じ `PATH` へ同時に書き出さないでください。
- `load`・`apply` が失敗した後は、次の `load`・`apply` が成功するまで `solve` を拒否します。
- 設定は環境変数（`PETAD_LABEL`、`PETAD_LEDGER_DIR`、`PETAD_FAST_MEM_LIMIT_MB` など）で渡します。何も設定しなくても動きます。数値の変数に読めない値があると、既定値のままで起動し、`config` の応答の `warnings` に出ます。
- 命令・応答・設定の全体は [src/petad.cpp](src/petad.cpp) の冒頭と [docs/checked-solver.md](docs/checked-solver.md)（§4〜§6）にあります。
- 本番では、採掘を管理する GUI が petad を子プロセスとして起動します。

### 直した定跡を次の対局までに反映する

1. 対局の前に petad を起動し、いまの定跡を読み込んでおきます（Windows の例）。

   ```
   build\petad_checked.exe
   load C:\book\book1.ybb
   ```

2. 定跡を直したら、定跡全体を新しい YBB ファイルに保存し、起動したままの petad に次の3行を送ります。

   ```
   apply C:\book\book2.ybb
   solve
   write C:\book\peta2.ybb
   ```

3. それぞれの応答が `"ok":true` であることを確かめ、できた `peta2.ybb` を対局に使います。次に直したときは、ファイル名を変えて 2 から繰り返します。

- `load` と `apply` に渡すのは、ペタショック化する前の定跡です。`apply` にも、差分ではなく直した後の定跡全体を渡します。差分は petad が取ります。
- 読み書きできるのは YBB だけです。`.db` は、[YaneuraOu-ScriptCollection](https://github.com/yaneurao/YaneuraOu-ScriptCollection) の `makebook/convert_db_to_ybb.py` などで先に変換してください。その時間は別にかかります。
- 起動している間はメモリを使い続けます。約2,481万局面での最大は 8.1 GiB でした。採掘と同時に動かすと、計算の時間は長くなります。

### BookMiner と組み合わせる

YBB で保存する BookMinerCpp なら、改造せずに組み合わせられます。[補助スクリプト](scripts/bookminer_petad.py)を使うと、直した定跡の反映は「保存、Enter、読み込み」で済みます。

1. 対局の前に、コマンド プロンプトで、petad のリポジトリの直下から補助スクリプトを起動します。petad を立ち上げ、最新の保存を読み込んで待ちます。

   ```
   py scripts\bookminer_petad.py C:\path\to\BookMiner\book\backup
   ```

2. 定跡を直したら、BookMinerCpp の `w`（GUI では「DB手動保存」）で保存します。
3. BookMiner の保存が終わってから（ログに `save_book_backup has done` が出てから）、補助スクリプトの画面で Enter を押します。最新の保存を反映し、同じフォルダーに `peta_book` を書き出します。
   保存の途中で押すと、直した内容は反映されません。ひとつ前に書き終えた保存が変換されるか、「変換済み」と表示されるだけです（書きかけのファイルを読むことはありません）。その場合は、保存が終わってからもう一度 Enter を押します。
4. BookMinerCpp の `r`（GUI では「peta_read」）で、その `peta_book` を読み込みます。GUI の自動補充（自動enqueue）は、読み込み済みの `peta_book` から次に掘る局面を選ぶので、次に `peta_book` が読み込み直されるまで、補充には petad の結果が使われます。

- 補助スクリプトは、既にあるファイルの上書き・削除をせず、BookMiner には何も送りません。`q` で petad と一緒に終了します。
- 前の節のように、手で `apply`・`solve`・`write` を送っても同じです。その場合は、`book_miner-<日時>_<局面数>.ybb` に対して、同じ日時と局面数の `peta_book-<日時>_<局面数>.ybb` に書き出します。
- 2026-12-13 時点の BookMinerCpp と約1,200局面の小さな定跡で、保存から読み込みまでを通し、BookMiner 自身の変換（`pl`）とバイト単位で一致することを確かめました。GUI のボタンではなく、同じ命令を送って試しています。大きな定跡で BookMiner の保存と読み込みにかかる時間は測っていません。
- Python 版の BookMiner は `.db` で保存するので、補助スクリプトの対象外です。

BookMiner が自分で行うペタショック化（`p`・`pl` と、GUI が定期自動保存の何回かに1回行うもの）は、petad に替わりません。BookMiner は、設定の `peta_shock_engine_path` に書かれた実行ファイルを起動して `makebook peta_shock` を送ります。petad はこの呼び出しを受けられないので、ここに petad を指定しても動きません。替えるには、呼び出しを受けて、起動したままの petad に渡す実行ファイルが別に必要です。このリポジトリには含みません。

GUI の自動のペタショック化は、設定の `auto_peta_shock_every_n_saves` を 0 にすると止まります（既定は 3）。止めずに使うと、BookMiner が同じ名前の `peta_book` を先に作ることがあり、その場合、petad は書き出しません。

## ビルド

やねうら王のソースは含みません。[upstream.lock](upstream.lock) が指定するコミット（`0f42139…`）の作業コピーを別に用意してください。oracle と petad は、同じ作業コピー・同じ条件でビルドします。petad は、oracle をビルドしたときのやねうら王のオブジェクトとリンクします。

### Linux（試験用）

クイックスタートの続きです。`YANEURAOU` はクリーンな作業コピーであること（スクリプトはそこへは書き込まず、`$WORK` へ写してからビルドします）。

```bash
python3 test/integration/run_tests.py --bin "$WORK/bin" --work "$WORK/it"                    # 約5分
python3 test/integration/test_validate.py --linux-work "$WORK" --work "$WORK/vt" --jobs 3    # 約20分
```

- `run_tests.py` は、常駐処理・別プロセスでの検査・故障の注入などの結合試験です。始めるときに、`--work` の中の前回の結果を消します。`--work` に指定できるのは、新しい場所か、空のフォルダーか、前にこの試験が使ったフォルダーだけです。`protocol` は `--baseline`（改良前の petad。作り方はスクリプトの先頭）が無ければ SKIPPED、`disk_full` は root でなければ SKIPPED になります。どちらも正常です。
- `test_validate.py` は、全量検証スクリプトそのものの試験です。`--work` の下に実行ごとの一時フォルダーを作り、すべて期待どおりなら、それだけを消します。git で clone した作業コピーで実行してください。未コミットの変更がある間は、正しい候補でも「認定しない（終了コード 3）」になります（それが正しい動作です）。
- `build_linux.sh "$WORK" release asan tsan mingw` のように指定すると、サニタイザー付き（libclang-rt-dev が必要）と Windows 用（MinGW-w64 でビルドし、wine で実行）も作ります。`run_tests.py --variant asan` などで使います。
- 突き合わせ試験と合成ベンチ（やねうら王なしでビルドできます）: `CXX=clang++ test/stress_candidate.sh src/petad_fast_solver.h`、`CXX=clang++ test/eval_candidates.sh`。食い違いやビルドの失敗があると、終了コード 1 を返します。

Windows 用の exe のコード経路を Linux で確かめるには、[test/e2e/setup_linux.sh](test/e2e/setup_linux.sh) を使います（clang、lld、MinGW-w64、wine が必要）。やねうら王の取得から `petad.exe` のビルドまでを行い、最後に試験のコマンドを表示します。wine は Job のメモリ上限を保持しないため、wine 上の Checked は Fast の子プロセスを動かさず、検査は `setup_failed` で終わります（上限を確認できなければ動かさない、という仕様どおりの動作です）。このため、wine で小規模 E2E を動かすと「checked で fast が ref と一致」の項目だけが失敗します。試験に限って上限の確認を省くには、`setup_linux.sh` が作る `wine-run` の `env` の並びに `PETAD_ENABLE_TEST_HOOKS=1 PETAD_TEST_TRUST_JOB=1` を足します（`wine-run` は `setup_linux.sh` を実行するたびに作り直されます）。

### Windows（MSYS2 MinGW64）

MSYS2 の MINGW64 シェルをスタートメニューから開いて作業します（Git Bash から MSYS2 の bash を起動すると、環境変数 `OS` が渡らず、やねうら王が Linux 用の設定でビルドされます）。必要なもの: MSYS2 のパッケージ（clang、lld、make、git）と、Windows 版の Python 3（`py` ランチャー）。

```bash
pacman -S --needed mingw-w64-x86_64-clang mingw-w64-x86_64-lld make git

export YOSC=/c/path/to/work          # C:\path\to\work の書き方でもよい
git clone https://github.com/yaneurao/YaneuraOu.git "$YOSC/upstream/YaneuraOu"
git -C "$YOSC/upstream/YaneuraOu" checkout --detach 0f421391ae311df9df57dcfcb2b4a78a1972bdf8

# oracle（YO-MATERIAL.exe）と、petad がリンクするオブジェクト（obj-material128）を作る
make -C "$YOSC/upstream/YaneuraOu/source" -j"$(nproc)" normal YANEURAOU_EDITION=YANEURAOU_ENGINE_MATERIAL MATERIAL_LEVEL=1 \
    TARGET_CPU=AVX2 COMPILER=clang++ OBJDIR=../obj-material128 TARGET=../YO-MATERIAL.exe EXTRA_CPPFLAGS=-DHASH_KEY_BITS=128

# petad のリポジトリの直下で
bash build.sh
```

小規模 E2E は、Windows のシェル（PowerShell かコマンド プロンプト）で、petad のリポジトリの直下から実行します。

```
py -3 test\e2e\run.py --petad build\petad_checked.exe
```

- `build.sh` は開発用の Checked を `build/petad_checked.exe` に作ります。本番の場所へは出力しません。
- 別の方式は `DEFAULT_SOLVER=Ref bash build_dev.sh build/petad_ref.exe` のように、出力先を明示して作ります（直接呼ぶ場合の既定は Ref）。
- `build_dev.sh` は、やねうら王の作業コピーが upstream.lock のコミットであること、solver のヘッダーが upstream.lock の値と同じであることを確かめてからビルドします。改行は CR を除いて比べるので、作業コピーの改行が CRLF でも LF でも通ります。`obj-material128` が無ければ、作り方を表示して止まります。
- `obj-material128` には、`main.o` 以外のすべてのオブジェクトがリンクされます。別の条件でビルドしたオブジェクトを混ぜないでください。
- 小規模 E2E は Windows 版の Python で実行します（MSYS2 の python は `/c/...` の形のパスを petad に渡してしまいます）。MINGW64 シェルは Windows の PATH を引き継がないので、Python の入れ方によっては `py` が見つかりません。`--oracle PATH` を付けると、実際の oracle とも比べます。

上の `make` は、oracle を `$YOSC/upstream/YaneuraOu/YO-MATERIAL.exe` に作ります。全量検証の既定の場所とは違うので、全量検証では `--oracle` で指定してください。

本番機では、`$YOSC` の下が次の配置になっています。全量検証の既定の場所は、この配置に合わせてあります。

```
$YOSC/upstream/YaneuraOu/                     upstream.lock のコミットの作業コピー
$YOSC/upstream/YaneuraOu/obj-material128/     oracle をビルドしたときのオブジェクト
$YOSC/runtime/material128/YO-MATERIAL.exe     本番の oracle
$YOSC/runtime/petad/petad.exe                 本番の petad
$YOSC/runtime/gui/book/backup/                完成 snapshot（book_miner-<14桁の日時>_<局面数>.ybb）
```

## 全量検証と認定（Windows）

実際の定跡と oracle を使って、候補の実行ファイルそのものを検証します。採掘していない Windows の機械で実行します。

1. 「ビルド」の手順で、やねうら王の作業コピーと oracle を用意します。
2. 続いた2つの snapshot と、いま本番で動いている petad の写しを、その機械にコピーします。
3. コマンド プロンプトで、petad のリポジトリの直下から、場所を指定して実行します。

```
set YOSC=C:\path\to\work
scripts\validate_full.cmd --snapshot C:\input\new.ybb --previous C:\input\old.ybb --production C:\input\petad.exe --oracle "%YOSC%\upstream\YaneuraOu\YO-MATERIAL.exe"
```

- 空きメモリが 12 GiB 以上ないと始めません。この条件は `--min-free-gb` で変えられます。約2,481万局面での実測の最大は、petad が 8.1 GiB、oracle が約 7.7 GiB でした（開発機では `--min-free-gb 9` で実行しました）。
- 作業フォルダーには、snapshot の10倍ほどの空きディスクが要ります。
- 本番機で実行するときは、先に採掘を保存して終了します。「ビルド」の節の配置になっていれば、引数は要りません。

引数の一覧:

| 引数 | 既定 | 内容 |
|---|---|---|
| `--snapshot`、`--previous` | `--backup` の中の直近と、その1つ前 | 検証する snapshot と、差分の経路で先に読む snapshot |
| `--backup` | `%YOSC%\runtime\gui\book\backup` | 完成 snapshot のフォルダー。`--snapshot` と `--previous` を両方指定すれば見ません |
| `--oracle` | `%YOSC%\runtime\material128\YO-MATERIAL.exe` | oracle |
| `--production` | `%YOSC%\runtime\petad\petad.exe` | いま本番で動いている petad。写しを動かして oracle と比べます。初めて導入するときは、Ref のビルドを指定できます |
| `--bash` | 環境変数 `MSYS2_BASH`、無ければ `C:\msys64\usr\bin\bash.exe` | 候補をビルドする MSYS2 の bash |
| `--work` | 環境変数 `PETAD_VALIDATE_WORK`、無ければ `<リポジトリ>\build\validate` | 作業フォルダー。この下に `<日時>\` を作ります |

- 候補を1つビルドし、そのファイル自体を検証します。先に小規模 E2E を実行し、失敗したら全量には進みません。
- snapshot、oracle、本番の petad、bash、`YOSC` のどれかが見つからなければ、指定すべき引数を示して、始める前に止まります。
- git で clone した作業コピーで、コマンド プロンプトから `git` が使えることが必要です（Git for Windows など。「ビルド」で MSYS2 に入れる git は、コマンド プロンプトからは見つかりません）。未コミットの変更があると始めません。
- 結果は作業フォルダーの `report.md`・`report.json` と、`CERTIFIED.json` または `NOT_CERTIFIED.json` です。必須の検査（約150件。2026-12-13 の認定では、本番機で147件、開発機で148件）がすべて実行されて合格したときだけ `CERTIFIED.json` を出します。
- 終了コード: 0 = 認定、1 = 不合格あり、3 = 不合格は無いが検査を省略したので認定しない、2 = 始められなかった。
- 所要時間は1時間から1時間半ほどです（2026-12-13 の実測は、本番機で約97分、開発機で約64分）。
- スクリプトは検証までで、本番への配備はしません。入れ方と戻し方は [docs/checked-solver.md](docs/checked-solver.md) §10 にあります。
- Python の場所は環境変数 `PY` で指定できます（既定は `py`）。

認定は、検証したその実行ファイル（SHA-256 が一致するもの）だけが対象です。ソースが同じでも、ビルドし直したファイルは改めて検証が必要です。

## 状態

| 項目 | 状態 |
|---|---|
| 本番 | 2026-12-13 に本番機で認定した Checked（版 `2026.12.12-checked2`）が、本番機で稼働しています。24,812,661 局面、必須の検査 147 件すべて合格（[記録](docs/reports/windows-20261213.md)） |
| このリポジトリのソース | 本番の版の後で、異常時の動作の修正と公開のための整理をしたものです（版 `2026.12.13-checked3`）。2026-12-13 に、コミット `eac2268` を開発機で新しく clone してビルドし、全量検証で認定しました。24,812,661 局面、必須の検査 148 件すべて合格（[記録](docs/reports/windows-20261213-checked3.md)）。認定の後に petad 本体（`src/`）の変更はありません。変えたのは、資料、BookMinerCpp 用の補助スクリプト、試験スクリプトの作業フォルダーの扱いです。この版は、本番機にはまだ入れていません |
| Fast 単独での運用 | 未移行。Checked の照合記録が[基準](docs/checked-solver.md)（§11）を満たすまで移行しません。自動では切り替わりません |
| Linux での試験 | 小規模 E2E、結合試験、検証スクリプトの試験を、このリポジトリのソースで実行して通ることを確かめています。その後、結合試験と検証スクリプトの試験の作業フォルダーの扱いを変えました（変えた部分だけを Windows で確かめ、Linux で全体を通し直してはいません） |

**Windows で未確認のもの**（公開版のソースでは、まだ Windows で実行していません）:

- `build_dev.sh` の、`obj-material128` が無いときの案内
- `scripts/validate_full.py` の、`--backup`・`--oracle`・`--production` の既定の場所（開発機では引数で指定しました）と、不合格・省略のときの終了コード（1 と 3）
- `test/build_msvc.cmd`（vswhere による Visual Studio の検出）と、それを使う `test/eval_candidates.sh`・`test/stress_candidate.sh`

## 資料

| 資料 | 内容 |
|---|---|
| [docs/checked-solver.md](docs/checked-solver.md) | Checked の動作の保証、仕組み、設定、記録、検証と認定、配備と切り戻し、Fast 移行の判定基準、既知の限界 |
| [docs/fast-solver.md](docs/fast-solver.md) | 高速版 solver の出どころ、アルゴリズムの要点、検証 |
| [docs/INCREMENTAL_PETA_DESIGN.md](docs/INCREMENTAL_PETA_DESIGN.md) | 差分更新の設計と実装（[要件メモ](docs/INCREMENTAL_PETA.md)、[レビュー](docs/INCREMENTAL_PETA_REVIEW.md)） |
| [docs/analysis/fable-r2-synthesis.md](docs/analysis/fable-r2-synthesis.md) | solve の手順の分析（省略できる検査の証明など。ソースのコメントが参照している） |
| [docs/reports/](docs/reports/) | 検証記録: [2026-10-27 の試験](docs/reports/petad-tests-20261027.md)、[障害試験](docs/reports/checked-hardening-20261212.md)、[追加レビューへの対応](docs/reports/checked-review-fixes-20261212.md)、Windows での認定（[本番機、checked2](docs/reports/windows-20261213.md)、[開発機、checked3](docs/reports/windows-20261213-checked3.md)） |
| [PROVENANCE.md](PROVENANCE.md) | 各ファイルの出どころ、公開版に含めなかったもの・置き換えたもの、記録に出てくるコミット ID の対応 |
| [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) | やねうら王と xxHash の著作権表示とライセンス |

`docs/checked-solver.md` と `docs/fast-solver.md` は、現在の動作に合わせて更新しています。そのほかの設計資料（`INCREMENTAL_PETA*.md`、`docs/analysis/`）と検証記録（`docs/reports/`）は、書かれた時点の内容のまま収めています（定跡の呼び名と個人の環境のパスだけ置き換えました。[PROVENANCE.md](PROVENANCE.md)）。読むときは次の点に注意してください。

- SHOGI は本番機、X3 は開発機の名前です。
- `validate_on_shogi` は、`scripts/validate_full.py`・`validate_full.cmd` の以前の名前です。`upstream-lock.json` は `upstream.lock` の以前の名前です。
- `petad_dev` は、公開前の開発用リポジトリの名前です。記録に出てくるコミット ID は開発用リポジトリのもので、このリポジトリとの対応は [PROVENANCE.md](PROVENANCE.md) にあります。
- `tools/petad/`、`runtime/`、`reports/` などのパスは、本番機の作業フォルダー（`$YOSC`）の中の場所です。`tools/petad/petad.cpp` と `tools/petad/build.sh` は、いまの `src/petad.cpp` と `build_dev.sh` に当たります。
- `PIPELINE.md`、`release.py`、`ybb_ops.py`、`legal_probes.py`、`tools/gui_workflow.py`、`GUI_OPERATIONS`、`loadtest.json` などは本番機の作業フォルダーにあるもので、このリポジトリにはありません。
- BookMiner・BookMinerCpp は、定跡を採掘するプログラムです（含みません）。`YO-MATERIAL.exe`（MATERIAL128）は、oracle に使うやねうら王のビルドです（駒得だけの評価関数、128bit ハッシュキー）。
- [docs/analysis/fable-r2-synthesis.md](docs/analysis/fable-r2-synthesis.md) は、生成 AI（Fable 5.2）に依頼した24件の検討をまとめた報告です。speed-2・memory-3 などは個々の検討の番号で、元の出力は含みません。行番号は、最初のコミットの `src/petad.cpp`（841行）のものです。
- 設計資料とレビュー、検証記録は、生成 AI（Claude、Codex）との作業で書かれています。
- 2026-12-12 の報告2本にある「Windows では未実施」は当時の記述です。Windows 実機での検証は 2026-12-13 に実施しました。

## フォルダー構成

| フォルダー・ファイル | 中身 |
|---|---|
| `src/` | petad 本体 |
| `solver/upstream/` | やねうら王の solver ヘッダーの写し（やねうら王なしの試験と、upstream.lock との照合に使う） |
| `build.sh`、`build_dev.sh` | Windows（MSYS2）でのビルド |
| `scripts/` | BookMinerCpp と組み合わせる補助スクリプト（`bookminer_petad.py`）、全量検証（`validate_full`）、Fast 移行の判定（`fast_migration_report.py`。報告のみ）、ビルド識別情報の埋め込み |
| `test/e2e/` | 小さな定跡での petad 全体の回帰試験。`setup_linux.sh` は Windows 用 exe を wine で試す準備 |
| `test/linux/` | Linux でのビルド（`build_linux.sh`。`build_candidate.sh` は、検証スクリプトの試験が候補のビルドに使う） |
| `test/integration/` | 常駐処理・別プロセスでの検査の結合試験（`run_tests.py`）、検証スクリプトの試験（`test_validate.py`）、時間の比較（`perf_compare.py`） |
| `test/fast_check_test/`、`test/graph_replay/`、`test/scale_check/` | 別プロセスでの検査の単体試験、書き出したグラフの解き直し、本番規模の合成データでの計測（どれもやねうら王なしでビルドできる） |
| `test/solver_diff/`、`test/solver_bench/` | solver 単体の突き合わせ試験と合成ベンチ |
| `test/stress_candidate.sh`、`test/eval_candidates.sh`、`test/build_msvc.cmd` | 突き合わせ試験とベンチをまとめて実行するスクリプトと、MSVC でのビルド |
| `test/fast_passthrough/passthrough.h` | 配線の確認用の、素通しの候補ヘッダー（`test/stress_candidate.sh` に渡せる） |
| `test/tools/` | 合成 snapshot の生成器（`ybb_gen.cpp`） |
| `tools/` | 初期の道具（本番機からの写し。内容は変えていません）。`make_variant.py` は差分入力の生成で、小規模 E2E が使います。`drive.py` と `load_test.py` は Windows 専用で、`$YOSC/tools/petad/` に置く前提のため、このリポジトリの配置のままでは動きません |

## ライセンス

Copyright (C) 2026 478 (shuhei-kc)

GNU General Public License version 3 以降（[LICENSE](LICENSE)。SPDX: `GPL-3.0-or-later`）で配布します。無保証です。
「以降」は、このリポジトリで書いたコードについての選択です。やねうら王から移植した部分（`src/petad.cpp` と `src/solve_pipeline.h` の一部）は、やねうら王のライセンス（GPL v3）に従います。やねうら王とリンクしてビルドした実行ファイルは、全体として GPL v3 で配布します。

petad は[やねうら王](https://github.com/yaneurao/YaneuraOu)（GPL v3）のソースを取り込んでビルドし、そのオブジェクトとリンクします。`solver/upstream/peta_shock_solver.h` は、やねうら王のファイルをそのまま写したものです。`src/petad.cpp` と `src/solve_pipeline.h` の読み込み・変換・解く手順・書き出しは、やねうら王の `makebook2025.cpp` の処理を、意味を変えずに移植したものです。`src/fingerprint.h` のハッシュは xxHash（BSD 2-Clause）のアルゴリズムです。著作権表示とライセンスの詳細は [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) にあります。

`src/petad_fast_solver.h` は、生成 AI が書いた候補を突き合わせ試験で選び、そのまま組み込んだものです。経緯は [docs/fast-solver.md](docs/fast-solver.md) と [PROVENANCE.md](PROVENANCE.md) に記録しています。
