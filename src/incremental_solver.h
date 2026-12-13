// 直前の解を使い、変更にも循環にも到達しない部分を再計算から外す。
// 部分グラフを作る条件と同点手の扱いは docs/incremental-solve.md を参照。
#pragma once

#include "solve_pipeline.h"

namespace petad {

struct IncrementalStats {
	Index affected = 0; // 変更または循環へ到達できる局面（自身を含む）
	Index boundary = 0; // その外で、手の決定順と距離を再現するために残した局面
	Index reused = 0;
	double select_s = 0; // 再計算する範囲の選別
};

namespace detail {

// old_of は apply が再変換した行を NONE にした、新番号から旧番号への写像。
// それ以外の行では子の番号だけを付け替え、指し手の順番と値は変えていない。
inline std::vector<Index> select_positions(const PetaGraph& g, const std::vector<Index>& old,
                                           const OutputArrays& previous, IncrementalStats& stats) {
	const auto* vd = previous.vd_value;
	const auto old_size = *std::min_element(previous.sizes, previous.sizes + FIELD_COUNT);
	// 未確定の内部手数を数え、変更のない行を末端から取り除く。
	// 取り除いた側は子について閉じた DAG。循環とその全祖先は残る。
	std::vector<Index> pending(g.positions()), queue;
	queue.reserve(g.positions());
	for (Index p = 0; p < g.positions(); ++p) {
		if (old[p] == NONE) { pending[p] = NONE; continue; }
		if (old[p] >= old_size) throw std::runtime_error("incremental: invalid previous index");
		for (Index j = 0; j < g.degree(2 * p); ++j)
			pending[p] += g.child_position(p, j) != NONE;
		if (!pending[p]) queue.push_back(p);
	}
	for (size_t i = 0; i < queue.size(); ++i) {
		g.parent_positions(queue[i], [&](Index p, Index) {
			if (pending[p] != NONE && --pending[p] == 0) queue.push_back(p);
		});
	}

	// 境界の子をいきなり leaf にすると、同点手の先着順や depth が変わる。
	// 直接の子を全て残し、そこからは値を保つ手（同点の全て）を辿る。
	queue.clear();
	for (Index p = 0; p < g.positions(); ++p)
		if (pending[p]) queue.push_back(p);
	stats.affected = Index(queue.size());
	for (size_t i = 0; i < queue.size(); ++i) {
		const Index p = queue[i];
		for (Index j = 0; j < g.degree(2 * p); ++j) {
			const Index q = g.child_position(p, j);
			if (q == NONE || pending[q]) continue;
			if (i >= stats.affected && vd[old[q]] != -vd[old[p]]) continue;
			pending[q] = 1;
			queue.push_back(q);
		}
	}
	stats.boundary = Index(queue.size()) - stats.affected;
	stats.reused = g.positions() - Index(queue.size());

	// カウンタを新番号から部分グラフへの写像に使い直す。元の局面順を保つ。
	Index next = 0;
	for (Index& count : pending) count = count ? next++ : NONE;
	return pending;
}

} // namespace detail

template<class Solve>
void solve_incremental(const PetaGraph& graph, const std::vector<Index>& old_of, const OutputArrays& previous,
                       SolveOutput& out, IncrementalStats& stats, Solve solve) {
	const Index n = graph.positions();
	stats = {};
	if (old_of.empty()) {
		stats.affected = n;
		return solve(graph, out);
	}
	if (old_of.size() != n) throw std::runtime_error("incremental: unexpected mapping size");
	const double start = now_seconds();
	auto local = detail::select_positions(graph, old_of, previous, stats);
	stats.select_s = now_seconds() - start;
	if (!stats.reused) return solve(graph, out);

	const Index count = n - stats.reused;
	if (count) {
		// 既存の solver に渡す。手番号・並び順を保つため、境界から省いた子への手も
		// 削らず、前回の値の leaf にする。対象は最善値より厳密に劣る手だけ。
		std::vector<uint64_t> off(count + 1);
		std::vector<uint8_t> checked(count);
		for (Index p = 0; p < n; ++p) {
			const Index k = local[p];
			if (k == NONE) continue;
			off[k + 1] = off[k] + graph.degree(2 * p);
			checked[k] = graph.checked(2 * p);
		}
		std::vector<GMove> moves;
		moves.reserve(off.back());
		for (Index p = 0; p < n; ++p) {
			if (local[p] == NONE) continue;
			for (Index j = 0; j < graph.degree(2 * p); ++j) {
				GMove m = graph.mv(2 * p, j);
				if (!m.leaf) {
					const Index q = m.data;
					if (local[q] == NONE) m = GMove::leaf_move(m.move, previous.vd_value[old_of[q]]);
					else m.data = local[q];
				}
				moves.push_back(m);
			}
		}
		const PetaGraph part({count, off.data(), moves.data(), checked.data()});
		solve(part, out);
		const auto arrays = output_arrays(out);
		for (auto size : arrays.sizes)
			if (size != count) throw std::runtime_error("incremental: unexpected result size");
	} else out = SolveOutput();

	// 圧縮後の番号は元の番号以下。末尾から展開すれば、まだ読んでいない解を上書きしない。
	out.selected.resize(n); out.keep_ties.resize(n);
	out.vd_value.resize(n); out.vd_depth.resize(n);
	const auto fresh = output_arrays(out);
	out.restricted_positions = out.finite_depth_nodes = 0;
	for (Index p = n; p-- > 0;) {
		const bool reuse = local[p] == NONE;
		const auto& src = reuse ? previous : fresh;
		const Index i = reuse ? old_of[p] : local[p];
		out.selected[p] = src.selected[i]; out.keep_ties[p] = src.keep_ties[i];
		out.vd_value[p] = src.vd_value[i]; out.vd_depth[p] = src.vd_depth[i];
		out.restricted_positions += !out.keep_ties[p];
	}
	// vd_depth は depth+1 を飽和させたもの。自身の vd_depth だけでは 9998 と 9999 を区別できない。
	for (Index p = 0; p < n; ++p) {
		if (out.selected[p] >= graph.degree(2 * p)) throw std::runtime_error("incremental: invalid selected move");
		const Index q = graph.child_position(p, out.selected[p]);
		out.finite_depth_nodes += q == NONE || out.vd_depth[q] < BOOK_DEPTH_MAX;
	}
}

} // namespace petad
