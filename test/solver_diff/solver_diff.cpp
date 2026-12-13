// 本家 solver による solve_reference と、solve_safe・高速版の結果を、ランダムな小さいグラフで突き合わせる。
// 成否・エラー文・出力4配列（selected / keep_ties / vd_value / vd_depth）が1つでも違えば、その入力を書き出して止まる。
//
//   solver_diff [cases] [seed] [max_positions] [shape]
//
// shape:
//   random（既定）: 王手循環・同点・詰み値・千日手・手のない局面などを偏らせて出す。
//   edge          : random に、範囲外の leaf 値・同じ子への重複手・自己ループの多発を足したもの。
//   chain         : 1万局面前後の一本道（depth 9999 の飽和）と、その先の循環・脇道。max_positions は無視する。
//   incremental   : 世代の対を作り、更新後の全量 Ref と差分 solve を突き合わせる。
//
#include "peta_shock_solver.h"
#include "solve_pipeline.h"
#include "incremental_solver.h"
// 高速版は既定で本番と同じ src/petad_fast_solver.h。候補の比較では PETAD_HAVE_FAST か PETAD_FAST_SOLVER で差し替える。
#if defined(PETAD_HAVE_FAST)
#include "petad_fast_selected.h" // build/fast_<名前>/ に生成した、候補ヘッダーを include するだけのファイル
#elif defined(PETAD_FAST_SOLVER)
#include PETAD_FAST_SOLVER
#else
#include "petad_fast_solver.h"
#endif
#define PETAD_FAST_ENABLED 1

#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <random>
#include <string>
#include <vector>

using petad::GMove;
using petad::Index;
using RefSolver = YaneuraOu::Book::PetaRetrograde::Solver<petad::PetaGraph>;

