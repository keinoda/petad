# solver/upstream

`peta_shock_solver.h` は、[やねうら王](https://github.com/yaneurao/YaneuraOu)の
`source/book/peta_shock_solver.h` をそのまま写したもの（改変なし）。

- 元にしたコミット: `0f421391ae311df9df57dcfcb2b4a78a1972bdf8`
- 著作者: yaneurao（やねうら王プロジェクト）と貢献者。元のファイルに著作権表示のヘッダーは無い。
- ライセンス: GNU General Public License version 3（リポジトリ直下の [LICENSE](../../LICENSE)、[THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md)）
- SHA-256 と git の blob の値は [upstream.lock](../../upstream.lock) にある。改行は LF で、やねうら王の git の blob と同じバイト。

このファイルは編集しない（改行も変えない）。試験（test/fast_check_test、test/solver_diff など）が Ref の solver として include する。
petad 本体は、やねうら王の作業コピーにある同じファイルを include する。ビルドのスクリプトは、両方が upstream.lock の値と
同じであることを確かめてからビルドする（改行の CR は除いて比べる）。

やねうら王を新しいコミットへ上げるときは、このファイルを写し直し、upstream.lock の `commit`・`sha256`・`git_blob` を合わせて書き換える。
