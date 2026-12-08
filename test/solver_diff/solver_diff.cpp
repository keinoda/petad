// 本家 solver による solve_reference と、solve_safe・高速版の結果を、ランダムな小さいグラフで突き合わせる。
// 成否・エラー文・出力4配列（selected / keep_ties / vd_value / vd_depth）が1つでも違えば、その入力を書き出して止まる。
//
//   solver_diff [cases] [seed] [max_positions]
//
// 高速版は PETAD_FAST_SOLVER に header のパスを定義してビルドすると加わる（petad_fast::solve を呼ぶ）。
#include "peta_shock_solver.h"
#include "solve_pipeline.h"
#ifdef PETAD_FAST_SOLVER
#include PETAD_FAST_SOLVER
#endif

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <random>
#include <string>
#include <vector>

using petad::GMove;
using petad::Index;

namespace {

struct Case {
	std::vector<uint64_t> off;
	std::vector<GMove> g;
	std::vector<uint8_t> checked;
	petad::GraphData data() const { return {checked.size(), off.data(), g.data(), checked.data()}; }
};

// 王手循環・同点・詰み値・千日手・手のない局面などが十分な頻度で出るように偏らせた生成器。
Case make_case(std::mt19937_64& rng, int max_positions) {
	auto uni = [&](int lo, int hi) { return int(std::uniform_int_distribution<int>(lo, hi)(rng)); };
	auto chance = [&](double p) { return std::uniform_real_distribution<double>(0, 1)(rng) < p; };
	Case c;
	const int n = uni(1, std::max(1, chance(0.8) ? std::min(12, max_positions) : max_positions));
	const double p_check = std::vector<double>{0.0, 0.1, 0.3, 0.6, 0.9}[uni(0, 4)];
	const double p_internal = std::vector<double>{0.2, 0.5, 0.8, 1.0}[uni(0, 3)];
	const double p_back = std::vector<double>{0.0, 0.2, 0.5, 1.0}[uni(0, 3)]; // 番号の小さい局面へ戻る（循環）
	const int palette_kind = uni(0, 2);
	static const int small[] = {0, 0, 0, 1, -1, 2, -2, 5, -5};
	static const int wide[] = {0, 1, -1, 100, -100, 31999, -31999, 32000, -32000, 31998, -31998};
	auto leaf_value = [&]() -> int {
		if (palette_kind == 0) return small[uni(0, 8)];
		if (palette_kind == 1) return wide[uni(0, 10)];
		return uni(-3, 3) * (chance(0.1) ? 10667 : 1);
	};
	c.checked.resize(n);
	for (int p = 0; p < n; ++p) c.checked[p] = chance(p_check);
	c.off.assign(n + 1, 0);
	for (int p = 0; p < n; ++p) {
		int degree = chance(0.01) ? 0 : uni(1, chance(0.2) ? 8 : 4);
		for (int j = 0; j < degree; ++j) {
			uint16_t move = uint16_t(j + 1);
			if (chance(p_internal)) {
				int child;
				if (chance(0.02)) child = p;                          // 自己ループ
				else if (p + 1 < n && !chance(p_back)) child = uni(p + 1, n - 1);
				else child = uni(0, n - 1);
				c.g.push_back(GMove::internal(move, uint32_t(child)));
			} else {
				c.g.push_back(GMove::leaf_move(move, int16_t(leaf_value())));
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

} // namespace

int main(int argc, char** argv) {
	const long long cases = argc > 1 ? std::atoll(argv[1]) : 200000;
	const unsigned long long seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
	const int max_positions = argc > 3 ? std::atoi(argv[3]) : 40;
	std::mt19937_64 rng(seed);
	struct Variant { const char* name; std::function<void(const petad::PetaGraph&, petad::SolveOutput&)> f; };
	std::vector<Variant> variants = {
		{"safe", [](const petad::PetaGraph& g, petad::SolveOutput& o) { petad::solve_safe<YaneuraOu::Book::PetaRetrograde::Solver>(g, o); }},
#ifdef PETAD_FAST_SOLVER
		{"fast", [](const petad::PetaGraph& g, petad::SolveOutput& o) { petad_fast::solve(g, o); }},
#endif
	};
	long long ok = 0, failed_same = 0;
	std::vector<long long> error_kinds(8, 0);
	for (long long k = 0; k < cases; ++k) {
		Case c = make_case(rng, max_positions);
		petad::PetaGraph graph(c.data());
		Result ref = run([](const petad::PetaGraph& g, petad::SolveOutput& o) { petad::solve_reference<YaneuraOu::Book::PetaRetrograde::Solver>(g, o); }, graph);
		for (auto& v : variants) {
			Result r = run(v.f, graph);
			std::string why = differs(ref, r);
			if (!why.empty()) {
				std::string path = "solver_diff_fail_" + std::string(v.name) + "_" + std::to_string(seed) + "_" + std::to_string(k) + ".txt";
				dump(c, path, std::string(v.name) + ": " + why);
				std::printf("MISMATCH %s case %lld (seed %llu): %s -> %s\n", v.name, k, seed, why.c_str(), path.c_str());
				return 1;
			}
		}
		if (ref.error.empty()) ++ok; else ++failed_same;
		if (!ref.error.empty()) {
			const char* kinds[] = {"without moves", "Mutual", "Conflicting", "interrupt", "canonical", "signed-depth", "alternatives"};
			for (int i = 0; i < 7; ++i) if (ref.error.find(kinds[i]) != std::string::npos) { ++error_kinds[i]; break; }
		}
	}
	std::printf("cases %lld: solved %lld, failed identically %lld (no moves %lld, mutual check %lld, conflicting %lld, interrupt %lld, canonical %lld, signed-depth %lld, alternatives %lld); variants:",
		cases, ok, failed_same, error_kinds[0], error_kinds[1], error_kinds[2], error_kinds[3], error_kinds[4], error_kinds[5], error_kinds[6]);
	for (auto& v : variants) std::printf(" %s", v.name);
	std::printf(" -> all identical\n");
	return 0;
}
