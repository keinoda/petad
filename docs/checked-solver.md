# checked 方式（Ref の結果を書き出し、Fast を別プロセスで突き合わせる）

petad を `DEFAULT_SOLVER=Checked` でビルドしたときの動作、設定、記録、検証、本番への入れ方をまとめる。
経緯と試験結果は `docs/reports/checked-hardening-20261212.md`。

ここで「Ref」は upstream の solver を改変せずに使う解き方（`solve_reference`）、「Fast」は `src/petad_fast_solver.h` を指す。

## 1. 保証する動作

| 状況 | 動作 | 応答の `fast_check.status` |
|---|---|---|
| Ref と Fast が一致 | Ref の結果を採用。solve は `ok:true` | `identical`（`identical:true`） |
| Ref と Fast が不一致 | Ref の結果を採用。solve は `ok:true`。件数と代表例を記録 | `mismatch` |
| Fast が例外を投げた | Ref の結果を採用して続行 | `fast_error` |
| Fast が異常終了した（不正なメモリ参照・abort・途中で exit） | Ref の結果を採用して続行 | `crash` |
| Fast が終わらない | 制限時間で子プロセスを強制終了し、Ref の結果を採用 | `timeout` |
| Fast がメモリを使いすぎた | 子プロセスだけが上限に当たって終わる。Ref の結果を採用 | `out_of_memory` |
| 検査を始められなかった（共有メモリを確保できない・子を起動できない） | Ref の結果を採用して続行 | `setup_failed` |
| 異常が続いたので検査を休んでいる | Ref の結果を採用して続行 | `skipped` |
| Ref が失敗した | solve は `ok:false`。何も書き出せない。Fast は走らせない | （記録には `ref_failed`） |

`identical:true` になるのは、4配列（selected / keep_ties / vd_value / vd_depth）の大きさがすべて局面数と同じで、全局面を突き合わせて
食い違いが 0 件だったときだけである。検査をしていない・最後まで終わっていない場合は、必ず `identical:false`・`verified:false` になる。

write が書くのは常に Ref の結果である。write の応答の `solver` は `ref` になる。

## 2. 仕組み

```
solve（checked）
 1. グラフの指紋を取る
 2. Ref で解く（常駐プロセスの中。これまでと同じ手順）
      失敗したら → 記録に ref_failed を残して ok:false。ここで終わり
 3. Ref の結果を確定する（世代番号・グラフの指紋・結果の指紋を付ける）
 4. Ref が使った逆辺の表を手放す
 5. グラフ（g_off / g / checked）を共有メモリへ写す
 6. 自分自身の exe を `--fast-worker` で子プロセスとして起動する
      子: 共有メモリのグラフを読み取り専用で開く → Fast で解く → 結果4配列を別の共有メモリへ書く
      親: 子が終わるか、制限時間が来るまで待つ（来たら強制終了）
 7. 子の結果を、信用できない入力として検査する（終了コード・完了の印・配列の大きさ）
 8. Ref の結果と全要素を突き合わせる
 9. 記録（ledger）に1行書き、応答に fast_check を載せる
```

手順 5 以降で何が起きても、手順 3 で確定した Ref の結果には影響しない。

- Ref の結果は常駐プロセスの中のメモリにあり、子プロセスからは見えない。
- 子に渡すグラフは写しで、子は読み取り専用でしか開かない（書こうとすると子が異常終了する）。常駐プロセスが持つ本物のグラフ（差分更新で次の世代へ引き継ぐもの）には触れられない。
- 子は標準入出力を引き継がない。GUI との通信に何かを書き込むことはない。
- Windows では子を Job に入れる。親が先に消えれば子も消える。メモリ上限は Job の「プロセスごとの確保量の上限」で掛ける。
- write の直前に、結果が「いまの state の世代のもの」であり、solve の後でグラフも結果も変わっていないことを指紋で確かめる。合わなければ結果を捨てて失敗する。

### 異常が続いたとき

