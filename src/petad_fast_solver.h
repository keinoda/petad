// src/petad_fast_solver.h
// solve_pipeline.h の solve_reference と同じ結果（成否・エラー文・出力4配列）を返す高速版。
// solve_pipeline.h を先に include すること。upstream の solver ヘッダーには依存しない。
// 前提: Graph は petad::PetaGraph（メンバー s と parent_positions を使う）。局面数 < 2^31、1局面の手数 < 2^31-1。
// -DPETAD_FAST_PARANOID を付けると、証明で省いた検査（solve 内の正値循環、ties の2回目）も実行する。
#pragma once

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace petad_fast {
namespace detail {

using petad::GMove;
using petad::Index;
using petad::NONE;

constexpr int MATE = 32000;
constexpr int NO_LEAF = -32768;             // leaf を持たない局面の印（leaf 値は ±32000 以内を検査済み）
constexpr Index HIGH_BIT = 0x80000000u;     // イベント列の「相手番側」印、および距離未確定の印
constexpr Index LEAF_FIRST = 0xfffffffeu;   // 「値と同点の最初の leaf」を後で解決する印

// vector による FIFO。消費済みの前半が大きくなったら詰める。
struct Fifo {
	std::vector<Index> buf;
	size_t head = 0;
	bool empty() const { return head == buf.size(); }
	void push(Index v) { buf.push_back(v); }
	Index pop() {
		const Index v = buf[head++];
		if (head == buf.size()) { buf.clear(); head = 0; }
		else if (head >= (size_t(1) << 20) && head * 2 >= buf.size()) {
			buf.erase(buf.begin(), buf.begin() + std::ptrdiff_t(head));
			head = 0;
		}
		return v;
	}
};

// 局所グラフ（頂点 0..nv-1）で、循環を持つ強連結成分に属する頂点に 1 を立てる。再帰なしの Tarjan。
// next(u, cursor) は u の次の隣接頂点を返し cursor を進める。尽きたら NONE。
template<class Next>
std::vector<uint8_t> cyclic_flags(Index nv, Next next) {
	std::vector<uint8_t> cyc(nv, 0);
	std::vector<Index> idx(nv, 0), low(nv, 0), stack;
	std::vector<std::pair<Index, Index>> dfs;
	Index counter = 0;
	for (Index root = 0; root < nv; ++root) {
		if (idx[root]) continue;
		idx[root] = low[root] = ++counter;
		stack.push_back(root);
		dfs.emplace_back(root, Index(0));
		while (!dfs.empty()) {
			const Index u = dfs.back().first;
			Index cursor = dfs.back().second;
			bool descended = false;
			for (;;) {
				const Index w = next(u, cursor);
				if (w == NONE) break;
				if (w == u) { cyc[u] = 1; continue; } // 自己ループ
				const Index iw = idx[w];
				if (iw == 0) {
					dfs.back().second = cursor;
					idx[w] = low[w] = ++counter;
					stack.push_back(w);
					dfs.emplace_back(w, Index(0));
					descended = true;
					break;
				}
				if (iw < low[u]) low[u] = iw; // 完了済みは NONE(最大値) なので効かない
			}
			if (descended) continue;
			dfs.pop_back();
			if (!dfs.empty()) { const Index parent = dfs.back().first; if (low[u] < low[parent]) low[parent] = low[u]; }
			if (low[u] != idx[u]) continue;
			if (stack.back() == u) { stack.pop_back(); idx[u] = NONE; continue; }
			for (;;) {
				const Index x = stack.back(); stack.pop_back();
				idx[x] = NONE; cyc[x] = 1;
				if (x == u) break;
			}
		}
	}
	return cyc;
}

template<class Graph>
class Engine {
	const Graph& graph;
	const uint64_t* const g_off;
	const GMove* const g;
	const uint8_t* const chk;
	const Index npos;

	std::vector<int16_t> val;         // 局面ごとの手番側の値（values[2p]==values[2p+1]）
	std::vector<Index> policy;        // 局面ごとの選択手（policy[2p]==policy[2p+1]）
	std::vector<uint64_t> vp;         // 手ごとに1ビット: edge_value == values（値を保つ手）
	std::vector<Index> cores[2];      // upstream の cores[p]（状態番号、昇順）
	std::vector<int32_t> local_index; // 状態 → 局所番号。cores が空なら確保しない
	uint64_t propagation_edges = 0, local_calls = 0, local_edges = 0;

	[[noreturn]] static void fail(const char* prefix, const char* message) {
		throw std::runtime_error(std::string(prefix) + message);
	}
	bool vp_bit(uint64_t x) const { return ((vp[size_t(x >> 6)] >> (x & 63)) & 1u) != 0; }
	Index degree(Index p) const { return Index(g_off[p + 1] - g_off[p]); }
	int edge_value(const GMove& m) const { return m.leaf ? int(m.value()) : -int(val[m.data]); }

	// 相互王手の検査と cores の計算。被王手局面とその子だけを見る。
	void build_cores(const std::vector<Index>& checked_list) {
		if (checked_list.empty()) return;
		const Index ca = Index(checked_list.size());
		std::vector<Index> ida(npos, NONE);
		for (Index i = 0; i < ca; ++i) ida[checked_list[i]] = i;
		{
			// 被王手局面どうしの辺に閉路があれば、双方が王手を続ける循環がある。
			const std::vector<uint8_t> flags = cyclic_flags(ca, [&](Index i, Index& cur) -> Index {
				const Index q = checked_list[i];
				const uint64_t base = g_off[q];
				const Index dg = Index(g_off[q + 1] - base);
				while (cur < dg) {
					const GMove& m = g[base + cur++];
					if (!m.leaf && ida[m.data] != NONE) return ida[m.data];
				}
				return NONE;
			});
			for (uint8_t f : flags)
				if (f) fail("peta_shock: ", "Mutual continuous-check cycle is not supported; no book written");
		}
		// cores[0]: A = 被王手局面 q の奇数状態 2q+1、B = その子局面 r の偶数状態 2r。
		// 辺は A→B（全内部手）と B→A（子が被王手の内部手）。循環頂点はこの中にしかない。
		std::vector<Index> idb(npos, NONE), blist;
		for (Index i = 0; i < ca; ++i) {
			const Index q = checked_list[i];
			for (uint64_t x = g_off[q]; x < g_off[q + 1]; ++x) {
				const GMove& m = g[x];
				if (m.leaf || idb[m.data] != NONE) continue;
				idb[m.data] = Index(blist.size());
				blist.push_back(Index(m.data));
			}
		}
		const Index cb = Index(blist.size());
		const std::vector<uint8_t> flags = cyclic_flags(ca + cb, [&](Index u, Index& cur) -> Index {
			if (u < ca) {
				const Index q = checked_list[u];
				const uint64_t base = g_off[q];
				const Index dg = Index(g_off[q + 1] - base);
				while (cur < dg) {
					const GMove& m = g[base + cur++];
					if (!m.leaf) return ca + idb[m.data];
				}
				return NONE;
			}
			const Index r = blist[u - ca];
			const uint64_t base = g_off[r];
			const Index dg = Index(g_off[r + 1] - base);
			while (cur < dg) {
				const GMove& m = g[base + cur++];
				if (!m.leaf && ida[m.data] != NONE) return ida[m.data];
			}
			return NONE;
		});
		for (Index i = 0; i < ca; ++i) if (flags[i]) cores[0].push_back(checked_list[i] * 2 + 1);
		for (Index b = 0; b < cb; ++b) if (flags[ca + b]) cores[0].push_back(blist[b] * 2);
		std::sort(cores[0].begin(), cores[0].end());
		cores[1] = cores[0];
		for (Index& v : cores[1]) v ^= 1;
		std::sort(cores[1].begin(), cores[1].end());
	}

	// upstream の positive(0)。leaf は局面ごとに1イベントへ畳んである（admit の順序は同じ）。
	// value は状態ごと、choice は偶数状態（player 0 の手番）ごと、left は奇数状態ごと。
	void positive0(std::vector<int16_t>& value, std::vector<Index>& choice, std::vector<Index>& left,
	               const std::vector<Index>& order, const std::vector<uint64_t>& first,
	               const std::vector<uint64_t>& level_count, const std::vector<uint8_t>& has_leaf) {
		const std::vector<Index>& core = cores[1];
		const Index cm = Index(core.size());
		for (Index i = 0; i < cm; ++i) local_index[core[i]] = int32_t(i);
		std::vector<uint8_t> alive(cm, 0), bad(cm, 0);
		std::vector<Index> count(cm, 0), work;
		std::vector<std::vector<Index>> incoming(cm);
		std::vector<std::pair<Index, Index>> added;
		Fifo queue;
		int level = MATE;

		auto good = [&](Index v, const GMove& m) -> bool {
			if (m.leaf) { const int s = m.value(); return ((v & 1) ? -s : s) >= level; }
			return value[size_t(m.data) * 2 + (1 - (v & 1))] != 0;
		};
		auto inner = [&](Index v, const GMove& m) -> int32_t { // 生きている core 内の子の局所番号。なければ -1
			if (m.leaf) return -1;
			if ((v & 1) && !chk[m.data]) return -1;
			const int32_t k = local_index[size_t(m.data) * 2 + (1 - (v & 1))];
			return (k >= 0 && alive[size_t(k)]) ? k : -1;
		};
		auto safety = [&]() { // upstream の safety(0, level, value)。結果は added
			added.clear();
			bool any = false;
			for (Index i = 0; i < cm; ++i) {
				alive[i] = value[core[i]] == 0;
				bad[i] = 0; count[i] = 0; incoming[i].clear();
				any = any || alive[i] != 0;
			}
			if (!any) return;
			work.clear();
			for (Index i = 0; i < cm; ++i) {
				if (!alive[i]) continue;
				const Index v = core[i];
				const uint64_t base = g_off[v >> 1];
				const Index dg = degree(v >> 1);
				for (Index j = 0; j < dg; ++j) {
					++local_edges;
					const GMove& m = g[base + j];
					if (good(v, m)) { ++count[i]; continue; }
					const int32_t k = inner(v, m);
					if (k >= 0) { ++count[i]; incoming[size_t(k)].push_back(i); }
					else if (v & 1) bad[i] = 1;
				}
				if ((!(v & 1) && !count[i]) || bad[i]) work.push_back(i);
			}
			for (size_t h = 0; h < work.size(); ++h) {
				const Index i = work[h];
				if (!alive[i]) continue;
				alive[i] = 0;
				for (Index parent : incoming[i]) {
					if (!alive[parent]) continue;
					--count[parent];
					if ((core[parent] & 1) || !count[parent]) work.push_back(parent);
				}
			}
			for (Index i = 0; i < cm; ++i) {
				if (!alive[i]) continue;
				const Index v = core[i];
				Index c = NONE;
				if (!(v & 1)) {
					const uint64_t base = g_off[v >> 1];
					const Index dg = degree(v >> 1);
					for (Index j = 0; j < dg; ++j) if (good(v, g[base + j])) { c = j; break; }
					if (c == NONE)
						for (Index j = 0; j < dg; ++j) if (inner(v, g[base + j]) >= 0) { c = j; break; }
				}
				added.emplace_back(v, c);
			}
		};

		for (level = MATE; level > 0; --level) {
			if (level != MATE && !has_leaf[size_t(level)]) continue;
			// leaf 段。局面の昇順で、1局面につき高々1件の admit。
			const uint64_t lo = first[size_t(level)], hi = lo + level_count[size_t(level)];
			for (uint64_t i = lo; i < hi; ++i) {
				const Index x = order[size_t(i)];
				const size_t p = x & ~HIGH_BIT;
				if (x & HIGH_BIT) { // 最大 leaf が負: 奇数状態の leaf が全部 hit し終わる時点
					if (value[2 * p + 1] == 0 && --left[p] == 0) { value[2 * p + 1] = int16_t(level); queue.push(Index(2 * p + 1)); }
				} else if (value[2 * p] == 0) { // 最大 leaf が正: 偶数状態を最初の同点 leaf で確定
					value[2 * p] = int16_t(level); choice[p] = LEAF_FIRST; queue.push(Index(2 * p));
				}
			}
			for (;;) {
				while (!queue.empty()) {
					const Index w = queue.pop();
					if (w & 1) { // 親は偶数状態（player 0 の手番）: 最初の hit で確定
						graph.parent_positions(w >> 1, [&](Index q, Index j) {
							++propagation_edges;
							const size_t s = size_t(q) * 2;
							if (value[s] == 0) { value[s] = int16_t(level); choice[q] = j; queue.push(Index(s)); }
						});
					} else { // 親は奇数状態（相手の手番）: 全手が hit したら確定
						graph.parent_positions(w >> 1, [&](Index q, Index) {
							++propagation_edges;
							const size_t s = size_t(q) * 2 + 1;
							if (value[s] == 0 && --left[q] == 0) { value[s] = int16_t(level); queue.push(Index(s)); }
						});
					}
				}
				++local_calls;
				safety();
				if (added.empty()) break;
				for (const auto& e : added) {
					if (value[e.first]) continue;
					value[e.first] = int16_t(level);
					if (!(e.first & 1)) choice[e.first >> 1] = e.second;
					queue.push(e.first);
				}
			}
		}
		for (Index v : core) local_index[v] = -1;
	}

	// upstream の avoid_checks(0)。avoid_checks(1) はこの φ 像なので、局面単位の policy への書き込みは1回で足りる。
	bool avoid_checks0() {
		std::vector<Index> active;
		for (Index v : cores[0]) {
			const int own = (v & 1) ? -int(val[v >> 1]) : int(val[v >> 1]);
			if (own > -MATE && own <= 0) { local_index[v] = int32_t(active.size()); active.push_back(v); }
		}
		const Index am = Index(active.size());
		std::vector<Index> left(am, 0), choice(am, NONE), queue;
		std::vector<uint8_t> reached(am, 0);
		std::vector<std::vector<std::pair<Index, Index>>> pred(am);
		auto hit = [&](Index i, Index j) {
			if (reached[i]) return;
			if (!(active[i] & 1) || --left[i] == 0) { reached[i] = 1; choice[i] = j; queue.push_back(i); }
		};
		for (Index i = 0; i < am; ++i) {
			const Index v = active[i], p = v >> 1;
			if (v & 1) { left[i] = degree(p); continue; }
			for (uint64_t x = g_off[p]; x < g_off[p + 1]; ++x)
				if (edge_value(g[x]) == int(val[p])) ++left[i];
		}
		for (Index i = 0; i < am; ++i) {
			const Index v = active[i], p = v >> 1;
			const uint64_t base = g_off[p];
			const Index dg = degree(p);
			for (Index j = 0; j < dg; ++j) {
				const GMove& m = g[base + j];
				if (!(v & 1) && edge_value(m) != int(val[p])) continue;
				int32_t k = -1;
				if (!m.leaf) k = local_index[size_t(m.data) * 2 + (1 - (v & 1))];
				if (m.leaf || k < 0 || (!(v & 1) && !chk[m.data])) hit(i, j);
				else pred[size_t(k)].emplace_back(i, j);
			}
		}
		for (size_t h = 0; h < queue.size(); ++h) {
			const Index i = queue[h];
			for (const auto& e : pred[i]) hit(e.first, e.second);
		}
		bool ok = true;
		for (Index i = 0; i < am; ++i) {
			const Index v = active[i];
			if (!reached[i]) ok = false;
			else if (!(v & 1)) policy[v >> 1] = choice[i];
			local_index[v] = -1;
		}
		return ok;
	}

	// upstream の checking_cycles(0, allow)。permits(局面, 手番号) は偶数状態（player 0 の手番）にだけ適用される。
	// 返すのは循環に属する状態（cores[0] の部分集合）。player 1 側はこの φ 像。
	template<class Permits>
	std::vector<Index> checking_cycles0(Permits permits) {
		const std::vector<Index>& core = cores[0];
		std::vector<Index> result;
		if (core.empty()) return result;
		for (Index i = 0; i < core.size(); ++i) local_index[core[i]] = int32_t(i);
		const std::vector<uint8_t> flags = cyclic_flags(Index(core.size()), [&](Index i, Index& cur) -> Index {
			const Index v = core[i], p = v >> 1;
			const int own_v = (v & 1) ? -int(val[p]) : int(val[p]);
			if (own_v <= -MATE) return NONE;
			const uint64_t base = g_off[p];
			const Index dg = Index(g_off[p + 1] - base);
			while (cur < dg) {
				const Index j = cur++;
				const GMove& m = g[base + j];
				if (m.leaf) continue;
				const int32_t k = local_index[size_t(m.data) * 2 + (1 - (v & 1))];
				if (k < 0) continue;
				const int own_w = (v & 1) ? int(val[m.data]) : -int(val[m.data]); // 子の owner は v の逆
				if (own_w <= -MATE) continue;
				if (!(v & 1) && (!chk[m.data] || !permits(p, j))) continue;
				return Index(k);
			}
			return NONE;
		});
		for (Index v : core) local_index[v] = -1;
		for (Index i = 0; i < core.size(); ++i) if (flags[i]) result.push_back(core[i]);
		return result;
	}

	// 正値循環の検査（certify_with の後半）を局面単位で行う。
	// 頂点は val != 0 の局面。辺は値を保つ内部手で、勝ち側（val > 0）は permits が許す手だけ。
	// 2局面以上の成分の中に「負け側から、被王手でない子への手」があれば違反。
	// roots != nullptr なら、そこから到達できる範囲だけ調べる（全循環が roots のどれかを通ると証明できる場合）。
	// restrict != nullptr なら違反成分の勝ち側局面に 1 を立てて続行し、nullptr なら最初の違反で true を返す。
	template<class Permits>
	bool region_cycles(Permits permits, const std::vector<Index>* roots, std::vector<uint8_t>* restrict) const {
		if (roots && roots->empty()) return false;
		std::vector<Index> idx(npos, 0), low(npos, 0), stack, members;
		std::vector<std::pair<Index, Index>> dfs;
		Index counter = 0, comp = 0;
		bool violation = false;
		const size_t root_count = roots ? roots->size() : size_t(npos);
		for (size_t r = 0; r < root_count; ++r) {
			const Index root = roots ? (*roots)[r] : Index(r);
			if (val[root] == 0 || idx[root] != 0) continue;
			idx[root] = low[root] = ++counter;
			stack.push_back(root);
			dfs.emplace_back(root, Index(0));
			while (!dfs.empty()) {
				const Index k = dfs.back().first;
				Index j = dfs.back().second;
				const uint64_t base = g_off[k];
				const Index dg = Index(g_off[k + 1] - base);
				const bool winner = val[k] > 0;
				bool descended = false;
				while (j < dg) {
					const Index jj = j++;
					const GMove& m = g[base + jj];
					if (m.leaf || !vp_bit(base + jj)) continue;
					if (winner && !permits(k, jj)) continue;
					const Index c = Index(m.data);
					const Index ic = idx[c];
					if (ic == 0) {
						dfs.back().second = j;
						idx[c] = low[c] = ++counter;
						stack.push_back(c);
						dfs.emplace_back(c, Index(0));
						descended = true;
						break;
					}
					if (ic < low[k]) low[k] = ic;
				}
				if (descended) continue;
				dfs.pop_back();
				if (!dfs.empty()) { const Index parent = dfs.back().first; if (low[k] < low[parent]) low[parent] = low[k]; }
				if (low[k] != idx[k]) continue;
				if (stack.back() == k) { stack.pop_back(); idx[k] = NONE; low[k] = 0; continue; } // 単独成分（自己ループは無い）
				++comp;
				members.clear();
				for (;;) {
					const Index x = stack.back(); stack.pop_back();
					idx[x] = NONE; low[x] = comp; // 完了後の low は成分番号
					members.push_back(x);
					if (x == k) break;
				}
				bool bad = false;
				for (size_t i = 0; i < members.size() && !bad; ++i) {
					const Index x = members[i];
					if (val[x] > 0) continue;
					for (uint64_t e = g_off[x]; e < g_off[x + 1]; ++e) {
						const GMove& m = g[e];
						if (m.leaf) continue;
						const Index c = Index(m.data);
						if (idx[c] == NONE && low[c] == comp && !chk[c]) { bad = true; break; }
					}
				}
				if (!bad) continue;
				if (!restrict) return true;
				violation = true;
				for (Index x : members) if (val[x] > 0) (*restrict)[x] = 1;
			}
		}
		return violation;
	}

public:
	explicit Engine(const Graph& gr)
		: graph(gr), g_off(gr.s.g_off), g(gr.s.g), chk(gr.s.checked), npos(Index(gr.s.n)) {}

	void run(petad::SolveOutput& out) {
		out = petad::SolveOutput();
		const double t0 = petad::now_seconds();
		double t = t0;
		auto mark = [&](const char* name) { const double now = petad::now_seconds(); out.timings.emplace_back(name, now - t); t = now; };

		// ---- solve(): 入力検査、leaf の集計、相互王手、cores ----
		std::vector<int16_t> lead(npos);                         // 局面ごとの leaf 最大値（なければ NO_LEAF）
		std::vector<Index> left(npos);                           // 奇数状態の未 hit 数 = 内部手数 + (leaf があれば1)
		std::vector<uint64_t> level_count(size_t(MATE) + 2, 0);  // level ごとのイベント数
		std::vector<uint8_t> has_leaf(size_t(MATE) + 1, 0);      // その絶対値の leaf が1つでもあるか
		{
			std::vector<Index> checked_list;
			for (Index p = 0; p < npos; ++p) {
				const uint64_t b = g_off[p], e = g_off[p + 1];
				if (b == e) fail("peta_shock: ", "Position without moves");
				int best = INT_MIN;
				Index internal = 0;
				for (uint64_t x = b; x < e; ++x) {
					const GMove& m = g[x];
					if (!m.leaf) { ++internal; continue; }
					const int s = m.value();
					if (s < -MATE || s > MATE) fail("peta_shock: ", "Leaf value outside [-32000,32000]");
					if (s > best) best = s;
					has_leaf[size_t(s < 0 ? -s : s)] = 1;
				}
				lead[p] = int16_t(best == INT_MIN ? NO_LEAF : best);
				left[p] = internal + (best == INT_MIN ? 0u : 1u);
				if (best > 0) ++level_count[size_t(best)];
				else if (best < 0 && best != INT_MIN) ++level_count[size_t(-best)];
				if (chk[p]) checked_list.push_back(p);
			}
			mark("scan");
			build_cores(checked_list);
		}
		if (!cores[0].empty()) local_index.assign(size_t(npos) * 2, -1);
		mark("cores");

		// ---- solve(): positive(0)。positive(1) はその φ 像 ----
		{
			std::vector<uint64_t> first(size_t(MATE) + 2, 0);
			uint64_t total = 0;
			for (int level = MATE; level >= 1; --level) { first[size_t(level)] = total; total += level_count[size_t(level)]; }
			std::vector<Index> order(static_cast<size_t>(total)); // level 降順・局面昇順のイベント列
			{
				std::vector<uint64_t> cursor(first);
				for (Index p = 0; p < npos; ++p) {
					const int m = lead[p];
					if (m == NO_LEAF || m == 0) continue;
					if (m > 0) order[size_t(cursor[size_t(m)]++)] = p;
					else order[size_t(cursor[size_t(-m)]++)] = p | HIGH_BIT;
				}
			}
			std::vector<int16_t>().swap(lead);
			std::vector<int16_t> value(size_t(npos) * 2, 0);
			std::vector<Index> choice(npos, NONE);
			positive0(value, choice, left, order, first, level_count, has_leaf);
			mark("positive");
			// b.value[v] == a.value[v^1] なので values[2p] == values[2p+1] == a[2p] - a[2p+1]。
			val.resize(npos);
			for (Index p = 0; p < npos; ++p) {
				const int a0 = value[size_t(p) * 2], a1 = value[size_t(p) * 2 + 1];
				if (a0 && a1) fail("peta_shock: ", "Conflicting positive guarantees");
				val[p] = int16_t(a0 - a1);
			}
			policy.swap(choice); // val > 0 の局面は choice、それ以外は NONE のまま
		}
		std::vector<Index>().swap(left);

		if (!avoid_checks0()) fail("peta_shock: ", "Cannot interrupt own checks at the computed value");

		// ---- solve(): 未設定の穴埋めと certify の先頭ループ（以後 values は不変なので、この1回だけ） ----
		vp.assign(size_t((g_off[npos] + 63) / 64), 0);
		for (Index p = 0; p < npos; ++p) {
			const uint64_t b = g_off[p], e = g_off[p + 1];
			const int v = val[p];
			Index first_vp = NONE, first_leaf = NONE;
			bool over = false;
			for (uint64_t x = b; x < e; ++x) {
				const GMove& m = g[x];
				const int ev = edge_value(m);
				if (ev == v) {
					vp[size_t(x >> 6)] |= uint64_t(1) << (x & 63);
					if (first_vp == NONE) first_vp = Index(x - b);
					if (m.leaf && first_leaf == NONE) first_leaf = Index(x - b);
				} else if (ev > v) over = true;
			}
			Index pol = policy[p];
			if (pol == LEAF_FIRST) pol = first_leaf;
			else if (pol == NONE) pol = first_vp;
			policy[p] = pol;
			if (pol >= Index(e - b) || !vp_bit(b + pol)) fail("peta_shock: ", "Selected move does not preserve the value");
			if (over) fail("peta_shock: ", "Local minimax mismatch");
		}
		auto by_policy = [&](Index p, Index j) { return policy[p] == j; };
		if (!checking_cycles0(by_policy).empty()) fail("peta_shock: ", "Policy permits own perpetual-check loss");
#ifdef PETAD_FAST_PARANOID
		// 証明では決して失敗しない検査（positive の admit 順により、正値領域の循環は相手の王手だけでできている）。
		if (region_cycles(by_policy, nullptr, nullptr)) fail("peta_shock: ", "Policy promises a positive value on a nonwinning cycle");
#endif
		mark("fill_certify");
		const double t_solve = t;
		// 「asymmetric canonical values」と canonical の certify は、policy が元から対称なので省略。

		// ---- prefer_signed_depth(true) ----
		std::vector<Index> dist(npos); // 確定前は HIGH_BIT | 残り pending
		std::vector<Index> roots;      // val != 0 かつ距離が未確定または 9999 以上の局面
		bool dist_exact = true;        // 距離確定局面の方策が全部距離に一致していて、revert も無い
		{
			Fifo queue;
			for (Index p = 0; p < npos; ++p) {
				bool leaf = false;
				Index pending = 0;
				for (uint64_t x = g_off[p]; x < g_off[p + 1]; ++x) {
					if (!vp_bit(x)) continue;
					if (g[x].leaf) leaf = true; else ++pending;
				}
				if (leaf && (val[p] >= 0 || pending == 0)) { dist[p] = 0; queue.push(p); }
				else dist[p] = HIGH_BIT | pending;
			}
			while (!queue.empty()) {
				const Index w = queue.pop();
				const Index dw = dist[w];
				const int need = -int(val[w]); // 親の値がこれなら、その辺は値を保つ
				graph.parent_positions(w, [&](Index p, Index) {
					Index x = dist[p];
					if (!(x & HIGH_BIT) || int(val[p]) != need) return;
					if (need < 0) { --x; if (x != HIGH_BIT) { dist[p] = x; return; } }
					dist[p] = dw + 1;
					queue.push(p);
				});
			}
		}
		mark("distance");
		{
			std::vector<Index> guaranteed(policy);
			for (Index p = 0; p < npos; ++p) {
				const Index D = dist[p];
				if (D & HIGH_BIT) { dist[p] = NONE; if (val[p] != 0) roots.push_back(p); continue; }
				if (D >= Index(petad::BOOK_DEPTH_MAX) && val[p] != 0) roots.push_back(p);
				const uint64_t b = g_off[p];
				auto matches = [&](Index j) -> bool {
					const uint64_t x = b + j;
					if (!vp_bit(x)) return false;
					const GMove& m = g[x];
					if (m.leaf) return D == 0;
					const Index dc = dist[m.data]; // 未確定は NONE でも HIGH_BIT|n でも最上位ビットが立つ
					return !(dc & HIGH_BIT) && dc + 1 == D;
				};
				if (matches(policy[p])) continue;
				const Index dg = degree(p);
				bool found = false;
				for (Index j = 0; j < dg; ++j) if (matches(j)) { policy[p] = j; found = true; break; }
				if (!found) dist_exact = false; // 起きないはずだが、起きたら根の限定をやめる
			}
			// certify()。先頭ループは通ることが分かっているので、循環の検査だけ行う。
			const bool ok = checking_cycles0(by_policy).empty()
				&& !region_cycles(by_policy, dist_exact ? &roots : nullptr, nullptr);
			if (!ok) {
				dist_exact = false;
				std::vector<uint8_t> restricted(npos, 0);
				auto either = [&](Index p, Index j) { return j == policy[p] || j == guaranteed[p]; };
				for (Index v : checking_cycles0(either)) if (!(v & 1)) restricted[v >> 1] = 1;
				region_cycles(either, nullptr, &restricted);
				for (Index p = 0; p < npos; ++p) if (restricted[p]) policy[p] = guaranteed[p];
				if (!checking_cycles0(by_policy).empty())
					fail("peta_shock signed-depth policy: ", "Policy permits own perpetual-check loss");
				if (region_cycles(by_policy, nullptr, nullptr))
					fail("peta_shock signed-depth policy: ", "Policy promises a positive value on a nonwinning cycle");
			}
		}
		mark("signed_depth");
		const double t_depth = t;

		// ---- depth walk ----
		const int DMAX = int(petad::BOOK_DEPTH_MAX);
		std::vector<uint16_t> depth(npos, petad::BOOK_DEPTH_MAX);
		std::vector<uint8_t> state(npos, 0);
		if (dist_exact) // 距離確定局面は方策を辿ると距離が1ずつ減って leaf に着く
			for (Index p = 0; p < npos; ++p)
				if (dist[p] != NONE) { depth[p] = uint16_t((std::min)(dist[p], Index(petad::BOOK_DEPTH_MAX))); state[p] = 2; }
		std::vector<Index>().swap(dist);
		{
			std::vector<Index> path;
			for (Index root = 0; root < npos; ++root) {
				if (state[root]) continue;
				Index v = root;
				path.clear();
				while (!state[v]) {
					state[v] = 1;
					path.push_back(v);
					const GMove& m = g[g_off[v] + policy[v]];
					if (m.leaf) break;
					v = Index(m.data);
				}
				while (!path.empty()) {
					v = path.back(); path.pop_back();
					const GMove& m = g[g_off[v] + policy[v]];
					depth[v] = m.leaf ? uint16_t(0) : uint16_t((std::min)(int(depth[m.data]) + 1, DMAX));
					state[v] = 2;
				}
			}
		}
		std::vector<uint8_t>().swap(state);
		mark("depth_walk");

		// ---- ties: restrict 付きの certify_with を1回。2回目は必ず通るので省略 ----
		auto tie = [&](Index p, Index j) -> bool { // keep が全部 1 のときの permits_tie
			const uint64_t x = g_off[p] + j;
			if (!vp_bit(x)) return false;
			const GMove& m = g[x];
			const int d = m.leaf ? 0 : (std::min)(int(depth[m.data]) + 1, DMAX);
			return d == int(depth[p]);
		};
		std::vector<uint8_t> restricted(npos, 0);
		for (Index v : checking_cycles0(tie)) if (!(v & 1)) restricted[v >> 1] = 1;
		region_cycles(tie, dist_exact ? &roots : nullptr, &restricted);
#ifdef PETAD_FAST_PARANOID
		{
			auto tie_kept = [&](Index p, Index j) { return restricted[p] ? policy[p] == j : tie(p, j); };
			if (!checking_cycles0(tie_kept).empty()) fail("peta_shock alternatives: ", "Policy permits own perpetual-check loss");
			if (region_cycles(tie_kept, nullptr, nullptr)) fail("peta_shock alternatives: ", "Policy promises a positive value on a nonwinning cycle");
		}
#endif
		mark("ties");

		// ---- 出力 ----
		out.keep_ties.resize(npos);
		out.vd_value.resize(npos);
		out.vd_depth.resize(npos);
		for (Index p = 0; p < npos; ++p) {
			out.keep_ties[p] = restricted[p] ? uint8_t(0) : uint8_t(1);
			out.restricted_positions += restricted[p] != 0;
			out.vd_value[p] = int16_t(-int(val[p]));
			out.vd_depth[p] = uint16_t((std::min)(int(depth[p]) + 1, DMAX));
			out.finite_depth_nodes += depth[p] < petad::BOOK_DEPTH_MAX;
		}
		out.selected = std::move(policy);
		out.core_states[0] = cores[0].size();
		out.core_states[1] = cores[1].size();
		// player 1 側は player 0 側の φ 像なので、2倍して報告する。
		out.propagation_edges = propagation_edges * 2;
		out.local_calls = local_calls * 2;
		out.local_edges = local_edges * 2;
		const double t_end = petad::now_seconds();
		out.values_s = t_solve - t0;
		out.policy_s = t_depth - t_solve;
		out.ties_s = t_end - t_depth;
	}
};

} // namespace detail

template<class Graph>
void solve(const Graph& graph, petad::SolveOutput& out) {
	detail::Engine<Graph> engine(graph);
	engine.run(out);
}

} // namespace petad_fast
