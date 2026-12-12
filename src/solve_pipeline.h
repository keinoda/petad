// petad の solve 段（upstream PetaShock::solve_repetition_game の移植）を、petad 本体と試験の両方から使えるようにしたもの。
// 依存は標準ライブラリだけ。solver は呼び出し側が include し、テンプレート引数で渡す。
//
// solve_reference: 2026-11-04 版 petad.cpp の cmd_solve と同じ手順。出力配列はバイト単位で同じでなければならない。
// solve_safe     : reference から、必ず通る certify（旧 petad.cpp:604）を省いたもの。結果は reference と同じ。
//                  省けることの証明は docs/analysis/fable-r2-synthesis.md §2.5 案1。
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "output_compare.h"

namespace petad {

using Index = uint32_t;
constexpr Index NONE = 0xffffffffu; // Book::PetaRetrograde::None と同じ値
constexpr uint16_t BOOK_DEPTH_MAX = 9999;

// upstream の BookMove 相当。leaf なら data は評価値（depth は常に0）、内部手なら data は子の局面番号。
struct GMove {
	uint16_t move; uint8_t leaf; uint8_t pad; uint32_t data;
	int16_t value() const { return int16_t(uint16_t(data)); }
	static GMove internal(uint16_t m, uint32_t next) { return GMove{m, 0, 0, next}; }
	static GMove leaf_move(uint16_t m, int16_t v) { return GMove{m, 1, 0, uint32_t(uint16_t(v))}; }
};
inline bool operator==(const GMove& a, const GMove& b) { return a.move == b.move && a.leaf == b.leaf && a.data == b.data; }

// solve が読むグラフの中身。petad では State の配列を指す。
struct GraphData {
	uint64_t n = 0;                   // 局面数
	const uint64_t* g_off = nullptr;  // n+1 個。局面 p の手は g[g_off[p] .. g_off[p+1])
	const GMove* g = nullptr;
	const uint8_t* checked = nullptr; // n 個。局面 p の手番側が王手されているか
};

// upstream の PetaGraph と同じ見え方をする Solver 用グラフ。状態 v は局面 v/2、手番側は v&1（0 が先手番化した側）。
struct PetaGraph {
	GraphData s;
	std::vector<uint64_t> offsets;
	std::vector<std::pair<Index, Index>> predecessors;
	explicit PetaGraph(const GraphData& d) : s(d), offsets(d.n + 1, 0) {
		for (uint64_t t = 0; t < s.g_off[s.n]; ++t) if (!s.g[t].leaf) ++offsets[size_t(s.g[t].data) + 1];
		for (size_t i = 1; i < offsets.size(); ++i) offsets[i] += offsets[i - 1];
		predecessors.resize(offsets.back());
		auto cursor = offsets;
		for (Index v = 0; v < s.n; ++v)
			for (Index j = 0; j < s.g_off[v + 1] - s.g_off[v]; ++j) {
				const auto& m = s.g[s.g_off[v] + j];
				if (!m.leaf) predecessors[cursor[m.data]++] = {v, j};
			}
	}
	const GMove& mv(Index v, Index j) const { return s.g[s.g_off[v / 2] + j]; }
	Index size() const { return Index(s.n * 2); }
	int owner(Index v) const { return int(v & 1); }
	bool checked(Index v) const { return s.checked[v / 2]; }
	Index degree(Index v) const { return Index(s.g_off[v / 2 + 1] - s.g_off[v / 2]); }
	Index child(Index v, Index j) const { const auto& m = mv(v, j); return m.leaf ? NONE : Index(m.data * 2 + (1 - (v & 1))); }
	int score(Index v, Index j) const { return mv(v, j).value(); }
	template<class F> void parents(Index v, F f) const {
		for (auto i = offsets[v / 2]; i < offsets[v / 2 + 1]; ++i)
			f(predecessors[i].first * 2 + (1 - (v & 1)), predecessors[i].second);
	}
	// 以下は高速版のための読み取り専用の補助。upstream の Solver は使わない。
	Index positions() const { return Index(s.n); }
	uint64_t edge_base(Index p) const { return s.g_off[p]; } // 局面 p の手 j は全体の手番号 edge_base(p)+j
	uint64_t edges() const { return s.g_off[s.n]; }
	// 局面 p の手 j の子局面番号。leaf なら NONE。
	Index child_position(Index p, Index j) const { const auto& m = s.g[s.g_off[p] + j]; return m.leaf ? NONE : Index(m.data); }
	// 局面 p の親（親局面, 手番号）を列挙する。
	template<class F> void parent_positions(Index p, F f) const {
		for (auto i = offsets[p]; i < offsets[p + 1]; ++i) f(predecessors[i].first, predecessors[i].second);
	}
};

// solve の結果。write が読むのは selected / keep_ties / vd_value / vd_depth の4配列だけ。
struct SolveOutput {
	std::vector<Index> selected;     // 局面ごとの選択手（局面内の手番号）
	std::vector<uint8_t> keep_ties;  // 同点手の -1 補正を depth 一致で免除してよいか
	std::vector<int16_t> vd_value;   // BookNode::vd の値
	std::vector<uint16_t> vd_depth;  // BookNode::vd の depth
	// 以下は報告用。出力バイトには影響しない。
	uint64_t restricted_positions = 0, finite_depth_nodes = 0;
	uint64_t core_states[2] = {0, 0};
	uint64_t propagation_edges = 0, local_calls = 0, local_edges = 0;
	double values_s = 0, policy_s = 0, ties_s = 0;
	std::vector<std::pair<std::string, double>> timings; // 細かい区間（秒）
};

inline double now_seconds() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

namespace detail {

template<bool CanonicalCertify, template<class> class SolverT, class Graph>
void solve_upstream(const Graph& graph, SolveOutput& out) {
	out = SolveOutput();
	auto mark = [&](const char* name, double& since) { double t = now_seconds(); out.timings.emplace_back(name, t - since); since = t; };
	const double t0 = now_seconds();
	double t = t0;
	SolverT<Graph> solver(graph);
	if (!solver.solve()) throw std::runtime_error("peta_shock: " + solver.error);
	mark("solve", t);
	const double t_solve = t;
	for (Index v = 0; v < graph.size(); v += 2) {
		if (solver.values[v] != solver.values[v + 1]) throw std::runtime_error("peta_shock: asymmetric canonical values.");
		solver.policy[v + 1] = solver.policy[v];
	}
	if (CanonicalCertify) {
		if (!solver.certify()) throw std::runtime_error("peta_shock canonical policy: " + solver.error);
		mark("canonical_certify", t);
	}
	if (!solver.prefer_signed_depth(true)) throw std::runtime_error("peta_shock signed-depth policy: " + solver.error);
	mark("signed_depth", t);
	const double t_depth = t;
	const uint64_t n = graph.size() / 2;
	auto& selected = out.selected;
	selected.resize(n);
	std::vector<uint16_t> depth(n, BOOK_DEPTH_MAX);
	std::vector<uint8_t> state(n, 0);
	std::vector<Index> path;
	for (Index v = 0; v < n; ++v) selected[v] = solver.policy[2 * v];
	for (Index root = 0; root < n; ++root) {
		if (state[root]) continue;
		auto v = root;
		path.clear();
		while (!state[v]) {
			state[v] = 1;
			path.push_back(v);
			Index w = graph.child(2 * v, selected[v]);
			if (w == NONE) break;
			v = w / 2;
		}
		while (!path.empty()) {
			v = path.back(); path.pop_back();
			Index w = graph.child(2 * v, selected[v]);
			depth[v] = w == NONE ? 0 : uint16_t(std::min(int(depth[w / 2]) + 1, int(BOOK_DEPTH_MAX)));
			state[v] = 2;
		}
	}
	mark("depth_walk", t);
	auto& keep = out.keep_ties;
	keep.assign(n, 1);
	auto permits_tie = [&](Index v, Index j) {
		if (!keep[v / 2]) return j == solver.policy[v];
		auto w = graph.child(v, j);
		int d = w == NONE ? 0 : std::min(int(depth[w / 2]) + 1, int(BOOK_DEPTH_MAX));
		return solver.edge_value(v, j) == solver.values[v] && d == depth[v / 2];
	};
	std::vector<uint8_t> restricted(graph.size(), 0);
	solver.certify_with(permits_tie, &restricted);
	for (Index v = 0; v < n; ++v)
		if (restricted[2 * v] || restricted[2 * v + 1]) keep[v] = 0;
	mark("ties_restrict", t);
	if (!solver.certify_with(permits_tie)) throw std::runtime_error("peta_shock alternatives: " + solver.error);
	mark("ties_certify", t);
	out.vd_value.resize(n); out.vd_depth.resize(n);
	for (Index v = 0; v < n; ++v) {
		out.vd_value[v] = int16_t(-solver.values[2 * v]);
		out.vd_depth[v] = uint16_t(std::min(int(depth[v]) + 1, int(BOOK_DEPTH_MAX)));
		out.finite_depth_nodes += depth[v] < BOOK_DEPTH_MAX;
	}
	out.restricted_positions = uint64_t(std::count(keep.begin(), keep.end(), uint8_t(0)));
	out.core_states[0] = solver.core_size(0); out.core_states[1] = solver.core_size(1);
	out.propagation_edges = solver.propagation_edges; out.local_calls = solver.local_calls; out.local_edges = solver.local_edges;
	const double t_end = now_seconds();
	out.values_s = t_solve - t0; out.policy_s = t_depth - t_solve; out.ties_s = t_end - t_depth;
}

} // namespace detail

template<template<class> class SolverT, class Graph>
void solve_reference(const Graph& graph, SolveOutput& out) { detail::solve_upstream<true, SolverT>(graph, out); }

template<template<class> class SolverT, class Graph>
void solve_safe(const Graph& graph, SolveOutput& out) { detail::solve_upstream<false, SolverT>(graph, out); }

inline OutputArrays output_arrays(const SolveOutput& o) {
	OutputArrays a;
	a.selected = o.selected.data(); a.keep_ties = o.keep_ties.data(); a.vd_value = o.vd_value.data(); a.vd_depth = o.vd_depth.data();
	a.sizes[FIELD_SELECTED] = o.selected.size(); a.sizes[FIELD_KEEP_TIES] = o.keep_ties.size();
	a.sizes[FIELD_VD_VALUE] = o.vd_value.size(); a.sizes[FIELD_VD_DEPTH] = o.vd_depth.size();
	return a;
}

// 2つの結果の出力4配列を、大きさと全要素について比べる（a が基準。局面数は a.selected の要素数）。
inline OutputDiff diff_outputs(const SolveOutput& a, const SolveOutput& b, size_t max_examples = 16) {
	return compare_output_arrays(a.selected.size(), output_arrays(a), output_arrays(b), max_examples);
}

// 同じなら空、違えば食い違いの要約（最初の食い違いと、項目ごとの件数）を返す。
inline std::string compare_outputs(const SolveOutput& a, const SolveOutput& b) {
	return describe_output_diff(diff_outputs(a, b), "a", "b");
}

} // namespace petad
