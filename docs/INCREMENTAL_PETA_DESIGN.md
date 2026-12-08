# 差分ペタショック（petad） 設計と実装

前提資料: `INCREMENTAL_PETA.md`（要件・テスト観点）、`INCREMENTAL_PETA_REVIEW.md`（Codexレビュー）。upstream（`upstream/YaneuraOu`）は改変していない。

**状態（2026-10-27）:** Tier 1を実装した（`tools/petad/`、`runtime/petad/petad.exe`）。全量oracleとのbyte一致を、全量、追加、削除、改変、連続世代、実採掘snapshotで確認した。本番配備・監督プロセスへの組込みはまだ。

## 0. なぜSCCではなく常駐差分か（実測）

upstream全量（threads2、21,648,183局面）の段階別時間。`reports/peta-phase-timing-20261027.log`。

| 段階 | 秒 | 割合 |
|---|---:|---:|
| 読込（sfen文字列経由、1スレッド） | 178 | 32% |
| 合流チェック（全局面×全合法手） | 151 | 27% |
| 後退解析(solve) | 99 | 18% |
| 書出し（1レコードごとにseek） | 110 | 20% |
| その他 | 13 | 3% |
| **合計** | **551** | |

TarjanやSCCで縮められるのはsolveの18%だけ。時間の8割は「毎回グラフを作り直す」「遅いI/O」で、ここを常駐と差分更新で消した。SCC単位の差分solve（Tier 2）は、選択手・同点補正・depthが全体の処理順に依存してbyte一致が難しいため見送り（§6）。

## 1. 正しさの基準（oracle）

oracle = `runtime/material128/YO-MATERIAL.exe` の `makebook peta_shock S.ybb out.ybb threads 2`（`release.py`と同じ）。**petadの出力はoracleの出力とSHA-256一致を要求する。**

oracleの入力は、BookMinerが保存した**完成snapshot S_t そのもの**（独立に保存されたファイル）。petadが内部に持つ状態から作ったファイルをoracleへ渡すことはしない（レビュー指摘3）。

一致が成り立つ理由:
1. upstreamのグラフは局面ごとに決まる。局面iの指し手列は `convert(iの入力手列, 全局面のkey集合)`。
2. 局面番号は入力YBBの並び順（BookMinerの保存は PackedSfen 昇順）。
3. solve・書出しは「番号順に並んだグラフ」の決定的関数。petadはupstreamと同じsolverヘッダー・同じ処理・同じ`std::sort`（同じツールチェーン）を使う。

## 2. 入力契約（レビュー指摘1・2・4への対応）

- **applyの入力は差分ファイルではなく完成snapshot。** 旧stateとPackedSfen昇順で突き合わせ、追加・削除・変更を内部で求める。累積差分D_tと世代間差分の取り違え（指摘4）は起きない。局面削除は「snapshotにない」で表現され、tombstoneは不要。
- **入力の手順序は保持する。** 手の順序だけが変わった局面も「変更」として作り直す（指摘2の反例を含む）。比較対象は ply と全手の (Move16, clamp済み評価値) の列。入力depthはupstreamのペタで無視されるので比較しない。
- snapshotは **PackedSfenの厳密な昇順** で、**反転等価の重複がない** こと。どちらかが崩れたら apply は拒否する（`load` からやり直す）。upstreamは重複時に後勝ちだが、petadはその挙動を再現しない。
- 独立保存用の累積差分D_t（`ybb_ops.py diff`）はこれまでどおり別に作る。petadはそれを読まない。

## 3. 構成

`tools/petad/petad.cpp`（約700行）。oracleと同じobj（`upstream/YaneuraOu/obj-material128`、`HASH_KEY_BITS=128`）にリンクする。ビルドは `tools/petad/build.sh`。

コマンド（stdinに1行、結果は1行JSON。各段階の秒数とメモリを含む）:

| コマンド | 内容 |
|---|---|
| `threads N` | 並列数（読込・convert・逆算・書出し。solveは順次） |
| `load PATH` | 全量構築。upstreamと同じ文字列経路で局面keyを作り、全局面をconvert |
| `apply PATH` | 完成snapshotとの差分だけを反映（§4） |
| `solve` | upstream `solve_repetition_game` の移植。全量で実行 |
| `write PATH` | upstream `write_peta_shock_ybb_book` と同じbyte列。`PATH.tmp`に書いて`_commit`後にrename。既存ファイルは上書きしない |
| `verify-graph` | 全局面を再convertし、差分更新したグラフと比較（独立検査） |
| `check-retro` | 全内部辺について、親が逆算候補に含まれるか検査 |
| `stats` | 規模・メモリ |

保持する状態: 局面ごとの PackedSfen・ply・元の手番・王手・128bit key、入力手列（黒番化Move16＋clamp値、入力順）、convert済みグラフ（CSR）、key→番号のhash表。solve結果はwriteまで保持し、apply/loadで破棄。

## 4. apply の手順（レビュー指摘1の順序）