子の異常（`crash` / `timeout` / `out_of_memory` / `setup_failed`）が 2 回続くと、検査を休む（`skipped`）。休んでいる間は 12 世代ごとに 1 回だけ試し、
成功すれば元に戻る。毎世代、制限時間いっぱいまで待たされるのを避けるためである。`mismatch` と `fast_error` は休む理由にしない（毎世代記録する）。
休んでいる世代は「検証していない」と記録され、一致の実績には数えない。`fast-check reset` 命令か再起動で、すぐに再開できる。

## 3. 方式の比較と、この方式を選んだ理由

| 方式 | Fast の例外 | 異常終了 | 無限ループ | メモリ不足 | Ref の結果・次世代のグラフを壊される可能性 | 追加のメモリ（本番規模の見積もり） | 追加の時間 | 複雑さ |
|---|---|---|---|---|---|---|---|---|
| A. 同じプロセスで続けて実行（これまでの checked） | 捕まえられる（`std::exception` だけだった） | 常駐ごと落ちる | 常駐ごと止まる | 常駐ごと落ちるか、Ref の結果ごと失う | ある（同じアドレス空間） | Fast の作業分だけ | なし | 小 |
| B. 同じプロセスの別スレッド + 制限時間 | 捕まえられる | 常駐ごと落ちる | 検出はできるが止められない（スレッドは安全に殺せない） | A と同じ | ある | A と同じ | なし | 小 |
| C. 別プロセスが snapshot を読み直す | 影響なし | 影響なし | 強制終了できる | 影響なし | ない | state がもう1つ分（数 GB） | load と同じ時間（本番で約46秒）が毎世代 | 中。ただし「子が作ったグラフ」と「親のグラフ」が同じである保証が別に要る |
| **D. 別プロセス + グラフの写しを共有メモリで渡す（採用）** | 影響なし | 影響なし | 強制終了できる | 影響なし（子だけに上限） | ない | グラフの写し（局面数×9 + 手数×8 バイト。約1.7GB）+ 子の作業分。検査の間だけ | 写し + 子の起動 + 逆辺の作り直し（2百万局面の合成データで solve の約17%。§9） | 中 |
| E. state そのものを共有メモリに置く（写さない） | 影響なし | 影響なし | 強制終了できる | 影響なし | 読み取り専用で渡せば、ない | 子の作業分だけ | 子の起動 + 逆辺の作り直し | 大。load / apply / write（oracle とのバイト一致を確かめてある経路）の確保の仕方を全部変える |

D を選んだ理由:

1. 目的は「Fast に何が起きても Ref の結果と常駐を守る」ことで、A・B ではそれができない。A・B で防げるのは例外だけで、
   異常終了・無限ループ・他のメモリの書き壊しは、同じプロセスにいる限り防ぐ方法がない。
2. D は load / apply / Ref の solve / write には手を入れない。oracle とのバイト一致を確かめてある経路がそのまま残る。
3. C は毎世代 load をやり直すことになり、遅く、メモリも多い。その上、親が実際に解いたグラフ（差分更新で作ったもの）とは別のグラフを検査することになる。
   D は親が Ref に渡したのと同じ配列の写しを Fast に渡すので、比べているのは「同じ入力に対する2つの solver」である。
4. E は D より写しの分（時間とメモリ）だけ得をするが、変更の範囲が大きい。まず D で実績を作り、写しの負担が本番で問題になったら E を検討する。

### 同じプロセスで実行する方式の限界（A・B を採らなかった理由）

- 範囲外への書き込みは、その場で落ちるとは限らない。Ref の結果や、常駐が持ち続けるグラフを黙って書き換えることがあり得る。そうなると、
  その世代だけでなく、以後の世代（差分更新で引き継ぐ）も誤った結果になり、検出する手段がない。
- 異常終了（不正なメモリ参照・`abort`・`terminate`・スタックあふれ）は捕まえられない。Windows の構造化例外で拾う方法はあるが、
  拾った後のプロセスの状態（ロック・ヒープ）は信用できない。
- スレッドは外から安全に止められない（`TerminateThread` はヒープのロックを持ったまま止まることがある）。無限ループは検出できても解消できない。
- メモリ不足は、Fast が確保に失敗する前に、常駐の他の確保（次の apply など）を失敗させることがある。上限を Fast だけに掛ける方法がない。

