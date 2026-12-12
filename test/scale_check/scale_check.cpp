// 本番規模の大きさの合成グラフで、checked 方式の「ref → 高速版を別プロセスで検査」を通しで動かし、
// 時間とメモリを測る。やねうら王なしでビルドできる（局面・合法手は使わず、グラフだけを合成する）。
//
//   scale_check <positions> [key=value ...]
//
//   seed=12345  check=0.03  back=0.002  tie=0   グラフの形（test/solver_bench と同じ作り方。局面あたり約7.6手）
//   timeout=1800     高速版の子に与える制限時間（秒）
//   limit=auto       子のメモリ上限。auto は petad と同じ「共有するグラフの3倍 + 512MB」。数値は MB、0 は上限なし
//   faults=a,b,...   正常な検査のあとに試す故障:
//                      mismatch_one / mismatch_fields  結果を1か所だけ壊す → mismatch
//                      hang                            子が止まる → hang_timeout 秒で timeout
//                      lowlimit                        メモリ上限を lowlimit_mb にして本物の高速版を動かす → 一致にはならない
//                                                      （大きなグラフ用。小さなグラフでは上限に当たらず、この項目は失敗する）
//   hang_timeout=20  lowlimit_mb=256
//   dump=PATH        グラフの書き出し（食い違いのときに petad が行うもの）の時間を測り、読み戻して指紋を確かめる。ファイルは消す
//   trust=0          1 なら Job の設定の読み戻しを省く（wine 用）
//
// 測れるもの: ref の時間、グラフの複製・子の起動から終了・突き合わせの時間、子が自分で確保した量の最大、共有メモリの量。
// 測れないもの: 本物の定跡グラフの形での時間（合成グラフは形が違う）、YBB の読み込みと局面の展開、採掘と並行したときの時間。
// 終了コード: 0 = 全部の期待どおり、1 = 期待と違う結果があった、2 = 使い方の誤り。
#include "peta_shock_solver.h"
#include "solve_pipeline.h"
#if defined(PETAD_HAVE_FAST)
#include "petad_fast_selected.h"
#elif defined(PETAD_FAST_SOLVER)
#include PETAD_FAST_SOLVER
#else
#include "petad_fast_solver.h"
#endif
#include "fast_check.h"
#include "graph_io.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace fc = petad::fastcheck;
namespace os = petad::os;
using petad::GMove;

namespace {

int g_failed = 0;
void expect(bool ok, const std::string& what) {
	std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
	if (!ok) ++g_failed;
}

double mb(uint64_t bytes) { return double(bytes) / 1048576.0; }

void print_memory(const char* when) {
	const os::MemoryInfo m = os::memory_info();
	std::printf("memory %-22s working set %.0fMB, peak working set %.0fMB, private %.0fMB\n", when, mb(m.working_set), mb(m.peak_working_set), mb(m.private_bytes));
}

void print_result(const char* name, const fc::Result& r) {
	std::printf("%-16s -> %-13s total %.2fs (copy %.2f, worker %.2f [graph %.2f solve %.2f], compare %.2f)  timeout %.0fs\n", name, fc::status_name(r.status),
		r.total_s, r.copy_s, r.worker_wall_s, r.worker_graph_s, r.worker_solve_s, r.compare_s, r.timeout_used_s);
	std::printf("%-16s    worker peak %.0fMB, shared %.0fMB, limit %.0fMB (applied %d), contained %d, started %d, exit %lld%s%s\n", "", mb(r.worker_peak_memory), mb(r.shared_bytes),
		mb(r.memory_limit), int(r.memory_limited), int(r.contained), int(r.worker_started), r.exit_code, r.detail.empty() ? "" : "  ", r.detail.c_str());
}

} // namespace