1. 新snapshotを読み、旧stateとPackedSfen昇順で突き合わせる。一致した局面はkey等を引き継ぎ、新規局面だけPositionからkeyを作る。
2. **最終の局面集合でkey表を先に作る**（重複keyなら失敗）。旧stateはまだ変更しない。
3. 作り直す局面D = 変更局面 ∪ 追加局面 ∪ 追加局面の親 ∪ 削除局面の（残っている）親。親は逆算手生成（§5）で候補keyを作り、**最終の表**で引く。同じsnapshot内の新規A→新規Bの辺も最終の表で見つかる。
4. Dだけをupstreamと同じ規則でconvertし、それ以外は旧グラフの辺を新番号へ付け替える。付け替え中に削除局面への辺が残っていたら親の見落としなので失敗し、旧stateのまま返す。
5. すべて成功してから新stateへ切り替える。

## 5. 逆算手生成（親候補）

先手番化した子局面Bから「直前に後手が指した1手」を戻した局面のkeyを、Zobristの差分計算で直接作る（局面の生成は不要）。盤上の後手駒ごとに: 駒打ちの戻し、移動元の列挙（飛び駒は空マスを遡る）、成りの戻し（移動元/先が7〜9段）、それぞれに「取らなかった」＋「後手の持ち駒の各種（成/不成）を先手駒として戻す」。合法性は見ない上位集合で、余分な候補は表で外れるか、当たっても通常のconvertで作り直すだけなので無害。

検査（`check-retro`）: 全内部辺41,259,783本で見落とし0。候補keyは平均約130/局面。レビューの指摘どおり、これは現在の実データでの網羅性で、任意の将来局面の証明ではない。任意局面については、各applyで「削除局面への残存辺」を検出して失敗させる検査と、定期的な `verify-graph`・oracle比較で補う。

## 6. Tier 2（SCC単位の差分solve）を見送った理由

内部辺のSCCで縮約したDAGを使えば、値の再計算は変化した成分から上流へ限定できる。しかし `positive()` の選択手はグローバルなqueue順で最初に届いた辺で決まり、depth優先は全体BFS、同点手の許可は全体`certify`に依存する。出力の-1補正とdepthは選択手に依存するため、byte一致の証明と検証のコストが大きい。現状の1周期は約80秒（単独）なので不要。

## 7. 検証結果

`reports/petad-tests-20261027.md`。テストsnapshotは `tools/petad/make_variant.py`（petadとは独立した経路）で作成。

| 試験 | 一致 |
|---|---|
| load full → solve → write（配備候補 `ebcaae8f…`） | ○ |
| s0(2万削除) load → apply full（追加2万） | ○ |
| full → apply s0（削除2万） | ○ |
| 続けて apply s2（追加19,997・削除4,997・改変19,970［順序だけ4,996を含む］） | ○ |
| 続けて apply full | ○ |
| 各applyの後の verify-graph | 不一致0 |
| 実採掘snapshot（30分、9,553局面追加）→ apply | ○（§8） |

単独時の時間（threads8）: load 46秒、apply 2.1〜2.4秒、solve 約75秒、write 約2.2秒。

## 8. 同時負荷試験と実採掘snapshot

`tools/petad/load_test.py`、結果 `reports/petad-loadtest-20261027.json` / `.log`。作業用コピーのBookMinerCpp（水匠11Plus multi12、Threads1、Hash256MB、1M nodes）で `pn 30 9999` の候補12,959局面を30分採掘。対局は**floodgateへは接続せず**、同じ水匠のThreads1 `go infinite` でCPU負荷だけ再現した。petadは threads3、BelowNormal。

| 項目 | 結果 |
|---|---|
| 30分の採掘で増えた局面 | 9,553（変更0・削除0） |
| BookMinerの `w` 保存（採掘中） | 201.7秒（採掘前の初回保存は114.0秒） |
| petad apply（採掘・対局と同時） | 5.5秒、再convert 15,063局面 |
| petad solve（同時） | 153.0秒（単独時の約2倍） |
| petad write（同時） | 4.4秒 |
| **petad 1周期（同時）** | **163.0秒** |
| 出力SHA | `68c5e8e2…` = 同じsnapshotのoracle全量（採掘停止後に604秒）と**一致** |
| 空き物理メモリの最小値 | 3.64GiB |
| commit chargeの最大値 | 34.5GiB（物理32GiBを超えた。pagefile込みの予約量で、ページングの実測ではない） |

30分周期の予算には、BookMinerの保存（約3.5分）＋petad（約3分）＋既存gate（合法手probe等）が入る。petad部分は十分に収まる。**メモリは余裕が小さい**: PIPELINE.mdの目安「空き6GiB以上」を下回った。BookMiner本体（通常DB＋peta定跡の読込）、12エンジン、petad（ピークcommit約7.8GB）が重なるため。運用前に、petadのapply中の一時二重化の削減、BookMinerのpeta定跡の保持方法、採掘並列数のいずれかで余裕を作るか、ページングと対局の応答時間を実測して判断する。

## 9. 運用への組込み（未実施）

1. petadを監督プロセスの子として常駐させる。起動時は直近の完成snapshotを `load`。
2. BookMinerの `w` 完了タグ（`[ManualBackupDone] path=`）で得た完成snapshotを `apply` → `solve` → `write` で `releases/<世代>/peta.ybb` に出す。
3. 既存の `legal_probes.py --release-gate` 等のgateを通して READY にする。petadの出力は「全量比較済み」ではないので、配備判断とは別に、oracle全量比較を背景で定期実行する（初期は全世代、安定後に頻度を下げる判断はデータを見てから）。不一致・apply失敗・solve失敗のときは配備を止め、前世代を使い続ける。
4. 対局境界での世代固定（`PIPELINE.md` §5）は petad とは独立に必要。