### D 方式の限界（別プロセスでも防げないこと）

- 共有メモリの写しと子の作業分のメモリは必要になる。機械全体でメモリが足りなければ、写しの確保に失敗して `setup_failed` になる（Ref の結果は守られるが、その世代は検証できない）。
- Fast が使う CPU は減らない。Ref の solve の直後に、Fast が全スレッドを使う時間が加わる。
- 親が強制終了された場合（Windows の再起動など）は、その世代の記録は残らない。
- Ref そのものの異常（Ref が終わらない・Ref が落ちる）は、この方式の対象外である（これまでと同じく、常駐が止まるか落ちる）。
- 同じ機械・同じ OS の上なので、機械全体の障害（電源・ディスク・メモリの故障）からは守らない。

## 4. 応答に加わった項目

既存の項目は名前・型とも変えていない（`test/integration/run_tests.py` の `protocol` が、元の petad の応答と突き合わせる）。加えたもの:

| 命令 | 加えた項目 |
|---|---|
| 起動時 | `version`、`git` |
| load / apply | `file_bytes`、`file_fingerprint`（apply には `applies_since_load`、`audited`、`audit_s` も） |
| solve | `positions`、`graph_moves`、`internal_moves`、`generation`、`graph_fingerprint`、`output_fingerprint`。checked のときは `fast_check` |
| write | `solver`（結果を作った方式）、`generation`、`output_fingerprint` |
| stats | `generation`、`applies_since_load`、`file_bytes`、`file_fingerprint`、`solve_blocked`、`fast_check` |

`fast_check` の中身:

| 項目 | 意味 |
|---|---|
| `identical` | 全局面を突き合わせて、食い違いが無かった |
| `status` | §1 の表 |
| `verified` | 突き合わせを最後まで行えた（`identical` か `mismatch`） |
| `positions` / `compared_positions` | 局面数 / 実際に突き合わせた局面数 |
| `mismatched_positions` / `mismatch_by_field` / `first_mismatch` / `size_mismatch` | 食い違った局面数 / 配列ごとの件数 / 最初の局面番号 / 配列の大きさが違ったか |
| `diff` | 一致でないときの説明（英語の1文） |
| `timeout_s` / `memory_limit` | その世代で使った制限時間と、子のメモリ上限（バイト。0 は上限なし） |
| `worker` | 子プロセスの所要時間（`wall_s` / `graph_s` / `solve_s`）、最大メモリ `peak_memory`、終了コード、上限が効いていたか |
| `copy_s` / `compare_s` / `shared_bytes` / `total_s` | グラフを写した時間 / 突き合わせの時間 / 共有メモリの大きさ / 検査全体の時間 |
| `breaker_open` / `consecutive_failures` | 検査を休んでいるか / 子の異常が続いている回数 |
| `report` / `graph_dump` / `notes` | 食い違いの詳細ファイル名 / 再現用のグラフのファイル名 / 記録できなかった事柄 |
| `ledger` | 記録に書けたか（`ok`）、ファイル、エラー |
| `cumulative` / `session` | 累積の件数（同じ Fast について、再起動をまたぐ）/ この起動での件数 |

これまでの checked にあった `fast_check.identical`・`fast_check.total_s`・`fast_check.diff` はそのまま残る。

## 5. 記録

場所は、既定で exe のあるフォルダの `petad_checked_log/`。環境変数 `PETAD_LEDGER_DIR` で変えられる（`off` で記録しない）。
記録に失敗しても solve は成功のままで、応答の `fast_check.ledger` に失敗が出る。

