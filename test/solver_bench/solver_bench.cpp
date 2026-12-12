// 本番に近い形の大きな合成グラフで、solve の方式ごとの時間を測る。結果の一致も確かめる。
//
//   solver_bench <positions> [key=value ...] <mode...>     mode は ref / safe / fast
//
//   check=0.03  王手局面の割合
//   back=0.002  内部手のうち、近くの手前の局面へ戻る（千日手の循環を作る）割合
//   tie=0       0 より大きければ、leaf の評価値をこの幅に丸める（同点を増やす）
//   seed=12345
//
// 形の目安（本番 2026-12）: 局面あたり約7.6手、うち内部手約1.9。王手局面は少数、千日手の循環も少数。
// 合成なので、絶対値ではなく方式どうしの比を見る。
// 終わりに、グラフを作った後の確保量と、ピークの確保量を出す（Windows は commit、Linux は常駐量 VmRSS / VmHWM）。
// 1方式ずつ別に走らせれば、方式ごとの増分が分かる。
#include "peta_shock_solver.h"
#include "solve_pipeline.h"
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
#include <cstring>
#include <random>
#include <string>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
static void commit_mb(double& now, double& peak) {
	PROCESS_MEMORY_COUNTERS c{};
	GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof(c));
	now = c.PagefileUsage / 1048576.0; peak = c.PeakPagefileUsage / 1048576.0;
}
#elif defined(__linux__)
#include <fstream>
static void commit_mb(double& now, double& peak) {
	now = peak = 0;
	std::ifstream status("/proc/self/status");
	std::string key;
	double kb;
	while (status >> key) {
		if (key == "VmRSS:" && status >> kb) now = kb / 1024.0;
		else if (key == "VmHWM:" && status >> kb) peak = kb / 1024.0;
		else status.ignore(4096, '\n');
	}
}
#else
static void commit_mb(double& now, double& peak) { now = peak = 0; }
#endif

using petad::GMove;

int main(int argc, char** argv) {
	if (argc < 3) { std::printf("usage: solver_bench <positions> [check=P back=P tie=W seed=S] <ref|safe|fast>...\n"); return 2; }
	const uint64_t n = std::strtoull(argv[1], nullptr, 10);
	double p_check = 0.03, p_back = 0.002, tie = 0;
	unsigned long long seed = 12345;
	std::vector<std::string> modes;
	for (int a = 2; a < argc; ++a) {
		std::string s = argv[a];
		auto eq = s.find('=');
		if (eq == std::string::npos) { modes.push_back(s); continue; }
		std::string k = s.substr(0, eq); double v = std::atof(s.c_str() + eq + 1);
		if (k == "check") p_check = v; else if (k == "back") p_back = v; else if (k == "tie") tie = v;
		else if (k == "seed") seed = std::strtoull(s.c_str() + eq + 1, nullptr, 10);
		else { std::printf("unknown option %s\n", s.c_str()); return 2; }
	}
	std::mt19937_64 rng(seed);
	auto uni = [&](uint64_t lo, uint64_t hi) { return std::uniform_int_distribution<uint64_t>(lo, hi)(rng); };
	auto chance = [&](double p) { return std::uniform_real_distribution<double>(0, 1)(rng) < p; };
	std::normal_distribution<double> eval(0, 400);
	std::vector<uint64_t> off(n + 1, 0);
	std::vector<GMove> g;
	std::vector<uint8_t> checked(n);
	g.reserve(size_t(n * 7.7));
	for (uint64_t p = 0; p < n; ++p) {
		checked[p] = chance(p_check);
		// 内部手: 平均1.9。多くは番号の大きい局面（先の手）へ、少数は近くの局面へ戻る（合流・千日手）。
		int internal = int(uni(0, 3)) + (chance(0.4) ? 1 : 0) - (chance(0.5) ? 1 : 0);
		if (internal < 0) internal = 0;
		if (p + 1 >= n) internal = 0;
		uint16_t move = 1;
		for (int k = 0; k < internal; ++k) {
			uint64_t child;
			if (chance(p_back)) {
				// 戻る手は王手でない局面へだけ張る（双方連続王手の循環を作らない。本番でも出ていない）。
				child = p > 64 ? uni(p - 64, p) : uni(0, p);
				while (checked[child] && child > 0) --child;
				if (checked[child]) child = p + 1;
			} else child = uni(p + 1, std::min(n - 1, p + 1 + (chance(0.9) ? 200 : n)));
			g.push_back(GMove::internal(move++, uint32_t(child)));
		}
		int leaves = int(uni(3, 8));
		if (internal == 0 && leaves == 0) leaves = 1;
		for (int k = 0; k < leaves; ++k) {
			double e = eval(rng);
			if (tie > 0) e = std::round(e / tie) * tie;
			int v = chance(0.01) ? (chance(0.5) ? 32000 : -32000) : int(e);
			v = std::max(-32000, std::min(32000, v));
			g.push_back(GMove::leaf_move(move++, int16_t(v)));
		}
		off[p + 1] = g.size();
	}
	std::printf("positions %llu, moves %llu (%.2f/position), check %.3f back %.4f tie %.0f\n", (unsigned long long)n,
		(unsigned long long)g.size(), double(g.size()) / n, p_check, p_back, tie);
	petad::GraphData data{n, off.data(), g.data(), checked.data()};
	double t = petad::now_seconds();
	petad::PetaGraph graph(data);
	double base_now, base_peak;
	commit_mb(base_now, base_peak);
	std::printf("graph %.2fs, commit after graph %.0fMB\n", petad::now_seconds() - t, base_now);
	petad::SolveOutput first;
	std::string first_name;
	for (auto& mode : modes) {
		petad::SolveOutput out;
		double t0 = petad::now_seconds();
		try {
			if (mode == "ref") petad::solve_reference<YaneuraOu::Book::PetaRetrograde::Solver>(graph, out);
			else if (mode == "safe") petad::solve_safe<YaneuraOu::Book::PetaRetrograde::Solver>(graph, out);
#ifdef PETAD_FAST_ENABLED
			else if (mode == "fast") petad_fast::solve(graph, out);
#endif
			else { std::printf("unknown mode %s\n", mode.c_str()); return 2; }
		} catch (const std::exception& e) { std::printf("%s: error %s\n", mode.c_str(), e.what()); return 1; }
		double total = petad::now_seconds() - t0;
		std::printf("%-5s total %.2fs  values %.2f policy %.2f ties %.2f  restricted %llu core %llu/%llu |",
			mode.c_str(), total, out.values_s, out.policy_s, out.ties_s, (unsigned long long)out.restricted_positions,
			(unsigned long long)out.core_states[0], (unsigned long long)out.core_states[1]);
		for (auto& x : out.timings) std::printf(" %s %.2f", x.first.c_str(), x.second);
		std::printf("\n");
		if (first_name.empty()) { first = std::move(out); first_name = mode; }
		else {
			std::string diff = petad::compare_outputs(first, out);
			std::printf("  %s vs %s: %s\n", mode.c_str(), first_name.c_str(), diff.empty() ? "identical" : diff.c_str());
			if (!diff.empty()) return 1;
		}
	}
	double now, peak;
	commit_mb(now, peak);
	std::printf("peak commit %.0fMB (solve added up to %.0fMB over the graph)\n", peak, peak - base_now);
	return 0;
}
