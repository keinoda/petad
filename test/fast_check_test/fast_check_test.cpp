// 別プロセスでの高速版検査（src/fast_check.h）と、出力の突き合わせ（src/output_compare.h）の試験。
// やねうら王なしでビルドできる。自分自身を `--fast-worker` で起動するので、単体の実行ファイルとして動かす。
//
//   fast_check_test [positions] [seed] [limit_mb] [trust|untrusted-fails]
//     positions  合成する局面数（既定 20000）   seed  乱数の種（既定 7）
//     limit_mb   子プロセスのメモリ上限 MB（既定 1024。0 なら上限なし = sanitizer 用）
//     trust            Job の設定の読み戻しを省く（wine 用）
//     untrusted-fails  読み戻しを省かないと、子を動かさずに setup_failed になることだけを確かめる（wine 用）
//
// 故障を1つずつ注入し、親が正しい状態を報告すること、reference の結果が1バイトも変わらないことを確かめる。
#include "peta_shock_solver.h"
#include "solve_pipeline.h"
#include "petad_fast_solver.h"
#include "fast_check.h"
#include "packed_sfen_check.h"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

using petad::GMove;
using petad::Index;
namespace fc = petad::fastcheck;

namespace {

int g_failed = 0, g_checked = 0;
#define EXPECT(cond, what) do { ++g_checked; if (!(cond)) { ++g_failed; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, std::string(what).c_str()); } } while (0)

struct Case {
	std::vector<uint64_t> off;
	std::vector<GMove> g;
	std::vector<uint8_t> checked;
	petad::GraphData data() const { return {checked.size(), off.data(), g.data(), checked.data()}; }
};

// 必ず解ける形（王手なし・葉あり）の合成グラフ。
Case make_case(uint64_t n, uint64_t seed) {
	std::mt19937_64 rng(seed);
	auto uni = [&](uint64_t lo, uint64_t hi) { return std::uniform_int_distribution<uint64_t>(lo, hi)(rng); };
	Case c;
	c.checked.assign(n, 0);
	c.off.assign(n + 1, 0);
	for (uint64_t p = 0; p < n; ++p) {
		uint16_t move = 1;
		const int internal = p + 1 < n ? int(uni(0, 2)) : 0;
		for (int k = 0; k < internal; ++k) c.g.push_back(GMove::internal(move++, uint32_t(uni(p + 1, std::min(n - 1, p + 50)))));
		if (p > 8 && uni(0, 50) == 0) c.g.push_back(GMove::internal(move++, uint32_t(uni(p - 8, p)))); // 千日手の循環
		const int leaves = int(uni(1, 4));
		for (int k = 0; k < leaves; ++k) c.g.push_back(GMove::leaf_move(move++, int16_t(int(uni(0, 20)) * 10 - 100)));
		c.off[p + 1] = c.g.size();
	}
	return c;
}

void test_compare() {
	petad::SolveOutput a;
	a.selected = {0, 1, 2, 3, 4}; a.keep_ties = {1, 1, 0, 1, 1}; a.vd_value = {5, -5, 0, 100, -100}; a.vd_depth = {1, 2, 3, 4, 9999};
	petad::SolveOutput b = a;
	EXPECT(petad::compare_outputs(a, b).empty(), "identical outputs must compare equal");
	EXPECT(petad::diff_outputs(a, b).identical(), "identical()");
	EXPECT(petad::diff_outputs(a, b).compared_positions == 5, "all positions compared");
	// 項目ごとに1つずつ壊す。旧実装は selected 以外の大きさを見ていなかった。
	for (int f = 0; f < petad::FIELD_COUNT; ++f) {
		b = a;
		if (f == 0) b.selected[3] = 9; else if (f == 1) b.keep_ties[3] = 0; else if (f == 2) b.vd_value[3] = 99; else b.vd_depth[3] = 5;
		auto d = petad::diff_outputs(a, b);
		EXPECT(!d.identical() && d.mismatched_positions == 1 && d.field_mismatches[f] == 1 && d.first_mismatch == 3 && d.first_by_field[f] == 3, std::string("single mismatch in ") + petad::output_field_name(f));
		EXPECT(!d.size_mismatch, "no size mismatch");
		EXPECT(d.examples.size() == 1 && d.examples[0].position == 3 && d.examples[0].fields == (1u << f), "example recorded");
		EXPECT(!petad::compare_outputs(a, b).empty(), "summary is not empty");
	}
	// 大きさだけが違う場合（要素は共通部分で一致）。短い側の範囲外を読まないこと。
	for (int f = 0; f < petad::FIELD_COUNT; ++f) {
		for (int longer = 0; longer < 2; ++longer) {
			b = a;
			auto fix = [&](auto& v) { if (longer) v.push_back(0); else v.pop_back(); };
			if (f == 0) fix(b.selected); else if (f == 1) fix(b.keep_ties); else if (f == 2) fix(b.vd_value); else fix(b.vd_depth);
			auto d = petad::diff_outputs(a, b);
			EXPECT(!d.identical() && d.size_mismatch, std::string("size mismatch in ") + petad::output_field_name(f));
			EXPECT(d.compared_positions == (longer ? 5u : 4u), "compared only the common range");
			EXPECT(!petad::compare_outputs(a, b).empty(), "summary mentions size");
		}
	}
	// 基準側の配列どうしの大きさが揃っていない場合も一致にしない。
	b = a;
	petad::SolveOutput c = a;
	c.vd_depth.pop_back(); b.vd_depth.pop_back();
	EXPECT(!petad::diff_outputs(c, b).identical(), "inconsistent reference sizes are not identical");
	// 空どうしは「0局面を比べて一致」。局面数 0 は petad 本体では solve の前に拒否される。
	petad::SolveOutput e1, e2;
	EXPECT(petad::diff_outputs(e1, e2).identical(), "empty outputs are trivially identical");
	// 大量の食い違いでも例は増えない。
	petad::SolveOutput big_a, big_b;
	const size_t N = 2000000;
	big_a.selected.assign(N, 0); big_a.keep_ties.assign(N, 1); big_a.vd_value.assign(N, 0); big_a.vd_depth.assign(N, 1);
	big_b = big_a;
	for (size_t p = 0; p < N; ++p) { big_b.selected[p] = 1; big_b.vd_depth[p] = 2; if (p >= N / 2) big_b.keep_ties[p] = 0; }
	auto d = petad::diff_outputs(big_a, big_b, 8);
	EXPECT(d.mismatched_positions == N && d.field_mismatches[0] == N && d.field_mismatches[1] == N / 2 && d.field_mismatches[2] == 0 && d.field_mismatches[3] == N, "mass mismatch counts");
	EXPECT(d.examples.size() == 9, "examples are bounded (8 first + first keep_ties)"); // 最初の8局面 + keep_ties の最初の1局面
	EXPECT(d.first_by_field[1] == N / 2 && d.first_by_field[2] == petad::OutputDiff::NO_POSITION, "first position per field");
	EXPECT(petad::describe_output_diff(d).size() < 400, "summary is short");
}

void test_fingerprint() {
	// XXH64 の公開されている値。
	EXPECT(petad::xxh64("", 0, 0) == 0xEF46DB3751D8E999ull, "xxh64 empty");
	EXPECT(petad::xxh64("a", 1, 0) == 0xD24EC4F1A98C6E5Bull, "xxh64 a");
	EXPECT(petad::xxh64("abc", 3, 0) == 0x44BC2CF5AD770999ull, "xxh64 abc");
	const char* s = "Nobody inspects the spammish repetition";
	EXPECT(petad::xxh64(s, std::strlen(s), 0) == 0xFBCEA83C8A378BF1ull, "xxh64 39 bytes");
	std::vector<uint8_t> buf((size_t(40) << 20) + 17);
	for (size_t i = 0; i < buf.size(); ++i) buf[i] = uint8_t(i * 131 + (i >> 9));
	const uint64_t f1 = petad::chunked_fingerprint(buf.data(), buf.size());
	buf[buf.size() / 2] ^= 1;
	const uint64_t f2 = petad::chunked_fingerprint(buf.data(), buf.size());
	buf[buf.size() / 2] ^= 1;
	EXPECT(f1 != f2 && f1 == petad::chunked_fingerprint(buf.data(), buf.size()), "chunked fingerprint detects a single bit");
	EXPECT(petad::chunked_fingerprint(buf.data(), buf.size() - 1) != f1, "chunked fingerprint depends on length");
}

void test_graph_dump(const Case& c) {
	const std::string path = "fast_check_test_graph_" + std::to_string(petad::os::process_id()) + ".bin";
	std::remove(path.c_str());
	const uint64_t fp = petad::graph_fingerprint(c.data(), petad::SerialRun());
	petad::write_graph_dump(path, c.data(), fp);
	bool refused = false;
	try { petad::write_graph_dump(path, c.data(), fp); } catch (const std::exception&) { refused = true; }
	EXPECT(refused, "graph dump does not overwrite an existing file");
	petad::LoadedGraph back = petad::read_graph_dump(path);
	EXPECT(back.fingerprint == fp && petad::graph_fingerprint(back.data(), petad::SerialRun()) == fp, "graph dump round trip");
	EXPECT(back.g.size() == c.g.size() && back.checked == c.checked && back.g_off == c.off, "graph dump contents");
	std::remove(path.c_str());
}

// ---- PackedSfen の形の検査（src/packed_sfen_check.h）
// upstream と同じ規則の符号化を、試験の中に別に書いて突き合わせる。
struct BitWriter {
	uint8_t data[32] = {};
	int cursor = 0;
	void bit(int b) { if (cursor < 256 && b) data[cursor >> 3] |= uint8_t(1 << (cursor & 7)); ++cursor; }
	void bits(int v, int n) { for (int i = 0; i < n; ++i) bit((v >> i) & 1); }
};
// 駒種: 1 歩, 2 香, 3 桂, 4 銀, 5 角, 6 飛, 7 金
const int PS_CODE[8] = {0x00, 0x01, 0x03, 0x0b, 0x07, 0x1f, 0x3f, 0x0f};
const int PS_BITS[8] = {1, 2, 4, 4, 4, 6, 6, 5};
struct PackedPiece { int type = 0; bool promoted = false, white = false; };
struct PackedPosition {
	bool white_to_move = false;
	int king[2] = {76, 4};                // 5九 / 5一（升 = 筋*9 + 段）
	PackedPiece board[81];
	std::vector<PackedPiece> hand, box;   // 手駒 / 駒箱
	BitWriter pack() const {
		BitWriter w;
		w.bit(white_to_move);
		w.bits(king[0], 7); w.bits(king[1], 7);
		for (int sq = 0; sq < 81; ++sq) {
			if (sq == king[0] || sq == king[1]) continue;
			const PackedPiece& p = board[sq];
			w.bits(PS_CODE[p.type], PS_BITS[p.type]);
			if (!p.type) continue;
			if (p.type != 7) w.bit(p.promoted);
			w.bit(p.white);
		}
		for (const auto& p : hand) { w.bits(PS_CODE[p.type] >> 1, PS_BITS[p.type] - 1); if (p.type != 7) w.bit(0); w.bit(p.white); }
		for (const auto& p : box) {
			if (p.type == 7) { w.bits(PS_CODE[4] >> 1, PS_BITS[4] - 1); w.bit(1); w.bit(1); } // 駒箱の金 = 後手の成銀
			else { w.bits(PS_CODE[p.type] >> 1, PS_BITS[p.type] - 1); w.bit(1); w.bit(0); }
		}
		return w;
	}
};
// 平手の初期局面。
PackedPosition startpos() {
	PackedPosition p;
	auto put = [&](int file, int rank, int type, bool white) { p.board[(file - 1) * 9 + (rank - 1)] = PackedPiece{type, false, white}; };
	const int back[9] = {2, 3, 4, 7, 0, 7, 4, 3, 2};
	for (int f = 1; f <= 9; ++f) {
		put(f, 3, 1, true); put(f, 7, 1, false);
		if (back[f - 1]) { put(f, 1, back[f - 1], true); put(f, 9, back[f - 1], false); }
	}
	put(2, 2, 5, true); put(8, 2, 6, true); put(8, 8, 5, false); put(2, 8, 6, false);
	p.king[0] = 4 * 9 + 8; p.king[1] = 4 * 9 + 0;
	return p;
}

void test_packed_sfen() {
	const PackedPosition start = startpos();
	const BitWriter w = start.pack();
	EXPECT(w.cursor == 256, "packed startpos uses exactly 256 bits");
	// upstream の Position::sfen_pack が出すバイト列（やねうら王 0f421391 を Linux でビルドして出力させた値）。
	//   lnsgkgsnl/1r5b1/ppppppppp/9/9/9/PPPPPPPPP/1B5R1/LNSGKGSNL b -
	static const uint8_t UPSTREAM_STARTPOS[32] = {0x58, 0xa4, 0x51, 0x22, 0x0c, 0xeb, 0x67, 0x22, 0x7e, 0x96, 0x53, 0x22, 0x1c, 0xaf, 0x44, 0x78,
	                                              0x24, 0xc2, 0x2b, 0x11, 0x9e, 0x53, 0x22, 0x1c, 0xeb, 0x6f, 0x22, 0x3e, 0x96, 0x51, 0x22, 0x0c};
	//   lnsgkgsnl/1r7/ppppppppp/9/9/9/PPPPPPPP1/1+B5R1/LNSGK1SN1 w Pb -（手駒・成り駒・駒箱の香と金）
	static const uint8_t UPSTREAM_MIXED[32] = {0x59, 0xa4, 0x51, 0x02, 0xab, 0x44, 0xfc, 0x2c, 0xa7, 0x44, 0x38, 0x5e, 0x89, 0x40, 0x22, 0xbc,
	                                           0x12, 0xe1, 0x39, 0x25, 0xc2, 0xb1, 0xfe, 0x26, 0xe2, 0x6b, 0x19, 0x25, 0xc2, 0x80, 0x67, 0xda};
	EXPECT(std::memcmp(w.data, UPSTREAM_STARTPOS, 32) == 0, "test packer reproduces the upstream bytes for the start position");
	EXPECT(petad::packed_sfen_problem(w.data) == nullptr, "startpos is accepted");
	EXPECT(petad::packed_sfen_problem(UPSTREAM_STARTPOS) == nullptr, "upstream startpos bytes are accepted");

	// 手駒・成り駒・駒箱を含む局面。
	{
		PackedPosition p = start;
		p.white_to_move = true;
		p.hand.push_back(p.board[6]); p.board[6] = PackedPiece();                 // 1七の歩を先手の手駒に
		p.hand.push_back(PackedPiece{5, false, true}); p.board[1 * 9 + 1] = PackedPiece(); // 2二の角を後手の手駒に
		p.board[7 * 9 + 7].promoted = true;                                       // 8八の角を馬に
		p.box.push_back(p.board[0 * 9 + 8]); p.board[0 * 9 + 8] = PackedPiece();  // 1九の香を駒箱に
		p.box.push_back(p.board[3 * 9 + 8]); p.board[3 * 9 + 8] = PackedPiece();  // 4九の金を駒箱に
		const BitWriter q = p.pack();
		EXPECT(q.cursor == 256 && petad::packed_sfen_problem(q.data) == nullptr, "position with hand, promoted and piece-box pieces is accepted");
		EXPECT(std::memcmp(q.data, UPSTREAM_MIXED, 32) == 0, "test packer reproduces the upstream bytes for a position with hand / promoted / piece-box pieces");
		EXPECT(petad::packed_sfen_problem(UPSTREAM_MIXED) == nullptr, "upstream bytes with hand / promoted / piece-box pieces are accepted");
	}
	auto rejected = [&](const PackedPosition& p, const char* name) {
		const BitWriter q = p.pack();
		EXPECT(petad::packed_sfen_problem(q.data) != nullptr, std::string("rejected: ") + name);
	};
	{ PackedPosition p = start; p.king[0] = 81; rejected(p, "king off the board (81)"); }
	{ PackedPosition p = start; p.king[1] = 127; rejected(p, "king square 127"); }
	{ PackedPosition p = start; p.king[1] = p.king[0]; rejected(p, "both kings on one square"); }
	{ PackedPosition p = start; p.board[40] = PackedPiece{1, false, false}; rejected(p, "19 pawns (too long and too many)"); }
	{ // 歩を1枚除くと、残りの3ビット（0）は「先手の手駒の歩」と読める。これは形として正しい。
	  PackedPosition p = start; p.board[6] = PackedPiece();
	  const BitWriter q = p.pack();
	  EXPECT(q.cursor == 253 && petad::packed_sfen_problem(q.data) == nullptr, "zero padding reads as a pawn in hand (valid shape)"); }
	{ PackedPosition p = start; p.board[3 * 9 + 8] = PackedPiece(); rejected(p, "a gold missing (the stream does not end at 256 bits)"); }
	{ PackedPosition p = start; p.board[6] = PackedPiece(); p.board[7 * 9 + 7] = PackedPiece(); p.hand.push_back(PackedPiece{6, false, false}); p.hand.push_back(PackedPiece{6, false, true});
	  p.board[40] = PackedPiece{1, false, false}; p.board[41] = PackedPiece{1, false, false};
	  rejected(p, "three rooks"); }
	{ uint8_t z[32] = {}; EXPECT(petad::packed_sfen_problem(z) != nullptr, "rejected: all zero"); }
	{ uint8_t f[32]; std::memset(f, 0xff, 32); EXPECT(petad::packed_sfen_problem(f) != nullptr, "rejected: all 0xff"); }
	// でたらめなバイト列・1ビットだけ壊した列を大量に通す（範囲外を読まないことは sanitizer つきのビルドで確かめる）。
	std::mt19937_64 rng(12345);
	uint64_t accepted_random = 0, accepted_flip = 0;
	for (int i = 0; i < 200000; ++i) {
		uint8_t r[32];
		for (auto& b : r) b = uint8_t(rng());
		accepted_random += petad::packed_sfen_problem(r) == nullptr;
		std::memcpy(r, w.data, 32);
		r[rng() % 32] ^= uint8_t(1u << (rng() % 8));
		accepted_flip += petad::packed_sfen_problem(r) == nullptr;
	}
	std::printf("packed sfen check: %llu of 200000 random inputs and %llu of 200000 single-bit flips have a valid shape\n",
		(unsigned long long)accepted_random, (unsigned long long)accepted_flip);
	EXPECT(accepted_random < 2000, "random bytes are almost always rejected");
}

} // namespace