| ファイル | 中身 | 上限 |
|---|---|---|
| `ledger-<label>.jsonl` | checked の solve 1回につき1行（JSON）。Ref が失敗した世代も1行 | 64MB で名前を変えて新しく始める。古いものは 4 個まで残す |
| `mismatch-<日時>-g<世代>-<グラフの指紋>.json` | 食い違いの詳細 | 50 個まで（`PETAD_MAX_MISMATCH_REPORTS`）。1個は代表例 16 局面・1局面 64 手まで |
| `graph-<グラフの指紋>.bin` | 再現用のグラフの書き出し（一致以外の判定のとき） | 2 個まで（`PETAD_MAX_GRAPH_DUMPS`。本番規模で1個 約1.7GB）。空きディスクが足りなければ書かない |

食い違いが何件あっても、記録とメモリが増え続けることはない（件数は全部数えるが、代表例は決まった数まで）。

`label` は環境変数 `PETAD_LABEL`（英数字と `_` `-`、32文字まで。既定は `default`）。book1・book2・book3 を別々の petad で動かすなら、
それぞれに `PETAD_LABEL=book1` などを設定すると、記録が book ごとのファイルに分かれる。設定しない場合でも、各行に snapshot のパスが入るので、
集計のときに `--label-from-source` で分けられる（§8）。複数の petad が同じファイルへ同時に追記しても、行は壊れない。

ledger の1行に入るもの:

- 時刻、label、Fast の識別子（`fast_solver`）、常駐の pid・起動時刻・通し番号
- ビルドの情報（版、git の commit と状態、ソースの SHA-256、Fast のヘッダーの SHA-256、upstream の commit、コンパイラ）
- snapshot の識別（パス、大きさ、ファイル全体の指紋、局面数、手数、グラフの指紋、世代番号、load からの apply の回数）
- Ref: 成否、solve の秒数、結果の指紋
- Fast: 判定、突き合わせた局面数、食い違いの件数（配列ごと）、最初の位置、結果の指紋、制限時間、メモリ上限、子の秒数と最大メモリ、説明、詳細ファイル名
- 常駐のメモリ（private bytes、peak commit、peak working set）
- 累積: 世代数、突き合わせを終えた世代数、一致した世代数、直近の連続一致、突き合わせた局面数と手数の累計、異常の種類ごとの件数

`fast_solver` は「Fast のヘッダー・`solve_pipeline.h`・`output_compare.h`・コンパイラの版・コンパイルのフラグ」から作る 16 桁で、
これが変わると累積は 0 から数え直す（別の Fast の実績を引き継がない）。

### 食い違いを調べる

1. 応答か ledger の `fast.report` にあるファイルを見る。件数、配列ごとの件数、最初の位置、代表例（局面の sfen、Ref と Fast の値、その局面の手と子局面の値）、
   snapshot とビルドの識別が入っている。
2. `graph_dump` があれば、`petad.exe --replay-graph <ファイル>` で、同じグラフを Ref と Fast で解き直して比べられる（常駐しない。終了コード 0 = 一致、1 = 不一致）。
   やねうら王なしでビルドできる `test/graph_replay` でも同じことができる（別の機械・別のコンパイラで再現するため）。
3. snapshot そのものが残っていれば、`file_fingerprint`（`petad.exe --fingerprint <ファイル>` で取れる）で同じファイルかを確かめてから load して solve する。

## 6. 設定

GUI は何も渡さないので、既定のままで動く。変えるときは、petad を起動する側の環境変数で指定する。

| 環境変数 | 既定 | 意味 |
|---|---|---|
| `PETAD_LEDGER_DIR` | exe のフォルダの `petad_checked_log` | 記録の場所。`off` で記録しない |
| `PETAD_LABEL` | `default` | 記録を分ける名前（book ごと） |
| `PETAD_FAST_TIMEOUT_S` | 0（自動） | 子の制限時間（秒）。自動は「Ref の solve 時間の3倍」と 180 秒の大きいほう |
| `PETAD_FAST_MEM_LIMIT_MB` | 自動 | 子が自分で確保できるメモリの上限。自動は「共有するグラフの3倍 + 512MB」。0 で上限なし |
| `PETAD_FAST_BREAKER` | 2 | 子の異常がこの回数続いたら検査を休む。0 で休まない |
| `PETAD_FAST_RETRY_EVERY` | 12 | 休んでいる間、この世代数ごとに1回試す。0 で再起動まで試さない |
| `PETAD_MAX_MISMATCH_REPORTS` / `PETAD_MAX_GRAPH_DUMPS` | 50 / 2 | 詳細ファイルとグラフ書き出しの個数の上限 |
| `PETAD_AUDIT_EVERY` | 0（しない） | apply の N 回に1回、差分で作ったグラフを全局面の作り直しと突き合わせる（食い違えば apply を失敗させる）。本番規模では load と同じくらいの時間が掛かる |
| `PETAD_ENABLE_TEST_HOOKS` | なし | `1` のときだけ試験用の命令（`test-fast-fault`・`test-ref-fault`）を受け付ける。本番では設定しない |