int main(int argc, char** argv) {
	std::vector<std::string> worker_args;
	if (fc::is_worker_invocation(argc, argv, worker_args))
		return fc::worker_main(worker_args, [](const petad::PetaGraph& g, petad::SolveOutput& o) { petad_fast::solve(g, o); });

	if (argc < 2) { std::printf("usage: scale_check <positions> [seed=S check=P back=P tie=W timeout=S limit=auto|MB faults=a,b hang_timeout=S lowlimit_mb=MB dump=PATH trust=0|1]\n"); return 2; }
	const uint64_t n = std::strtoull(argv[1], nullptr, 10);
	if (n < 2 || n > 0xfffffff0ull) { std::printf("positions must be between 2 and 2^32-16\n"); return 2; }
	double p_check = 0.03, p_back = 0.002, tie = 0, timeout = 1800, hang_timeout = 20;
	unsigned long long seed = 12345, lowlimit_mb = 256;
	std::string limit = "auto", dump;
	std::vector<std::string> faults;
	bool trust = false;
	for (int a = 2; a < argc; ++a) {
		const std::string s = argv[a];
		const auto eq = s.find('=');
		if (eq == std::string::npos) { std::printf("unknown option %s\n", s.c_str()); return 2; }
		const std::string k = s.substr(0, eq), v = s.substr(eq + 1);
		if (k == "check") p_check = std::atof(v.c_str()); else if (k == "back") p_back = std::atof(v.c_str()); else if (k == "tie") tie = std::atof(v.c_str());
		else if (k == "seed") seed = std::strtoull(v.c_str(), nullptr, 10);
		else if (k == "timeout") timeout = std::atof(v.c_str());
		else if (k == "hang_timeout") hang_timeout = std::atof(v.c_str());
		else if (k == "lowlimit_mb") lowlimit_mb = std::strtoull(v.c_str(), nullptr, 10);
		else if (k == "limit") limit = v;
		else if (k == "dump") dump = v;
		else if (k == "trust") trust = v == "1";
		else if (k == "faults") { size_t i = 0; while (i <= v.size()) { const size_t j = std::min(v.find(',', i), v.size()); if (j > i) faults.push_back(v.substr(i, j - i)); i = j + 1; } }
		else { std::printf("unknown option %s\n", s.c_str()); return 2; }
	}
	for (const auto& f : faults)
		if (f != "mismatch_one" && f != "mismatch_fields" && f != "hang" && f != "lowlimit") { std::printf("unknown fault %s\n", f.c_str()); return 2; }

	// ---- グラフ（test/solver_bench/solver_bench.cpp と同じ作り方）
	double t = os::monotonic_seconds();
	std::mt19937_64 rng(seed);
	auto uni = [&](uint64_t lo, uint64_t hi) { return std::uniform_int_distribution<uint64_t>(lo, hi)(rng); };
	auto chance = [&](double p) { return std::uniform_real_distribution<double>(0, 1)(rng) < p; };
	std::normal_distribution<double> eval(0, 400);
	std::vector<uint64_t> off(n + 1, 0);
	std::vector<GMove> g;
	std::vector<uint8_t> checked(n);
	g.reserve(size_t(double(n) * 7.7));
	for (uint64_t p = 0; p < n; ++p) {
		checked[p] = chance(p_check);
		int internal = int(uni(0, 3)) + (chance(0.4) ? 1 : 0) - (chance(0.5) ? 1 : 0);
		if (internal < 0) internal = 0;
		if (p + 1 >= n) internal = 0;
		uint16_t move = 1;
		for (int k = 0; k < internal; ++k) {
			uint64_t child;
			if (chance(p_back)) {
				child = p > 64 ? uni(p - 64, p) : uni(0, p);
				while (checked[child] && child > 0) --child;
				if (checked[child]) child = p + 1;
			} else child = uni(p + 1, std::min(n - 1, p + 1 + (chance(0.9) ? 200 : n)));
			g.push_back(GMove::internal(move++, uint32_t(child)));
		}
		const int leaves = int(uni(3, 8));
		for (int k = 0; k < leaves; ++k) {
			double e = eval(rng);
			if (tie > 0) e = std::round(e / tie) * tie;
			int v = chance(0.01) ? (chance(0.5) ? 32000 : -32000) : int(e);
			v = std::max(-32000, std::min(32000, v));
			g.push_back(GMove::leaf_move(move++, int16_t(v)));
		}
		off[p + 1] = g.size();
	}
	const petad::GraphData data{n, off.data(), g.data(), checked.data()};
	const uint64_t edges = g.size();
	const fc::InLayout il = fc::in_layout(n, edges);
	std::printf("positions %llu, moves %llu (%.2f/position), generated in %.1fs\n", (unsigned long long)n, (unsigned long long)edges, double(edges) / double(n), os::monotonic_seconds() - t);
	std::printf("shared graph area %.0fMB (%llu bytes%s), graph dump %.0fMB\n", mb(il.total), (unsigned long long)il.total,
		il.total > 0xffffffffull ? ", more than 2^32" : il.total > 0x7fffffffull ? ", more than 2^31" : "", mb(petad::graph_dump_bytes(data)));
	print_memory("after generating");

	// ---- ref（常駐プロセスの中で解く側）
	t = os::monotonic_seconds();
	petad::PetaGraph graph(data);
	const double graph_s = os::monotonic_seconds() - t;
	petad::SolveOutput ref;
	t = os::monotonic_seconds();
	try { petad::solve_reference<YaneuraOu::Book::PetaRetrograde::Solver>(graph, ref); }
	catch (const std::exception& e) { std::printf("ref failed: %s\n", e.what()); return 1; }
	const double ref_s = os::monotonic_seconds() - t;
	std::printf("ref: graph %.2fs, solve %.2fs\n", graph_s, ref_s);
	print_memory("after ref");
	const petad::OutputArrays ref_arrays = petad::output_arrays(ref);
	t = os::monotonic_seconds();
	const uint64_t graph_fp = petad::graph_fingerprint(data, petad::SerialRun());
	const uint64_t ref_fp = petad::output_fingerprint(ref_arrays, petad::SerialRun());
	std::printf("fingerprints (single thread) %.2fs: graph %s, ref output %s\n", os::monotonic_seconds() - t, petad::hex64(graph_fp).c_str(), petad::hex64(ref_fp).c_str());

	// ---- 高速版を別プロセスで検査する
	fc::Options base;
	base.timeout_s = timeout;
	base.memory_limit = limit == "auto" ? il.total * 3 + (uint64_t(512) << 20) : std::strtoull(limit.c_str(), nullptr, 10) << 20;
	base.test_trust_unverified_limits = trust;
	const bool want_limit = base.memory_limit != 0;

	const fc::Result r0 = fc::run_isolated(data, ref_arrays, base);
	print_result("(no fault)", r0);
	expect(r0.status == fc::Status::Identical, "the fast worker's result is identical to ref");
	expect(r0.worker_started && r0.contained && (trust || r0.memory_limited == want_limit), "the worker ran inside the enclosure, with the memory limit applied");
	expect(r0.has_fast_fingerprint && r0.fast_fingerprint == ref_fp, "the fingerprint the worker computed equals the ref output's");
	expect(r0.diff.compared_positions == n, "every position was compared");
	expect(petad::graph_fingerprint(data, petad::SerialRun()) == graph_fp && petad::output_fingerprint(ref_arrays, petad::SerialRun()) == ref_fp, "the graph and the ref result are unchanged after the check");
	print_memory("after the check");
	const double ratio = r0.worker_peak_memory ? double(r0.worker_peak_memory) / double(il.total) : 0;
	std::printf("worker peak / shared graph area = %.2f (automatic limit allows 3.00 + 512MB)\n", ratio);

	for (const auto& f : faults) {
		fc::Options opt = base;
		if (f == "hang") { opt.fault = "hang"; opt.timeout_s = hang_timeout; }
		else if (f == "lowlimit") opt.memory_limit = uint64_t(lowlimit_mb) << 20;
		else opt.fault = f;
		const fc::Result r = fc::run_isolated(data, ref_arrays, opt);
		print_result(f.c_str(), r);
		if (f == "mismatch_one" || f == "mismatch_fields") {
			// mismatch_one は先頭の1局面、mismatch_fields は 1 番・中央・最後の3局面を壊す（vd_value は中央と最後の2か所）。
			const uint64_t want = f == "mismatch_one" ? 1 : 3;
			expect(r.status == fc::Status::Mismatch && r.diff.mismatched_positions == want, "exactly the damaged positions are found (" + std::to_string(want) + ")");
			expect(r.diff.compared_positions == n, "every position was compared");
			if (f == "mismatch_fields") expect(r.diff.field_mismatches[petad::FIELD_VD_VALUE] == 2 && r.diff.first_by_field[petad::FIELD_VD_VALUE] == n / 2, "the damage in the middle and at the very last position is found");
		} else if (f == "hang") {
			expect(r.status == fc::Status::Timeout, "a worker that stops responding ends as timeout");
			expect(r.worker_wall_s < hang_timeout + 35, "the worker was stopped within the timeout plus the kill wait");
		} else if (f == "lowlimit") {
			expect(!r.identical() && r.status != fc::Status::Mismatch, "a worker that runs out of memory is a failure of the check, not a result");
			expect(trust || r.memory_limited, "the low limit was applied");
		}
		expect(petad::output_fingerprint(ref_arrays, petad::SerialRun()) == ref_fp, "the ref result is unchanged");
	}

	if (!dump.empty()) {
		t = os::monotonic_seconds();
		try {
			petad::write_graph_dump(dump, data, graph_fp);
			const double write_s = os::monotonic_seconds() - t;
			t = os::monotonic_seconds();
			const petad::LoadedGraph lg = petad::read_graph_dump(dump);
			const double read_s = os::monotonic_seconds() - t;
			const petad::GraphData d2 = lg.data();
			std::printf("graph dump: wrote %.0fMB in %.2fs (%.0fMB/s), read back in %.2fs\n", mb(petad::graph_dump_bytes(data)), write_s, mb(petad::graph_dump_bytes(data)) / std::max(write_s, 1e-9), read_s);
			expect(lg.fingerprint == graph_fp && d2.n == n && petad::graph_fingerprint(d2, petad::SerialRun()) == graph_fp, "the dump reads back as the same graph");
		} catch (const std::exception& e) { std::printf("graph dump failed: %s\n", e.what()); ++g_failed; }
		std::remove(dump.c_str());
	}
	print_memory("at the end");
	std::printf("%s\n", g_failed ? "FAILED" : "ALL OK");
	return g_failed ? 1 : 0;
}
