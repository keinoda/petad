// checked 方式が食い違いのときに書き出したグラフ（graph-<指紋>.bin）を、reference と高速版で解き直して比べる。
// やねうら王なしでビルドできる（X3 の MSVC でも可: test\build_msvc.cmd graph_replay graph_replay）。
//
//   graph_replay GRAPH.bin
//
// 終了コード: 0 = 一致、1 = 食い違い、2 = 読めない。
#include "peta_shock_solver.h"
#include "solve_pipeline.h"
#if defined(PETAD_HAVE_FAST)
#include "petad_fast_selected.h"
#elif defined(PETAD_FAST_SOLVER)
#include PETAD_FAST_SOLVER
#else
#include "petad_fast_solver.h"
#endif
#include "graph_io.h"

#include <cstdio>
#include <string>

int main(int argc, char** argv) {
	if (argc != 2) { std::printf("usage: graph_replay GRAPH.bin\n"); return 2; }
	petad::LoadedGraph lg;
	try { lg = petad::read_graph_dump(argv[1]); }
	catch (const std::exception& e) { std::printf("cannot read %s: %s\n", argv[1], e.what()); return 2; }
	const petad::GraphData gd = lg.data();
	const uint64_t fp = petad::graph_fingerprint(gd, petad::SerialRun());
	std::printf("positions %llu, moves %llu, fingerprint %s (%s the header)\n", (unsigned long long)gd.n, (unsigned long long)lg.g.size(),
		petad::hex64(fp).c_str(), fp == lg.fingerprint ? "matches" : "DIFFERS FROM");
	petad::PetaGraph graph(gd);
	petad::SolveOutput ref, fast;
	std::string ref_error, fast_error;
	double t = petad::now_seconds();
	try { petad::solve_reference<YaneuraOu::Book::PetaRetrograde::Solver>(graph, ref); } catch (const std::exception& e) { ref_error = e.what(); }
	const double ref_s = petad::now_seconds() - t;
	t = petad::now_seconds();
	try { petad_fast::solve(graph, fast); } catch (const std::exception& e) { fast_error = e.what(); }
	const double fast_s = petad::now_seconds() - t;
	std::printf("ref  %.2fs %s\nfast %.2fs %s\n", ref_s, ref_error.empty() ? "ok" : ref_error.c_str(), fast_s, fast_error.empty() ? "ok" : fast_error.c_str());
	if (ref_error != fast_error) { std::printf("MISMATCH: error \"%s\" vs \"%s\"\n", ref_error.c_str(), fast_error.c_str()); return 1; }
	if (!ref_error.empty()) { std::printf("identical (both failed the same way)\n"); return fp == lg.fingerprint ? 0 : 1; }
	const petad::OutputDiff d = petad::diff_outputs(ref, fast, 32);
	if (d.identical()) { std::printf("identical\n"); return fp == lg.fingerprint ? 0 : 1; }
	std::printf("MISMATCH: %s\n", petad::describe_output_diff(d, "ref", "fast").c_str());
	for (const auto& e : d.examples) {
		std::printf("  position %llu: ref selected %u keep_ties %d vd_value %d vd_depth %d | fast selected %u keep_ties %d vd_value %d vd_depth %d | moves:",
			(unsigned long long)e.position, e.a.selected, int(e.a.keep_ties), int(e.a.vd_value), int(e.a.vd_depth), e.b.selected, int(e.b.keep_ties), int(e.b.vd_value), int(e.b.vd_depth));
		for (uint64_t x = lg.g_off[e.position]; x < lg.g_off[e.position + 1] && x < lg.g_off[e.position] + 32; ++x) {
			const auto& m = lg.g[x];
			if (m.leaf) std::printf(" leaf(%d)", int(m.value())); else std::printf(" ->%u", m.data);
		}
		std::printf("\n");
	}
	return 1;
}