加えた命令（どれも1行の JSON を返す）: `version`、`config`、`fast-timeout 秒`、`fast-memory-limit MB|auto`、`fast-check reset`。
起動時の引数（常駐せずに終わる）: `--version`、`--fingerprint FILE`、`--replay-graph FILE`。

## 7. checked 以外にも入れた保護（方式によらない）

- **失敗した load / apply の後は solve を拒否する。** apply が失敗すると state は前の snapshot のまま残る（次の apply のため）。
  その state を解いて新しい名前で書き出すと「古い世代を新しい世代として配備する」ことになるので、次の load / apply が成功するまで solve は `ok:false` を返す。
- **write は、結果と state が対応していることを確かめてから書く。** 世代番号、配列の大きさ、グラフの指紋、結果の指紋、選んだ手の番号が範囲内か。
- **write は作りかけを残さない。** `.tmp` に書き、flush・close・大きさを確かめてから、上書きしない rename で完成させる。途中で失敗したら `.tmp` を消す。
  既にあるファイルは上書きしない。
- **壊れた snapshot で落ちない。** 局面の符号列（PackedSfen）を、upstream の復号へ渡す前に形を確かめる（`src/packed_sfen_check.h`）。
  読んでいる間に大きさが変わるファイル（書き込み途中）は読み込みを失敗させる。
- 命令の処理で起きた例外は、種類を問わず `ok:false` の応答にする。スレッドを作れなかったときは、作れた分だけで続ける。
- 応答の文字列は、制御文字も JSON の決まりどおりに逃がす。

## 8. 検証と認定（`scripts/validate_on_shogi.py`）

本番へ入れる exe は、このスクリプトが **その exe そのものを** 検証して認定したものに限る。手順はスクリプトの先頭の説明のとおり。要点:

- 候補 `petad_checked.exe` を最初に1個ビルドし、全部の実行にそれを使い、最後に SHA-256 が変わっていないことを確かめる。
- 必須の検査（約100件）がすべて合格し、検査を1つも省略していないときだけ `CERTIFIED.json` を書く。それ以外は `NOT_CERTIFIED.json`。
  不合格があれば、候補の名前を `REJECTED_petad_checked.exe.bin` に変える。
- 不合格になるもの: oracle と SHA-256 が違う / 出力ファイルが無い / `fast_check.identical` が true でない / 応答に必要な項目が無い /
  突き合わせた局面数が全局面でない / 命令が失敗した / 応答が制限時間内に来ない / 終了コードが 0 でない / 故障の試験で期待した判定にならない /
  失敗した load・apply の後に書き出せてしまう / 候補の exe が検証の間に変わった。
- `--skip-oracle`・`--skip-production`・`--skip-faults`・`--allow-dirty` を使うと、不合格が無くても認定しない（終了コード 3）。
- 故障の試験は、候補の exe に対して `PETAD_ENABLE_TEST_HOOKS=1` を付けたときだけ有効になる命令で行う。本番の起動では有効にならない。
  メモリ上限が実際に効くこと（子の最大使用量が上限付近で止まること）も、ここで確かめる。
- 本番の `petad.exe` は作業フォルダへ写したものを動かす。記録は作業フォルダの中へ書かせる。本番のフォルダには何も書かない。

このスクリプト自身の試験は `test/integration/test_validate.py`（Linux）。応答や出力を1か所だけ変える偽の petad を候補にして、認定されないことを確かめる。