namespace {

struct Case {
	std::vector<uint64_t> off;
	std::vector<GMove> g;
	std::vector<uint8_t> checked;
	petad::GraphData data() const { return {checked.size(), off.data(), g.data(), checked.data()}; }
};

struct Rng {
	std::mt19937_64 e;
	int uni(int lo, int hi) { return int(std::uniform_int_distribution<int>(lo, hi)(e)); }
	bool chance(double p) { return std::uniform_real_distribution<double>(0, 1)(e) < p; }
};

// 王手循環・同点・詰み値・千日手・手のない局面などが十分な頻度で出るように偏らせた生成器。
Case make_random(Rng& r, int max_positions, bool edge) {
	Case c;
	const int n = r.uni(1, std::max(1, r.chance(0.8) ? std::min(12, max_positions) : max_positions));
	const double p_check = std::vector<double>{0.0, 0.05, 0.1, 0.2, 0.3, 0.6}[r.uni(0, 5)];
	const double p_internal = std::vector<double>{0.2, 0.5, 0.8, 1.0}[r.uni(0, 3)];
	const double p_back = std::vector<double>{0.0, 0.2, 0.5, 1.0}[r.uni(0, 3)]; // 番号の小さい局面へ戻る（循環）
	const double p_self = edge ? 0.1 : 0.02;
	const int palette_kind = r.uni(0, 2);
	static const int small[] = {0, 0, 0, 1, -1, 2, -2, 5, -5};
	static const int wide[] = {0, 1, -1, 100, -100, 31999, -31999, 32000, -32000, 31998, -31998};
	static const int outside[] = {32001, -32001, 32767, -32768, 32500, -32500};
	auto leaf_value = [&]() -> int {
		if (edge && r.chance(0.004)) return outside[r.uni(0, 5)];
		if (palette_kind == 0) return small[r.uni(0, 8)];
		if (palette_kind == 1) return wide[r.uni(0, 10)];
		return r.uni(-3, 3) * (r.chance(0.1) ? 10667 : 1);
	};
	c.checked.resize(n);
	for (int p = 0; p < n; ++p) c.checked[p] = r.chance(p_check);
	c.off.assign(n + 1, 0);
	for (int p = 0; p < n; ++p) {
		int degree = r.chance(0.002) ? 0 : r.uni(1, r.chance(0.2) ? 8 : 4);
		int last_child = -1;
		for (int j = 0; j < degree; ++j) {
			uint16_t move = uint16_t(j + 1);
			if (edge && last_child >= 0 && r.chance(0.15)) {
				c.g.push_back(GMove::internal(move, uint32_t(last_child))); // 同じ子への重複手
			} else if (r.chance(p_internal)) {
				int child;
				if (r.chance(p_self)) child = p;                          // 自己ループ
				else if (p + 1 < n && !r.chance(p_back)) child = r.uni(p + 1, n - 1);
				else child = r.uni(0, n - 1);
				c.g.push_back(GMove::internal(move, uint32_t(child)));
				last_child = child;
			} else {
				c.g.push_back(GMove::leaf_move(move, int16_t(leaf_value())));
			}
		}
		c.off[p + 1] = c.g.size();
	}
	return c;
}

// 1万局面前後の一本道。末端は leaf か、手前へ戻る循環。途中に脇道（同点・悪い leaf・近くへの合流・王手）を混ぜる。
Case make_chain(Rng& r) {
	Case c;
	const int n = r.chance(0.2) ? r.uni(19000, 21000) : r.uni(9990, 10010);
	const double p_side = std::vector<double>{0.0, 0.01, 0.1}[r.uni(0, 2)];
	const double p_check = std::vector<double>{0.0, 0.02, 0.2}[r.uni(0, 2)];
	const int end_value = std::vector<int>{0, 1, -1, 32000, -32000, 7}[r.uni(0, 5)];
	c.checked.resize(n);
	for (int p = 0; p < n; ++p) c.checked[p] = r.chance(p_check);
	c.off.assign(n + 1, 0);
	for (int p = 0; p < n; ++p) {
		uint16_t move = 1;
		if (p + 1 < n) {
			if (r.chance(p_side)) {
				// 脇道を本線の前か後に置く
				int kind = r.uni(0, 3);
				bool before = r.chance(0.5);
				auto side = [&]() {
					if (kind == 0) c.g.push_back(GMove::leaf_move(move++, int16_t(r.uni(-3, 3))));
					else if (kind == 1) c.g.push_back(GMove::internal(move++, uint32_t(std::min(n - 1, p + r.uni(2, 5)))));
					else if (kind == 2) c.g.push_back(GMove::internal(move++, uint32_t(std::max(0, p - r.uni(1, 50)))));
					else c.g.push_back(GMove::leaf_move(move++, int16_t(end_value)));
				};
				if (before) side();
				c.g.push_back(GMove::internal(move++, uint32_t(p + 1)));
				if (!before) side();
			} else {
				c.g.push_back(GMove::internal(move++, uint32_t(p + 1)));
			}
		} else {
			int kind = r.uni(0, 2);
			if (kind == 0) c.g.push_back(GMove::leaf_move(move++, int16_t(end_value)));
			else if (kind == 1) c.g.push_back(GMove::internal(move++, uint32_t(std::max(0, p - r.uni(1, 20)))));
			else {
				c.g.push_back(GMove::internal(move++, uint32_t(std::max(0, p - r.uni(1, 20)))));
				c.g.push_back(GMove::leaf_move(move++, int16_t(end_value)));
			}
		}
		c.off[p + 1] = c.g.size();
	}
	return c;
}

struct Result {
	std::string error;
	petad::SolveOutput out;
};

Result run(const std::function<void(const petad::PetaGraph&, petad::SolveOutput&)>& f, const petad::PetaGraph& graph) {
	Result r;
	try { f(graph, r.out); }
	catch (const std::exception& e) { r.error = e.what(); }
	return r;
}

std::string differs(const Result& a, const Result& b) {
	if (a.error != b.error) return "error \"" + a.error + "\" vs \"" + b.error + "\"";
	if (!a.error.empty()) return {};
	return petad::compare_outputs(a.out, b.out);
}

void dump(const Case& c, const std::string& path, const std::string& why) {
	std::ofstream o(path);
	o << "# " << why << "\n# positions " << c.checked.size() << "\n";
	for (size_t p = 0; p < c.checked.size(); ++p) {
		o << p << (c.checked[p] ? " checked" : "") << ":";
		for (uint64_t t = c.off[p]; t < c.off[p + 1]; ++t) {
			const auto& m = c.g[t];
			if (m.leaf) o << " leaf(" << m.value() << ")"; else o << " ->" << m.data;
		}
		o << "\n";
	}
}

// reference の prefer_signed_depth が、最初の certify に落ちて「新旧の和集合で戻す」経路に入るか。
// 網羅の確認だけに使う。upstream の prefer_signed_depth の前半（距離と手の付け替え）を写したもの。
bool signed_depth_fallback(const petad::PetaGraph& g) {
	RefSolver s(g);
	if (!s.solve()) return false;
	const Index n = g.size();
	for (Index v = 0; v < n; v += 2) {
		if (s.values[v] != s.values[v + 1]) return false;
		s.policy[v + 1] = s.policy[v];
	}
	std::vector<Index> distance(n, petad::NONE), pending(n, 0);
	std::deque<Index> queue;
	for (Index v = 0; v < n; ++v) {
		bool leaf = false;
		for (Index j = 0; j < g.degree(v); ++j) {
			if (s.edge_value(v, j) != s.values[v]) continue;
			if (g.child(v, j) == petad::NONE) leaf = true;
			else ++pending[v];
		}
		if (leaf && (s.values[v] >= 0 || pending[v] == 0)) { distance[v] = 0; queue.push_back(v); }
	}
	while (!queue.empty()) {
		auto w = queue.front(); queue.pop_front();
		g.parents(w, [&](Index v, Index j) {
			if (distance[v] != petad::NONE || s.edge_value(v, j) != s.values[v]) return;
			if (s.values[v] < 0 && --pending[v] != 0) return;
			distance[v] = distance[w] + 1;
			queue.push_back(v);
		});
	}
	for (Index v = 0; v < n; ++v) {
		if (distance[v] == petad::NONE) continue;
		auto matches = [&](Index j) {
			auto w = g.child(v, j);
			auto d = w == petad::NONE ? Index(0) : distance[w] == petad::NONE ? petad::NONE : distance[w] + 1;
			return s.edge_value(v, j) == s.values[v] && d == distance[v];
		};
		if (matches(s.policy[v])) continue;
		for (Index j = 0; j < g.degree(v); ++j)
			if (matches(j)) { s.policy[v] = j; break; }
	}
	for (Index v = 0; v < n; v += 2) s.policy[v + 1] = s.policy[v];
	return !s.certify();
}

int incremental_diff(Rng& rng, long long cases, int max_positions) {
	using petad::NONE;
	auto ref = [](const petad::PetaGraph& g, petad::SolveOutput& out) {
		petad::solve_reference<YaneuraOu::Book::PetaRetrograde::Solver>(g, out);
	};
	auto fast = [](const petad::PetaGraph& g, petad::SolveOutput& out) { petad_fast::solve(g, out); };
	long long partial = 0, rejected = 0;
	auto check = [&](const Case& a, const Case& b, const std::vector<Index>& old, long long id) {
		const Result prev = run(fast, petad::PetaGraph(a.data()));
		if (!prev.error.empty()) throw std::runtime_error("invalid initial graph: " + prev.error);
		const petad::PetaGraph graph(b.data());
		const Result full = run(ref, graph);
		petad::IncrementalStats stats;
		const Result part = run([&](const petad::PetaGraph& g, petad::SolveOutput& out) {
			petad::solve_incremental(g, old, petad::output_arrays(prev.out), out, stats, fast);
		}, graph);
		std::string why = differs(full, part);
		if (why.empty() && full.error.empty()) {
			if (full.out.finite_depth_nodes != part.out.finite_depth_nodes ||
			    full.out.restricted_positions != part.out.restricted_positions) why = "depth or tie counts";
			if (id == -2 && (prev.out.selected[7] != 0 || part.out.selected[9] != 1 ||
			    stats.boundary != 1 || stats.reused != 1)) why = "check cycle order or boundary";
			if (id == -1 && (stats.reused != 10001 || part.out.finite_depth_nodes != 10000)) why = "depth saturation";
		}
		if (!why.empty()) {
			const auto name = "solver_diff_fail_incremental_" + std::to_string(id);
			dump(a, name + "_a.txt", why);
			dump(b, name + "_b.txt", why);
			std::printf("MISMATCH incremental case %lld: %s\n", id, why.c_str());
			return false;
		}
		partial += stats.reused > 0 && stats.reused < graph.positions();
		rejected += !full.error.empty();
		return true;
	};

	// docs/analysis/fable-r2-synthesis.md §2.6 の反例。Q に劣る手を足し、その子だけは省けるようにする。
	// 先頭に王手循環を足すと、W1・W2 の値が不変でも V の選択手が入れ替わる。
	auto to = [](Index q) { return GMove::internal(1, q); };
	auto leaf = [](int16_t v) { return GMove::leaf_move(1, v); };
	const Case a{{0,1,2,4,5,6,7,9,11,12},
		{to(1),to(0),leaf(32000),to(8),to(0),to(0),to(3),to(2),to(4),to(5),to(6),leaf(0)}, {0,1,0,0,0,0,0,0,0}};
	const Case b{{0,1,2,3,4,6,7,9,10,12,14,15},
		{to(1),to(0),to(3),to(2),leaf(32000),to(10),to(2),to(0),to(2),to(5),to(4),to(6),to(7),to(8),leaf(0)},
		{0,1,0,1,0,0,0,0,0,0,0}};
	if (!check(a, b, {NONE,NONE,0,1,2,3,NONE,5,6,7,8}, -2)) return 1;

	// 独立な長い一本道を再利用する。depth と vd_depth で飽和し始める位置が1つずれる。
	Case chain{{0}, {}, {}};
	std::vector<Index> identity;
	for (Index p = 0; p <= 10000; ++p) {
		chain.g.push_back(p ? to(p - 1) : leaf(0));
		chain.checked.push_back(0); chain.off.push_back(chain.g.size()); identity.push_back(p);
	}
	Case extra = chain;
	extra.g.push_back(leaf(1)); extra.checked.push_back(0); extra.off.push_back(extra.g.size()); identity.push_back(NONE);
	if (!check(chain, extra, identity, -1)) return 1;

	for (long long k = 0; k < cases; ++k) {
		// 更新後を先に作る。後退辺・不正な行とランダムな行を leaf に戻して、必ず解ける旧世代を作る。
		const Case next = make_random(rng, max_positions, true);
		Case prev{{0}, {}, next.checked};
		std::vector<Index> old;
		for (Index p = 0; p < next.checked.size(); ++p) {
			bool dirty = next.off[p] == next.off[p + 1] || rng.chance(0.2);
			for (auto t = next.off[p]; t < next.off[p + 1]; ++t) {
				const auto& m = next.g[t];
				dirty |= m.leaf ? (m.value() < -32000 || m.value() > 32000) : m.data <= p;
			}
			if (dirty) prev.g.push_back(leaf(int16_t(rng.uni(-2, 2))));
			else prev.g.insert(prev.g.end(), next.g.begin() + next.off[p], next.g.begin() + next.off[p + 1]);
			prev.off.push_back(prev.g.size());
			old.push_back(dirty ? NONE : p);
		}
		if (!check(prev, next, old, k)) return 1;
	}
	std::printf("[incremental] %lld pairs (partial %lld, rejected %lld) -> all identical\n", cases + 2, partial, rejected);
	return 0;
}

} // namespace

