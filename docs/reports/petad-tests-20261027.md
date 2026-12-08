# petad 検証結果（2026-10-27）

oracle = runtime/material128/YO-MATERIAL.exe の `makebook peta_shock S.ybb out.ybb threads 2`。petadは threads 8。
テストsnapshotは tools/petad/make_variant.py で最終基盤 full.ybb から作成（s0: 2万局面削除 seed1、s2: 5千局面削除 seed7＋2万局面改変 seed8［順序4996/値4975/手削除5032/ply4987］）。

| 試験 | petad出力SHA | oracle SHA | 一致 |
|---|---|---|---|
| load full → solve → write | ebcaae8f… | ebcaae8f…（配備候補） | ○ |
| load s0 → apply full（追加2万） | ebcaae8f… | ebcaae8f… | ○ |
| load full → apply s0（削除2万） | 23242450… | 23242450… | ○ |
| 続けて apply s2（追加19997・削除4997・改変19970） | 945d9542… | 945d9542… | ○ |
| 続けて apply full（追加5000・改変19988） | ebcaae8f… | ebcaae8f… | ○ |

- 各applyの後に verify-graph（全局面を再convertして比較）を実行し、すべて不一致0。
- check-retro: 全内部辺41,259,783本で親の見落とし0（候補key 28.2億、平均約130/局面）。
- 時間: load 約46秒、apply 約2.1〜2.4秒、solve 約75秒、write 約2.2秒。1周期（apply+solve+write）約80秒。
- メモリ: ピークコミット約7.96GB（apply中）。採掘・対局と同時の測定は未実施。

## 実採掘＋同時負荷（同日）

`reports/petad-loadtest-20261027.json`。12worker採掘30分（9,553局面追加）＋対局相当1thread（floodgate非接続）と同時に petad apply/solve/write = 163.0秒。出力SHA `68c5e8e2…` は同じsnapshotのupstream全量と一致。空き物理メモリ最小3.64GiB、commit charge最大34.5GiB。
