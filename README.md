# petad_dev

petad（常駐する差分ペタショック化）の開発用リポジトリ。

- 正しさの基準: 同じ snapshot に対する oracle `YO-MATERIAL.exe makebook peta_shock` の出力とバイト一致すること。
- やねうら王本体は入れない。`upstream.lock` の作業コピー（oracle と同じもの）を参照してビルドする。
- 本番の petad は SHOGI の `$YOSC/runtime/petad/petad.exe`。GUI（`tools/gui_workflow.py`）が子プロセスとして起動し、1行の命令と1行の JSON 応答でやり取りする。

| フォルダ | 中身 |
|---|---|
| src/ | petad 本体 |
| solver/upstream/ | 本家 solver ヘッダーの写し（`upstream.lock` の SHA と一致させる） |
| tools/ | 差分入力の生成・負荷試験 |
| docs/ | 設計・レビュー・検証記録・分析 |

出どころは `PROVENANCE.md`。