int main(int argc, char** argv) {
	const long long cases = argc > 1 ? std::atoll(argv[1]) : 200000;
	const unsigned long long seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
	const int max_positions = argc > 3 ? std::atoi(argv[3]) : 40;
	const std::string shape = argc > 4 ? argv[4] : "random";
	Rng rng{std::mt19937_64(seed)};
	if (shape == "incremental") return incremental_diff(rng, cases, max_positions);
	if (shape != "random" && shape != "edge" && shape != "chain") { std::printf("unknown shape %s\n", shape.c_str()); return 2; }
	struct Variant { const char* name; std::function<void(const petad::PetaGraph&, petad::SolveOutput&)> f; };
	std::vector<Variant> variants = {
		{"safe", [](const petad::PetaGraph& g, petad::SolveOutput& o) { petad::solve_safe<YaneuraOu::Book::PetaRetrograde::Solver>(g, o); }},
#ifdef PETAD_FAST_ENABLED
		{"fast", [](const petad::PetaGraph& g, petad::SolveOutput& o) { petad_fast::solve(g, o); }},
#endif
	};
	long long ok = 0, failed_same = 0, with_core = 0, with_restricted = 0, with_mate = 0, with_fallback = 0, with_deep = 0;
	std::vector<long long> error_kinds(9, 0);
	for (long long k = 0; k < cases; ++k) {
		Case c = shape == "chain" ? make_chain(rng) : make_random(rng, max_positions, shape == "edge");
		petad::PetaGraph graph(c.data());
		Result ref = run([](const petad::PetaGraph& g, petad::SolveOutput& o) { petad::solve_reference<YaneuraOu::Book::PetaRetrograde::Solver>(g, o); }, graph);
		for (auto& v : variants) {
			Result r = run(v.f, graph);
			std::string why = differs(ref, r);
			if (!why.empty()) {
				std::string path = "solver_diff_fail_" + std::string(v.name) + "_" + shape + "_" + std::to_string(seed) + "_" + std::to_string(k) + ".txt";
				dump(c, path, std::string(v.name) + ": " + why);
				std::printf("MISMATCH %s case %lld (seed %llu, shape %s): %s -> %s\n", v.name, k, seed, shape.c_str(), why.c_str(), path.c_str());
				return 1;
			}
		}
		if (ref.error.empty()) {
			++ok;
			with_core += ref.out.core_states[0] > 0;
			with_restricted += ref.out.restricted_positions > 0;
			for (auto v : ref.out.vd_value) if (v == 32000 || v == -32000) { ++with_mate; break; }
			for (auto d : ref.out.vd_depth) if (d >= 9000 && d < 9999) { ++with_deep; break; } // 循環の 9999 ではなく、長い有限の depth
			with_fallback += signed_depth_fallback(graph);
		} else {
			++failed_same;
			const char* kinds[] = {"without moves", "outside", "Mutual", "Conflicting", "interrupt", "canonical", "signed-depth", "alternatives"};
			bool known = false;
			for (int i = 0; i < 8; ++i) if (ref.error.find(kinds[i]) != std::string::npos) { ++error_kinds[i]; known = true; break; }
			if (!known) ++error_kinds[8];
		}
	}
	std::printf("[%s] cases %lld: solved %lld, failed identically %lld (no moves %lld, leaf outside %lld, mutual check %lld, conflicting %lld, interrupt %lld, canonical %lld, signed-depth %lld, alternatives %lld, other %lld); variants:",
		shape.c_str(), cases, ok, failed_same, error_kinds[0], error_kinds[1], error_kinds[2], error_kinds[3], error_kinds[4], error_kinds[5], error_kinds[6], error_kinds[7], error_kinds[8]);
	for (auto& v : variants) std::printf(" %s", v.name);
	std::printf(" -> all identical\n  solved cases with check core %lld, restricted ties %lld, mate values %lld, signed-depth fallback %lld, finite depth 9000-9998 %lld\n",
		with_core, with_restricted, with_mate, with_fallback, with_deep);
	return 0;
}