## 9. 時間とメモリ

測ったのは Linux 上の合成データ（200万局面、手 約675万）である。本番（2,480万局面、Windows）では測っていない。

- checked で増える時間は、グラフの指紋（solve の前と write の前）、グラフの写し、子プロセスの起動と逆辺の作り直し、Fast の solve、突き合わせ。
  測定値は `docs/reports/checked-hardening-20261212.md` §5。
- 常駐プロセス自身の最大メモリは増えない（検査の前に Ref の逆辺の表を手放すので、写しを持つ時点の使用量は Ref の solve 中より少ない）。
  機械全体では、検査の間だけ「グラフの写し + 子の作業分」が加わる。
- 本番規模の見積もり（未測定）: グラフの写しは 局面数×9 + 手数×8 バイト（約1.7GB）、結果の置き場が 局面数×9 バイト（約0.2GB）、写す時間は 1 秒前後。
  子の作業分は、確保する配列の大きさからの概算で約 3〜4GB。合わせて、検査の間だけ約 5〜6GB。根拠は報告 §5.2。
  認定のときの report.md に、その機械・その snapshot での実測（`peak commit`、子の最大メモリ、各区間の秒数）が出る。

## 10. 本番への入れ方と戻し方

配備は人が行う。スクリプトは配備しない。

### 入れる前

