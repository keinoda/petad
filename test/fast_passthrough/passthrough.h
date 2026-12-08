// 配線の確認用: 高速版の差し込み口に solve_safe をそのまま入れたもの（本家ヘッダーを使うので試験専用）。
#pragma once
namespace petad_fast {
template<class Graph> void solve(const Graph& graph, petad::SolveOutput& out) {
	petad::solve_safe<YaneuraOu::Book::PetaRetrograde::Solver>(graph, out);
}
}
