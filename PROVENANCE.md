# 出どころ

各ファイルの出どころと、公開版（このリポジトリ）を作るときに行ったことの記録。

## 初回コミット

初回コミットは、2026-12-08 時点で本番に使われている petad の中身をそのまま写したもの。
本番機の作業フォルダー（以下 `$YOSC`）から取った。

| リポジトリ内 | 元の場所 | SHA-256 |
|---|---|---|
| src/petad.cpp | tools/petad/petad.cpp（2026-11-04 02:45） | 5f48b034eb6e5da710d02b9605a85ca1319710c6595583f39b1529be56114b58 |
| build.sh（初回のみ。現在は開発用ラッパー） | tools/petad/build.sh | d65af0a9e29d15be9f80e00c0b11e7b91bd77657fbfc8aad1928d2ad394cf927（元のファイルの値。公開版ではパスの行を置き換えたので一致しない） |
| tools/drive.py | tools/petad/drive.py | 8255db9ab17fb81171af9355df86e46bcf72eba02148f3f06f16684b493c0589 |
| tools/load_test.py | tools/petad/load_test.py | ce6953535adc9ca4ee6f2f21692ae9b97be6eaa060838ef473f484c0156d5391 |
| tools/make_variant.py | tools/petad/make_variant.py | 02c3682d509fbb82b0a2dead75052cbc848fab9726d947ef63f86c2ae975eb17 |
| solver/upstream/peta_shock_solver.h | upstream/YaneuraOu/source/book/peta_shock_solver.h（0f42139） | 23120b611b4b80e2742d64caed67333a595a794b9694af7cd8babe6f384edf64（取り込んだときの、改行が CRLF の写しの値。現在の写しは改行が LF で、値が違う。下の「公開前の点検と修正」） |
| docs/*.md, docs/reports/petad-tests-20261027.md | YOSC 直下と reports/ | — |
| docs/analysis/fable-r2-synthesis.md | Fable 5.2 による検討24件の統合（2026-12-06） | — |

本番のバイナリ（リポジトリには入れない）:

| ファイル | 日時 | SHA-256 |
|---|---|---|
| runtime/petad/petad.exe | 2026-11-04 02:45 | c258409e37179a10fb5b62ea5ef4f9a5abb6b4f007c168f5a1cd3927fa1bb930 |
| runtime/material128/YO-MATERIAL.exe（oracle） | 2026-10-27 09:32 | 62ce95367e494aedc92a598d77c945d7bb97e0e0a4bf8521c493c4c9248bc4cd |

取り込んだ時点では、oracle との全量一致の記録は 2026-10-27 のもの（docs/reports/petad-tests-20261027.md）しか無く、
11-04 の petad.cpp・petad.exe で一致を確かめた記録は見つかっていなかった。
その後、2026-12-13 の全量検証で、本番の petad.exe（11-04 版）の写しの出力が oracle と一致することを確かめた（docs/reports/windows-20261213.md）。

## 後から加えたもの

| リポジトリ内 | 出どころ |
|---|---|
| src/petad_fast_solver.h | Fable 5.2 の3回目（2026-12-08）の候補 r3-bold-2 をそのまま（SHA-256 88b60f8ff99d4be1680952528272b8d992493c483c281c2f7f80c8a5075abfcd）。選定の根拠は docs/fast-solver.md |
| src/platform.h、fast_check.h、output_compare.h、fingerprint.h、graph_io.h、ledger.h、build_info.h、packed_sfen_check.h | 2026-12-12 の Checked 方式の改良で新しく書いたもの（docs/reports/checked-hardening-20261212.md）。src/petad.cpp は 11-04 版に、この改良の変更を加えたもの。Ref の solve の手順（solve_pipeline.h の solve_reference）と solver/upstream は変えていない |
| test/fast_check_test、test/graph_replay、test/integration、test/linux、test/tools、scripts/fast_migration_report.py、scripts/build_defines.sh | 同じ改良で加えた試験と道具 |
| THIRD_PARTY_NOTICES.md、solver/upstream/README.md、src の各ファイルの SPDX と著作権表示 | 公開前の点検で加えたもの（下の「公開前の点検と修正」） |
| test/e2e/ | 開発用リポジトリの e54dd1c 系列から統合。small.txt は手書き、ほかは gen_fixture.cpp で生成。expected.json は固定した upstream の Linux oracle の出力ハッシュ。失敗した apply の後は solve を拒否する仕様（docs/checked-solver.md §7）に、期待値を合わせた |

## 公開版について

このリポジトリは、非公開の開発用リポジトリ `petad_dev` の内容を、公開のために整理したもの。

### 履歴

開発用リポジトリの25コミットを、節目ごとの8コミットにまとめ直した。最初の7コミットの中身は、開発用リポジトリの
対応するコミットの中身から、下の「含めなかったもの」を除き、「置き換えたもの」を置き換えたもの。
コミットの日時は、対応する開発用コミットの日時。8番目（公開に向けた整理）と、それより後のコミット（公開前の点検と修正）は、
このリポジトリで行った作業で、開発用リポジトリに対応するコミットは無い。

設計資料と検証記録に出てくるコミット ID は、開発用リポジトリのもの。対応は次のとおり。

| 開発用リポジトリ | このリポジトリ | 内容 |
|---|---|---|
| a57bc16 | b7dd49f | 本番で稼働していた petad（2026-11-04 版）の取り込み |
| a2e14c9 | dddb4de | solve の手順の切り出し、失敗後に旧世代を書き出す経路の除去 |
| ad24f88 | beaa219 | 突き合わせ試験の強化、合成ベンチ、全量検証スクリプト |
| fd5154a | bccffbb | 高速版 solver の組み込みと方式の選択 |
| d683ce0、d312a20 | 13a6985 | Checked: Fast を別プロセスで検査（d312a20 は d683ce0 に報告を足したもの） |
| 9b6603f、ec88397 | 259f814 | メモリ上限・時間枠・移行判定の見直し（ec88397 は 9b6603f に報告を足したもの）。Windows 実機で認定を受けた版 |
| e54dd1c、fd77c85 | ca48efa | 小規模 E2E の統合（e54dd1c の系列）、開発ビルドと本番配備の分離、認定の記録 |

### ソースの指紋と認定

ビルドに埋め込まれるソースの指紋（`PETAD_SOURCE_SHA256`）は、`src/` と `solver/upstream/` の各ファイルの SHA-256 から作る
（scripts/build_defines.sh）。

指紋の値は、ソースだけでなく、ビルドする環境の `sha256sum` が出す行の形でも変わる。指紋は `sha256sum` の出力の行
（ハッシュとファイル名）を並べたものから作っていて、ファイル名の前が空白2つの環境と、空白と `*` の環境があるためである。
同じソースでも、環境によって次のどちらかの値になる。

| ソース | `*` の無い形（Linux の `sha256sum`） | `*` の付く形（Linux では `sha256sum -b`） |
|---|---|---|
| 版 2026.12.12-checked2（開発用リポジトリの ec88397。このリポジトリの 259f814、ca48efa も同じ） | `6e380ef6a23f9dd592d4a41b9a9571100e2ee228225b25cf5a22b0c68c95919f` | `c491ac73076219600e742bd15e28d940419bfcfb718c096c160ad194442e73ed` |
| 版 2026.12.13-checked3（eac2268 以降） | `c6b556505b05bb4ea1395adae0adcadbcd9d33d8085a4b2ed06033fe2229c5af` | `75f541b48e2ab9828e549f7f108f3ce5cf51783676a375e5cc0570515d1fda32` |

認定の記録にある値は、checked2（本番機でビルド）が `*` の無い形、checked3（開発機でビルド）が `*` の付く形である。
どちらも Windows（MSYS2）でビルドしたものだが、形が違う。4つの値は、Linux で計算して確かめた。
`petad --version` の `source_sha256` を記録と比べるときは、形の違いで値が変わることに注意する。違う値でも、上の表のもう一方の値と
同じなら、ソースは同じである。

- 2026-12-13 に Windows 実機で認定を受けた実行ファイルは、開発用リポジトリの ec88397 からビルドしたもので、指紋は
  `6e380ef6a23f9dd592d4a41b9a9571100e2ee228225b25cf5a22b0c68c95919f`、版は 2026.12.12-checked2。本番機で稼働しているのは、この実行ファイルである。
- 上の表の7コミットでは、`src/` と `solver/upstream/` は開発用リポジトリと同じバイトのままで、指紋も同じ値になる。
- 公開前の点検と修正（下）で `src/` と `solver/upstream/` を変えたので、現在のソースの指紋はこの値と違う（版は 2026.12.13-checked3）。
  現在の値は `petad --version` の `source_sha256` で分かる。
- 現在のソースは、2026-12-13 に開発機で、コミット eac2268 からビルドした実行ファイルを全量検証で認定した（docs/reports/windows-20261213-checked3.md）。
  認定はその実行ファイルだけが対象なので、ビルドし直したものを本番に入れる前には、改めて全量検証で認定する（README の「全量検証と認定」）。

高速版 solver の識別子（`PETAD_FAST_SOLVER_ID`）の材料である `src/petad_fast_solver.h`・`src/solve_pipeline.h`・`src/output_compare.h` は、
公開前の点検でも1バイトも変えていない。この3ファイルとコンパイラの版・フラグが同じなら識別子は変わらず、本番で積んでいる Fast の照合の実績
（Fast 単独への移行の判定に使う。docs/checked-solver.md §11）を、新しい実行ファイルが引き継ぐためである。
このため、この3ファイルにだけは SPDX と著作権表示のヘッダーを入れていない（THIRD_PARTY_NOTICES.md）。
`tools/` の3ファイルも、上の表の SHA-256 のまま変えていない。

### 含めなかったもの

| 開発用リポジトリ内 | 内容 | 理由 |
|---|---|---|
| analysis/ | 高速版 solver を生成 AI に依頼したスクリプトと、その入力・状態・生の出力 | 作業の過程の記録で、製品と検証には使わない |
| solver/fast/candidates/ | 高速版の候補ヘッダー5本 | 採用した r3-bold-2 は `src/petad_fast_solver.h` と同じ。ほかは採用しなかった |
| docs/reports/peta-phase-timing-20261027.log、petad-loadtest-20261027.json | 2026-10-27 の計測のログ | 個人の環境のパスを含む。要点は docs/INCREMENTAL_PETA_DESIGN.md と docs/reports/petad-tests-20261027.md にある |

このため、資料の中に、このリポジトリに無いファイルへの参照が残っている（上の3つと、本番機の作業フォルダーの中の
`tools/petad/`、`runtime/`、`reports/` など）。資料は書かれた時点の内容のままにしてある。

### 置き換えたもの

個人の環境に固有のものを、環境変数や一般的な書き方に置き換えた。過去のコミットも、置き換えた後の内容にしてある。

| 対象 | 置き換え |
|---|---|
| build.sh（初回〜）、build_dev.sh | 作業フォルダーの既定のパス → 環境変数 `YOSC`（必須） |
| scripts/validate_full.py（以前の名前は validate_on_shogi.py） | 同じく `YOSC`。未設定で既定の場所が要るときは、始める前に止まる。検証の作業フォルダーの既定は、個人の環境のパスから `<リポジトリ>/build/validate`（`PETAD_VALIDATE_WORK` で変更可）に |
| scripts/validate_full.cmd（以前の名前は validate_on_shogi.cmd） | Python の絶対パス → 環境変数 `PY`（既定は `py`） |
| test/linux/build_linux.sh | やねうら王の作業コピーの既定のパス → 環境変数 `YANEURAOU`（必須） |
| test/build_msvc.cmd | Visual Studio の固定のパス → vswhere で探す（`VCVARS64` で指定可） |
| upstream.lock | `checkout` の値を `$YOSC/upstream/YaneuraOu` に（この項目はスクリプトからは読まれない） |
| 定跡の呼び名 | 本番の3つの定跡の呼び名を、例示用の `book1`・`book2`・`book3` に。スクリプト・試験・資料（日付入りの記録を含む）のすべてと、過去のコミット |
| 機械の名前 | スクリプト・試験・現在の動作を説明する資料では、SHOGI → 本番機、X3 → 開発機。日付入りの記録（docs/reports/、docs/analysis/、docs/INCREMENTAL_PETA*.md）と、過去のコミットの中身・コミットメッセージには当時の名前が残っている |
| 資料の中のパス | 作業フォルダーのパスの記述を `$YOSC` や `<作業フォルダー>` に |
| docs/analysis/fable-r2-synthesis.md | 冒頭の生成時の注記（1行のコメント）を削除 |

動作に関わるのは、個人の環境の既定の場所が無くなり、環境変数の設定（`YOSC`・`YANEURAOU`）が必須になった点である。

### 公開に向けた整理（8番目のコミット）

LICENSE の追加、README とこの文書の書き直し、含めなかったファイルへの参照の整理（docs/fast-solver.md、test/eval_candidates.sh、
test/stress_candidate.sh、.gitignore、.gitattributes）、build_dev.sh での `YOSC` の Windows 形式のパスの受け付けを行った。

### 公開前の点検と修正（8番目より後のコミット）

公開の前に、スクリプト・試験・ソース・資料を点検して直した。

- **スクリプトと試験**: scripts/validate_on_shogi.{py,cmd} を validate_full.{py,cmd} に改名した。既定の場所を機械に依らないものにし、
  入力や道具が足りないときは、指定すべき引数を示して始める前に止まるようにした。validate_full.cmd・test/eval_candidates.sh・
  test/stress_candidate.sh が、失敗のときに 0 以外の終了コードを返すようにした。test/e2e/setup_linux.sh はビルドの識別情報を埋め込み、
  作る exe の名前を petad.exe にした。
- **ソース（`src/`）**: 異常時の不具合を直した。数値の設定（命令と環境変数）の検査、申告された手数がファイルに収まらない YBB の拒否、
  記録の累積の引き継ぎ、記録の準備の失敗で常駐が落ちないこと、など。通常の入力に対する出力は変わらない（小規模 E2E の期待値は変えていない）。
  版を 2026.12.13-checked3 にした。各ファイルに SPDX（GPL-3.0-or-later）と著作権表示を入れた（上の3ファイルを除く）。
- **やねうら王の写し**: solver/upstream/peta_shock_solver.h の改行を CRLF から LF に変え、やねうら王の git の blob
  （`39012f7d5bc75963549875f884ac6099b78259af`）と同じバイトにした。内容は同じで、変わったのは改行だけである。
  SHA-256 は、CRLF のとき `23120b611b4b80e2742d64caed67333a595a794b9694af7cd8babe6f384edf64`、
  LF のいま `477e3ac4e25e43f173ec620b8a7d0f5bd3ba44c255d6b2cc1d9da4e574e42507`。upstream.lock は LF の値と blob の ID を持つ。
  ビルドのスクリプトは CR を除いてから比べるので、やねうら王の作業コピーの改行が CRLF でも LF でも通る。
- **ライセンスの表示**: petad 自体を GPL v3 以降（GPL-3.0-or-later）と明記し、THIRD_PARTY_NOTICES.md（やねうら王、xxHash）と
  solver/upstream/README.md を加えた。
- **資料**: README、docs/checked-solver.md、docs/fast-solver.md、この文書を、現在のソースとスクリプトに合わせて直した。
  日付入りの記録は、上の「置き換えたもの」の置き換えと、2026-12-12 の報告2本の冒頭への追記（Windows 実機での検証を 12-13 に実施したこと）を除いて、
  当時のままである。

Linux 上の試験（小規模 E2E、test/integration/run_tests.py、test/integration/test_validate.py）は、これらの変更の後で実行して確かめた。
Windows では、2026-12-13 に開発機で、変更後のソースとスクリプトを使ってビルド、小規模 E2E、全量検証を行った
（docs/reports/windows-20261213-checked3.md。まだ確かめていないものは README の「状態」）。
この後、scripts/bookminer_petad.py（BookMinerCpp 用の補助スクリプト）を加え、run_tests.py と test_validate.py を、
自分で作ったものでないフォルダーを消さないように直した。`src/` と `solver/upstream/` は変えていない。

## ライセンス

Copyright (C) 2026 478 (shuhei-kc)

petad 自体は GNU General Public License version 3 以降（LICENSE。SPDX: `GPL-3.0-or-later`）。やねうら王（GPL v3）のソースを取り込んでビルドし、
`solver/upstream/peta_shock_solver.h` はその写しである。第三者のコードの表示は THIRD_PARTY_NOTICES.md にある。