1. 採掘を止める（検証は空きメモリ 12GB 以上を要求する）。
2. `petad_dev` の作業コピーを、入れたい commit にする。未コミットの変更が無いこと。
3. `scripts\validate_on_shogi.cmd` を実行する。終了まで待つ（oracle が本番規模で約10分、全体でその数倍）。
4. 作業フォルダ（`C:\petad_work\<日時>\`）に `CERTIFIED.json` があることを確かめる。`NOT_CERTIFIED.json` なら入れない。`report.md` の不合格・省略の欄を見る。
5. `CERTIFIED.json` の `candidate.sha256` を控える。

### 入れる

6. GUI と常駐の petad を止める（稼働中の exe は置き換えない）。
7. いまの `runtime\petad\petad.exe` を、日付を付けた名前で同じフォルダの外へ写して残す（戻すときに使う。SHA-256 も控える）。
8. 認定された `petad_checked.exe` を `runtime\petad\petad.exe` として置く。置いたファイルの SHA-256 が、手順 5 の値と同じことを確かめる。
9. book1・book2・book3 を別々の petad で動かしているなら、それぞれの起動に `PETAD_LABEL` を設定する（できなければ設定しなくてよい。§5）。
10. GUI を起動する。最初の世代で次を確かめる。
    - 起動時の応答が `"solver":"checked"` で、`version`・`git` が認定したものと同じ
    - solve の応答の `fast_check.identical` が true、`fast_check.ledger.ok` が true
    - `runtime\petad\petad_checked_log\ledger-<label>.jsonl` に行が増える
    - 出力が従来どおり GUI の後段（READY の判定など）を通る

### 入れた後に見るもの

- `fast_check.status` が `identical` 以外になった世代。Ref の結果で配備は続くが、原因を調べる（§5）。
- `fast_check.breaker_open` が true のまま続いていないか。
- 1周期（apply + solve + write）の時間と、機械全体の空きメモリ。採掘と同時に動かしたときの値は、入れてから測る。
- 定期的に（最初は毎日、安定したら間隔を空けて）、その日の snapshot 1つで `validate_on_shogi` か oracle 比較を行う。
  checked が確かめるのは「Ref と Fast の一致」で、「Ref（petad の差分更新を含む）と oracle の一致」ではないためである。

### 戻す

次のどれかが起きたら、前の exe に戻す。

- solve か write が `ok:false` を返すようになった（Ref の失敗を含む）
- petad が落ちる・応答しなくなる
- 1周期の時間かメモリが運用の許容を超える
- oracle 比較で不一致が出た（このときは配備も止める）

手順: GUI と petad を止める → 手順 7 で残した exe を `runtime\petad\petad.exe` に戻す → SHA-256 を確かめる → GUI を起動する。
`petad_checked_log` は残してよい（前の exe は読まない）。前の exe は環境変数を見ないので、設定を戻す必要はない。
戻した後の最初の世代は GUI が load からやり直す（常駐の state は exe を止めた時点で無くなっている）。

## 11. Fast 単独移行の判定基準

**自動では切り替わらない。** petad に切り替える仕組みは無い。Fast 単独にするには、`DEFAULT_SOLVER=Fast` の exe を別にビルドし、検証して、人が配備する。
その判断の材料を `scripts/fast_migration_report.py` が出す（記録を読んで数え直すだけで、何も変えない）。

```
python scripts\fast_migration_report.py C:\...\runtime\petad\petad_checked_log --require-labels book1,book2,book3
```

label ごと・Fast の識別子ごとに、次をすべて満たすと `eligible` になる。

1. その Fast の記録の全期間で、`mismatch`・`fast_error`・`crash`・`timeout`・`out_of_memory` が 0 件
2. 直近の連続一致が、別々のグラフで 300 世代以上（`--min-generations`）。検査を休んだ世代・起動失敗・Ref の失敗が1件でも入ると 0 に戻る
3. その連続一致が 14 日以上にわたる（`--min-days`）
4. 連続一致の全行で、突き合わせた局面数が snapshot の局面数と同じ
5. 記録に読めない行が無い
6. （指定したとき）子プロセスの最大メモリが上限以下（`--max-fast-memory-gb`）

`--require-labels book1,book2,book3` を付けると、3つとも eligible のときだけ全体が eligible になる。

これに加えて、記録からは分からない次のことを人が確かめる。

7. 同じ期間に、oracle との全量比較（§10「入れた後に見るもの」）で不一致が 1 件も無い
8. 切り替える Fast 単独の exe の Fast が、実績を積んだものと同じである（ヘッダーの SHA-256 が ledger の `build.fast_solver_sha256` と同じ。
   コンパイラとフラグも同じ）
9. Fast 単独の exe そのものを、全量で oracle と突き合わせてある（`validate_on_shogi.py` は checked の候補を認定するためのもので、
   Fast 単独の候補を認定する手順は、移行を決めるときに別に用意する）
10. 戻し方（checked の exe へ戻す手順）を用意してある

### この基準で分かること・分からないこと

- 300 世代連続で一致し、異常が 0 件のとき、統計的に言えるのは「1世代あたりの不一致の確率は、95% の信頼度でおよそ 1% 以下」という程度である（3 ÷ 世代数）。
  1,000 世代なら 0.3% 以下。世代数を増やせば小さくなるが、0 にはならない。数字は `--min-generations` で引き上げられる。
- 実データでの一致は、その期間に現れた形のグラフについての実績である。期間中に一度も現れなかった形（`docs/fast-solver.md` の「まだ確かめていないこと」にある経路など）は確かめられていない。
- Fast 単独にすると、Ref による保護は無くなる。Fast の誤りは、oracle との比較をするまで検出されない。移行後も、定期的な oracle 比較は続ける必要がある。
- したがって、この基準は「移行してよい」ことの証明ではなく、「移行を検討できるだけの実績がある」ことの確認である。

## 12. 既知の限界

- 実際の Windows（SHOGI）・本番の clang ビルド・本番規模のデータでは、この版はまだ動かしていない（`docs/reports/checked-hardening-20261212.md` §6）。
- Ref の異常（終わらない・落ちる）からは守らない。
- 壊れた snapshot のうち、形は正しいが将棋として成り立たない局面（王手を放置した手番など）は、そのまま upstream の処理へ渡る。
  試験した範囲（約190種類の壊し方）では落ちず、受け付けて solve が成功したものは oracle と同じ出力になったが、すべての入力について保証するものではない。
- write の途中で強制終了されると `.tmp` が残ることがある（完成ファイルの名前では現れない。次の write は同じ `.tmp` を作り直す）。
- 記録の累積欄は、同じ label を複数の petad が同時に使うと正確でなくなる（行そのものは壊れない。集計スクリプトは行から数え直す）。