int main(int argc, char** argv) {
	std::vector<std::string> worker_args;
	if (fc::is_worker_invocation(argc, argv, worker_args))
		return fc::worker_main(worker_args, [](const petad::PetaGraph& g, petad::SolveOutput& o) { petad_fast::solve(g, o); });

	const uint64_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 20000;
	const uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 7;
	const uint64_t limit_mb = argc > 3 ? std::strtoull(argv[3], nullptr, 10) : 1024; // 0 なら上限なし（sanitizer 用）
	// "trust": Job の設定の読み戻しを省く（wine 用。wine は読み戻しに 0 を返すので、省かないと子を動かせない）。
	// "untrusted-fails": 読み戻しを省かないと、どの検査も子を動かさずに setup_failed になることを確かめる（wine 用）。
	const std::string job_mode = argc > 4 ? argv[4] : "";
	const bool trust = job_mode == "trust";
	if (job_mode == "untrusted-fails") {
		Case c0 = make_case(2000, seed);
		petad::SolveOutput ref0;
		{ petad::PetaGraph graph(c0.data()); petad::solve_reference<YaneuraOu::Book::PetaRetrograde::Solver>(graph, ref0); }
		for (const char* fault : {"", "hang", "alloc", "crash"}) {
			fc::Options opt;
			opt.timeout_s = 20; opt.memory_limit = limit_mb << 20; opt.fault = fault;
			const fc::Result r = fc::run_isolated(c0.data(), petad::output_arrays(ref0), opt);
			std::printf("%-8s -> %-13s started=%d total %.2fs  %s\n", fault[0] ? fault : "(none)", fc::status_name(r.status), int(r.worker_started), r.total_s, r.detail.c_str());
			EXPECT(r.status == fc::Status::SetupFailed && !r.worker_started && !r.contained && !r.memory_limited && r.total_s < 10,
				std::string("limits that cannot be confirmed: the worker is not run (fault '") + fault + "')");
		}
		std::printf("%d checks, %d failed\n", g_checked, g_failed);
		return g_failed ? 1 : 0;
	}
	test_compare();
	test_fingerprint();
	test_packed_sfen();

	Case c = make_case(n, seed);
	test_graph_dump(c);
	petad::SolveOutput ref;
	{
		petad::PetaGraph graph(c.data());
		petad::solve_reference<YaneuraOu::Book::PetaRetrograde::Solver>(graph, ref);
	}
	const petad::OutputArrays ref_arrays = petad::output_arrays(ref);
	const uint64_t ref_fp = petad::output_fingerprint(ref_arrays, petad::SerialRun());
	const uint64_t graph_fp = petad::graph_fingerprint(c.data(), petad::SerialRun());

	struct Expect { const char* fault; fc::Status status; double timeout; };
	const std::vector<Expect> cases = {
		{"", fc::Status::Identical, 120},
		{"slow", fc::Status::Identical, 120},
		{"mismatch_one", fc::Status::Mismatch, 120},
		{"mismatch_fields", fc::Status::Mismatch, 120},
		{"mismatch_many", fc::Status::Mismatch, 120},
		{"short_output", fc::Status::Mismatch, 120},
		{"long_output", fc::Status::Mismatch, 120},
		{"huge_sizes", fc::Status::Mismatch, 120},
		{"throw", fc::Status::FastError, 120},
		{"throw_unknown", fc::Status::FastError, 120},
		{"oom", fc::Status::OutOfMemory, 120},
		{"crash", fc::Status::Crash, 120},
		{"abort", fc::Status::Crash, 120},
		{"write_input", fc::Status::Crash, 120},
		{"exit_early", fc::Status::Crash, 120},
		{"bad_exit", fc::Status::Crash, 120},
		{"garbage_header", fc::Status::Crash, 120},
		{"spawn_fail", fc::Status::SetupFailed, 120},
		{"limit_fail", fc::Status::SetupFailed, 120},
		{"hang", fc::Status::Timeout, 2},
		{"spin", fc::Status::Timeout, 2},
	};
	for (const auto& e : cases) {
		fc::Options opt;
		opt.timeout_s = e.timeout;
		opt.memory_limit = limit_mb << 20;
		opt.fault = e.fault;
		opt.test_trust_unverified_limits = trust;
		const fc::Result r = fc::run_isolated(c.data(), ref_arrays, opt);
		const std::string name = std::string("fault '") + e.fault + "'";
		std::printf("%-18s -> %-13s verified=%d total %.2fs worker %.2fs peak %lluMB exit %lld  %s\n", e.fault[0] ? e.fault : "(none)", fc::status_name(r.status),
			int(r.verified()), r.total_s, r.worker_wall_s, (unsigned long long)(r.worker_peak_memory >> 20), r.exit_code, r.detail.c_str());
		EXPECT(r.status == e.status, name + ": expected " + fc::status_name(e.status) + ", got " + fc::status_name(r.status));
		EXPECT(r.identical() == (e.status == fc::Status::Identical), name + ": identical flag");
		EXPECT(r.verified() == (e.status == fc::Status::Identical || e.status == fc::Status::Mismatch), name + ": verified flag");
		if (e.status == fc::Status::Identical) {
			EXPECT(r.diff.compared_positions == n && r.has_fast_fingerprint && r.fast_fingerprint == ref_fp, name + ": compared everything");
		} else {
			EXPECT(!r.detail.empty(), name + ": has a detail message");
		}
		if (std::string(e.fault) == "mismatch_one")
			EXPECT(r.diff.mismatched_positions == 1 && r.diff.field_mismatches[petad::FIELD_SELECTED] == 1 && r.diff.first_mismatch == 0, name + ": counts");
		if (std::string(e.fault) == "mismatch_fields")
			EXPECT(r.diff.mismatched_positions == 3 && r.diff.field_mismatches[0] == 1 && r.diff.field_mismatches[1] == 1 && r.diff.field_mismatches[2] == 2 && r.diff.field_mismatches[3] == 2
				&& r.diff.first_mismatch == 1, name + ": counts");
		if (std::string(e.fault) == "mismatch_many")
			EXPECT(r.diff.mismatched_positions == n && r.diff.field_mismatches[3] == n && r.diff.field_mismatches[1] == (n + 2) / 3 && r.diff.examples.size() <= 20, name + ": counts are exact and examples bounded");
		if (std::string(e.fault) == "short_output")
			EXPECT(r.diff.size_mismatch && r.diff.sizes_b[petad::FIELD_VD_DEPTH] == n - 1 && r.diff.sizes_b[petad::FIELD_KEEP_TIES] == n / 2 && r.diff.compared_positions == n / 2 && r.diff.mismatched_positions == 0, name + ": sizes");
		if (std::string(e.fault) == "long_output" || std::string(e.fault) == "huge_sizes")
			EXPECT(r.diff.size_mismatch && r.diff.compared_positions == n && r.diff.mismatched_positions == 0, name + ": sizes");
		if (e.status == fc::Status::Timeout)
			EXPECT(r.worker_wall_s >= e.timeout && r.worker_wall_s < e.timeout + 10, name + ": terminated near the timeout");
		// 子は、囲い（Job / rlimit）に入れてからでなければ動かさない。囲いを掛けられなければ、動かさずに setup_failed にする。
		if (std::string(e.fault) == "limit_fail" || std::string(e.fault) == "spawn_fail") {
			EXPECT(!r.worker_started && !r.contained && !r.memory_limited, name + ": the worker never ran");
			EXPECT(r.detail.find("not started") != std::string::npos || r.detail.find("before it ran") != std::string::npos || std::string(e.fault) == "spawn_fail", name + ": the detail says the worker was not started");
		} else {
			EXPECT(r.worker_started && r.contained, name + ": the worker ran inside its containment");
			EXPECT(r.memory_limited == (limit_mb != 0 && !trust), name + ": memory limit flag matches the request");
		}
		EXPECT(!r.deadline_limited && r.timeout_used_s == e.timeout, name + ": the timeout was used as given");
		// 何が起きても、親の reference の結果とグラフは変わらない。
		EXPECT(petad::output_fingerprint(petad::output_arrays(ref), petad::SerialRun()) == ref_fp, name + ": reference output unchanged");
		EXPECT(petad::graph_fingerprint(c.data(), petad::SerialRun()) == graph_fp, name + ": graph unchanged");
	}
	{
		// solve 全体の時間枠（deadline）: 制限時間が長くても、deadline までに子を終わらせる。
		fc::Options opt;
		opt.timeout_s = 120; opt.memory_limit = limit_mb << 20; opt.fault = "hang";
		opt.test_trust_unverified_limits = trust;
		opt.deadline = petad::os::monotonic_seconds() + 3;
		const fc::Result r = fc::run_isolated(c.data(), ref_arrays, opt);
		std::printf("%-18s -> %-13s total %.2fs timeout used %.2fs  %s\n", "hang (deadline 3s)", fc::status_name(r.status), r.total_s, r.timeout_used_s, r.detail.c_str());
		EXPECT(r.status == fc::Status::Timeout && r.deadline_limited && r.timeout_used_s <= 3.0 && r.timeout_used_s > 1.0 && r.total_s < 3 + 10, "deadline: the worker is stopped by the deadline, not the longer timeout");
		// deadline を過ぎていれば、子を起動しない。
		opt.deadline = petad::os::monotonic_seconds() - 1;
		const fc::Result late = fc::run_isolated(c.data(), ref_arrays, opt);
		EXPECT(late.status == fc::Status::Timeout && !late.worker_started && late.worker_wall_s == 0 && late.total_s < 5, "deadline already passed: the worker is not started");
		// deadline に余裕があれば、普通に一致する。
		opt.fault.clear(); opt.deadline = petad::os::monotonic_seconds() + 600;
		const fc::Result fine = fc::run_isolated(c.data(), ref_arrays, opt);
		EXPECT(fine.status == fc::Status::Identical && !fine.deadline_limited && fine.timeout_used_s == 120, "deadline far away: nothing changes");
	}
	if (limit_mb) {
		// 実際に上限まで確保させる（上限が効いていること）。
		fc::Options opt;
		opt.timeout_s = 120; opt.memory_limit = uint64_t(256) << 20; opt.fault = "alloc";
		opt.test_trust_unverified_limits = trust;
		const fc::Result r = fc::run_isolated(c.data(), ref_arrays, opt);
		std::printf("%-18s -> %-13s peak %lluMB exit %lld  %s\n", "alloc (256MB cap)", fc::status_name(r.status), (unsigned long long)(r.worker_peak_memory >> 20), r.exit_code, r.detail.c_str());
		EXPECT(r.status == fc::Status::OutOfMemory || r.status == fc::Status::Crash, "alloc under a memory limit fails in the worker only");
		EXPECT(r.memory_limited == !trust, "memory limit was applied (and confirmed, unless the confirmation was skipped for wine)");
		EXPECT(r.worker_peak_memory < (uint64_t(1200) << 20), "worker memory stayed bounded");
	}
	std::printf("%d checks, %d failed\n", g_checked, g_failed);
	return g_failed ? 1 : 0;
}
