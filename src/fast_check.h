// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 478 (shuhei-kc)
//
// checked 方式の後半: 高速版 solver を別プロセスで走らせ、reference の結果と突き合わせる。
// やねうら王にも solver の実装にも依存しない（solver は worker_main に渡す。グラフと結果の型は solve_pipeline.h）。
//
// なぜ別プロセスか:
//   同じプロセスで高速版を走らせると、高速版の不正なメモリアクセス・無限ループ・メモリ不足が、
//   reference の結果・常駐しているグラフ・常駐プロセス自体を壊しうる。OS のプロセス境界で切り離せば、
//   高速版が何をしても親のメモリには書けず、親は時間切れで打ち切れる。
//
// 流れ（親 = 常駐プロセス）:
//   1. グラフ（g_off / g / checked）を共有メモリへ写す。子はこれを読み取り専用で開く。
//   2. 結果用の共有メモリを作り、自分自身の exe を `--fast-worker ...` で起動する。
//   3. 時間切れ・メモリ上限つきで待つ。子は結果4配列と状態を共有メモリへ書いて終わる。
//   4. 親は子の書いた内容を信用せず、状態・大きさを確かめたうえで、reference の4配列と全要素を比べる。
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "solve_pipeline.h"
#include "fingerprint.h"
#include "graph_io.h"
#include "platform.h"

namespace petad {
namespace fastcheck {

constexpr uint32_t PROTOCOL = 1;
constexpr char IN_MAGIC[8] = {'P','T','D','F','C','I','N','1'};
constexpr char OUT_MAGIC[8] = {'P','T','D','F','C','O','U','1'};
constexpr uint64_t DONE_MARKER = 0x50455441444f4e45ull;
constexpr const char* WORKER_FLAG = "--fast-worker";

enum WorkerState : uint32_t { W_INIT = 0, W_RUNNING = 1, W_DONE = 2, W_FAST_ERROR = 3, W_OUT_OF_MEMORY = 4, W_BAD_INPUT = 5 };
enum WorkerExit : int { EXIT_DONE = 0, EXIT_FAST_ERROR = 21, EXIT_OUT_OF_MEMORY = 22, EXIT_BAD_INPUT = 23, EXIT_USAGE = 24 };

struct InHeader {
	char magic[8];
	uint32_t protocol, header_bytes;
	uint64_t n, edges, total_bytes, off_g_off, off_g, off_checked;
};

constexpr size_t MAX_TIMINGS = 24;
struct OutHeader {
	char magic[8];
	uint32_t protocol, header_bytes;
	uint64_t n;                    // 親が書く
	uint32_t state;                // WorkerState。以下は子が書く
	uint32_t timing_count;
	uint64_t sizes[FIELD_COUNT];   // 高速版が返した各配列の要素数
	uint64_t restricted_positions, finite_depth_nodes, core_states[2], propagation_edges, local_calls, local_edges;
	double graph_s, solve_s, values_s, policy_s, ties_s;
	struct Timing { char name[24]; double seconds; } timings[MAX_TIMINGS]; // 子が書く。親はいまは読まない（形は変えない）
	char error[512];
	uint64_t done_marker;          // 最後に書く: DONE_MARKER ^ n
};

inline uint64_t align64(uint64_t x) { return (x + 63) & ~uint64_t(63); }

struct InLayout { uint64_t off_g_off, off_g, off_checked, total; };
inline InLayout in_layout(uint64_t n, uint64_t edges) {
	InLayout l;
	l.off_g_off = align64(sizeof(InHeader));
	l.off_g = align64(l.off_g_off + (n + 1) * sizeof(uint64_t));
	l.off_checked = align64(l.off_g + edges * sizeof(GMove));
	l.total = align64(l.off_checked + n);
	return l;
}

struct OutLayout { uint64_t off[FIELD_COUNT]; uint64_t total; };
inline OutLayout out_layout(uint64_t n) {
	OutLayout l;
	l.off[FIELD_SELECTED] = align64(sizeof(OutHeader));
	l.off[FIELD_KEEP_TIES] = align64(l.off[FIELD_SELECTED] + n * sizeof(uint32_t));
	l.off[FIELD_VD_VALUE] = align64(l.off[FIELD_KEEP_TIES] + n);
	l.off[FIELD_VD_DEPTH] = align64(l.off[FIELD_VD_VALUE] + n * sizeof(int16_t));
	l.total = align64(l.off[FIELD_VD_DEPTH] + n * sizeof(uint16_t));
	return l;
}

// ---------------------------------------------------------------- 親の側

enum class Status {
	Identical,     // 全局面・全項目を比べて一致
	Mismatch,      // 比べた結果、大きさか要素が食い違った
	FastError,     // 高速版が例外で失敗した（reference は成功している）
	Crash,         // 子プロセスが異常終了した、または結果を書き終えずに終わった
	Timeout,       // 時間切れで打ち切った
	OutOfMemory,   // 高速版がメモリを確保できなかった
	SetupFailed,   // 共有メモリの確保や子プロセスの起動ができない、または子のメモリ上限を掛けられない・掛かったことを確かめられないため、検査を始められなかった
};

inline const char* status_name(Status s) {
	switch (s) {
	case Status::Identical: return "identical";
	case Status::Mismatch: return "mismatch";
	case Status::FastError: return "fast_error";
	case Status::Crash: return "crash";
	case Status::Timeout: return "timeout";
	case Status::OutOfMemory: return "out_of_memory";
	case Status::SetupFailed: return "setup_failed";
	}
	return "unknown";
}

struct Options {
	double timeout_s = 600;
	double deadline = 0;           // 0 より大きければ、os::monotonic_seconds() がこの時刻を過ぎる前に子を終わらせる（solve 全体の時間枠）
	uint64_t memory_limit = 0;     // 子が自分で確保できる量の上限（共有メモリは含まない）。0 なら掛けない
	size_t max_examples = 16;
	std::string fault;             // 試験用。空でなければ子へ渡す（worker_main の説明を参照）
	bool test_trust_unverified_limits = false; // 試験用（wine）: os::ChildOptions::test_trust_unverified_job
};

struct Result {
	Status status = Status::SetupFailed;
	OutputDiff diff;               // Identical / Mismatch のときだけ意味がある
	std::string detail;            // 失敗の説明（高速版のエラー文、異常終了のコードなど）
	double total_s = 0, copy_s = 0, worker_wall_s = 0, compare_s = 0, worker_graph_s = 0, worker_solve_s = 0;
	uint64_t worker_peak_memory = 0, shared_bytes = 0, memory_limit = 0;
	long long exit_code = -1;
	bool memory_limited = false;
	bool contained = false;        // 子を囲い（Job / rlimit）に入れてから動かしたか
	bool worker_started = false;   // 子プロセスが実際に動いたか
	double timeout_used_s = 0;     // 実際に子へ与えた制限時間（deadline で短くなることがある）
	bool deadline_limited = false; // deadline のために timeout_s より短くしたか
	bool has_fast_fingerprint = false;
	uint64_t fast_fingerprint = 0;
	// 一致と言えるのは、全部を比べ終えて食い違いがなかったときだけ。
	bool identical() const { return status == Status::Identical; }
	// 突き合わせを最後まで行えたか（一致か食い違いかが確定したか）。
	bool verified() const { return status == Status::Identical || status == Status::Mismatch; }
};

inline std::string unique_name(const char* suffix) {
	static std::atomic<uint64_t> counter{0};
	uint64_t r = 0;
	try { std::random_device rd; r = (uint64_t(rd()) << 32) ^ rd(); } catch (...) { r = 0; }
	r ^= uint64_t(os::monotonic_seconds() * 1e6);
	return "petad-fc-" + std::to_string(os::process_id()) + "-" + std::to_string(counter++) + "-" + hex64(r) + "-" + suffix;
}

inline std::string sanitize(const char* text, size_t max_len) {
	std::string s;
	for (size_t i = 0; i < max_len && text[i]; ++i) {
		const unsigned char c = (unsigned char)text[i];
		s += (c >= 0x20 && c < 0x7f) ? char(c) : '?';
	}
	return s;
}

// グラフを子プロセスへ渡して高速版で解かせ、ref と突き合わせる。例外は投げない（失敗は Result に入れる）。
// ref・graph の中身は書き換えない。子プロセスは graph の写しを読み取り専用でしか開けない。
inline Result run_isolated(const GraphData& graph, const OutputArrays& ref, const Options& opt) noexcept {
	Result res;
	const double t0 = os::monotonic_seconds();
	try {
		const uint64_t n = graph.n;
		if (!n || !graph.g_off || !graph.g || !graph.checked) { res.detail = "empty graph"; res.total_s = os::monotonic_seconds() - t0; return res; }
		const uint64_t edges = graph.g_off[n];
		const InLayout il = in_layout(n, edges);
		const OutLayout ol = out_layout(n);
		res.shared_bytes = il.total + ol.total;
		res.memory_limit = opt.memory_limit;
		os::SharedMemory in, out;
		const std::string in_name = unique_name("in"), out_name = unique_name("out");
		std::string error;
		if (!in.create(in_name, il.total, error)) { res.detail = "cannot allocate shared memory for the graph: " + error; res.total_s = os::monotonic_seconds() - t0; return res; }
		if (!out.create(out_name, ol.total, error)) { res.detail = "cannot allocate shared memory for the result: " + error; res.total_s = os::monotonic_seconds() - t0; return res; }
		{
			uint8_t* base = static_cast<uint8_t*>(in.data());
			InHeader h{};
			std::memcpy(h.magic, IN_MAGIC, 8);
			h.protocol = PROTOCOL; h.header_bytes = sizeof(InHeader);
			h.n = n; h.edges = edges; h.total_bytes = il.total;
			h.off_g_off = il.off_g_off; h.off_g = il.off_g; h.off_checked = il.off_checked;
			std::memcpy(base, &h, sizeof(h));
			std::memcpy(base + il.off_g_off, graph.g_off, size_t((n + 1) * sizeof(uint64_t)));
			std::memcpy(base + il.off_g, graph.g, size_t(edges * sizeof(GMove)));
			std::memcpy(base + il.off_checked, graph.checked, size_t(n));
			in.unmap(); // 親はもう読まない。領域は子が終わるまで残す。
			OutHeader oh{};
			std::memcpy(oh.magic, OUT_MAGIC, 8);
			oh.protocol = PROTOCOL; oh.header_bytes = sizeof(OutHeader); oh.n = n; oh.state = W_INIT;
			std::memcpy(out.data(), &oh, sizeof(oh));
		}
		res.copy_s = os::monotonic_seconds() - t0;

		std::vector<std::string> args = {WORKER_FLAG, in_name, std::to_string(il.total), out_name, std::to_string(ol.total)};
		if (!opt.fault.empty() && opt.fault != "spawn_fail" && opt.fault != "limit_fail") args.push_back(opt.fault);
		os::ChildOptions co;
		co.test_missing_exe = opt.fault == "spawn_fail";
		co.test_limit_failure = opt.fault == "limit_fail";
		co.test_trust_unverified_job = opt.test_trust_unverified_limits;
		// 制限時間は、グラフを写し終えたいまの時刻で決め直す（写しに時間が掛かった分だけ、子に与える時間を減らす）。
		res.timeout_used_s = opt.timeout_s;
		if (opt.deadline > 0) {
			const double left = opt.deadline - os::monotonic_seconds();
			if (left < res.timeout_used_s) { res.timeout_used_s = left; res.deadline_limited = true; }
			if (res.timeout_used_s < 1) {
				res.status = Status::Timeout;
				res.timeout_used_s = 0;
				res.detail = "no time was left for the fast worker after copying the graph; it was not started";
				res.total_s = os::monotonic_seconds() - t0;
				return res;
			}
		}
		co.timeout_s = res.timeout_used_s; co.memory_limit = opt.memory_limit; co.shared_bytes = res.shared_bytes;
		const os::ChildOutcome child = os::run_self(args, co);
		res.worker_wall_s = child.seconds;
		res.worker_peak_memory = child.peak_memory;
		res.exit_code = child.exit_code;
		res.memory_limited = child.memory_limited;
		res.contained = child.contained;
		res.worker_started = child.kind != os::ChildOutcome::SPAWN_FAILED;

		// 子が書いたものは信用しない。ヘッダーは手元へ写してから調べる。配列の場所は親が自分で計算したものを使う。
		OutHeader h;
		std::memcpy(&h, out.data(), sizeof(h));
		h.error[sizeof(h.error) - 1] = 0;
		const bool header_ok = !std::memcmp(h.magic, OUT_MAGIC, 8) && h.protocol == PROTOCOL && h.header_bytes == sizeof(OutHeader) && h.n == n;
		auto code_text = [&] {
			char buf[64];
			std::snprintf(buf, sizeof(buf), "%lld (0x%llx)", child.exit_code, (unsigned long long)child.exit_code);
			return std::string(buf);
		};
		switch (child.kind) {
		case os::ChildOutcome::SPAWN_FAILED:
			res.status = Status::SetupFailed;
			res.detail = "cannot start the fast worker: " + child.detail;
			break;
		case os::ChildOutcome::TIMED_OUT:
			res.status = Status::Timeout;
			res.detail = "fast worker did not finish within " + std::to_string((long long)(res.timeout_used_s + 0.5)) + " s and was terminated"
				+ (res.deadline_limited ? " (the time was shortened to keep the whole solve within its budget)" : "");
			break;
		case os::ChildOutcome::CRASHED:
			res.status = Status::Crash;
			res.detail = "fast worker terminated abnormally, code " + code_text();
			break;
		case os::ChildOutcome::EXITED:
			if (!header_ok) {
				res.status = Status::Crash;
				res.detail = "fast worker exited with code " + code_text() + " leaving an invalid result header";
			} else if (h.state == W_DONE && h.done_marker == (DONE_MARKER ^ n) && child.exit_code == EXIT_DONE) {
				const double tc = os::monotonic_seconds();
				const uint8_t* base = static_cast<const uint8_t*>(out.data());
				OutputArrays fast;
				fast.selected = reinterpret_cast<const uint32_t*>(base + ol.off[FIELD_SELECTED]);
				fast.keep_ties = base + ol.off[FIELD_KEEP_TIES];
				fast.vd_value = reinterpret_cast<const int16_t*>(base + ol.off[FIELD_VD_VALUE]);
				fast.vd_depth = reinterpret_cast<const uint16_t*>(base + ol.off[FIELD_VD_DEPTH]);
				for (int f = 0; f < FIELD_COUNT; ++f) fast.sizes[f] = h.sizes[f];
				// compare_output_arrays は n を超える範囲を読まない（子が大きな要素数を申告しても共有メモリの外は読まない）。
				res.diff = compare_output_arrays(n, ref, fast, opt.max_examples);
				res.status = res.diff.identical() ? Status::Identical : Status::Mismatch;
				if (!res.diff.identical()) res.detail = describe_output_diff(res.diff, "ref", "fast");
				bool sizes_ok = true;
				for (int f = 0; f < FIELD_COUNT; ++f) sizes_ok = sizes_ok && h.sizes[f] == n;
				if (sizes_ok) { res.fast_fingerprint = output_fingerprint(fast, SerialRun()); res.has_fast_fingerprint = true; }
				res.worker_graph_s = h.graph_s; res.worker_solve_s = h.solve_s;
				res.compare_s = os::monotonic_seconds() - tc;
			} else if (h.state == W_FAST_ERROR && child.exit_code == EXIT_FAST_ERROR) {
				res.status = Status::FastError;
				res.detail = "fast failed: " + sanitize(h.error, sizeof(h.error));
			} else if (h.state == W_OUT_OF_MEMORY && child.exit_code == EXIT_OUT_OF_MEMORY) {
				res.status = Status::OutOfMemory;
				res.detail = "fast worker ran out of memory" + (opt.memory_limit ? " (limit " + std::to_string(opt.memory_limit >> 20) + " MB)" : std::string());
			} else if (h.state == W_BAD_INPUT || child.exit_code == EXIT_BAD_INPUT || child.exit_code == EXIT_USAGE) {
				res.status = Status::SetupFailed;
				res.detail = "fast worker rejected its input (exit code " + code_text() + "): " + sanitize(h.error, sizeof(h.error));
			} else {
				res.status = Status::Crash;
				res.detail = "fast worker exited with code " + code_text() + " in state " + std::to_string(h.state) + " without completing";
			}
			break;
		}
		if (!child.detail.empty() && child.kind != os::ChildOutcome::SPAWN_FAILED) res.detail += (res.detail.empty() ? "" : "; ") + child.detail;
	} catch (const std::exception& e) {
		res.status = Status::SetupFailed;
		res.diff = OutputDiff();
		res.detail = std::string("fast check could not run: ") + e.what();
	} catch (...) {
		res.status = Status::SetupFailed;
		res.diff = OutputDiff();
		res.detail = "fast check could not run: unknown exception";
	}
	res.total_s = os::monotonic_seconds() - t0;
	return res;
}

// ---------------------------------------------------------------- 子の側

namespace detail {

// 試験用の故障。fault は親が試験のときだけ渡す。solve の前に起こすもの。
inline void fault_before(const std::string& fault, const uint8_t* input) {
	if (fault == "crash") { volatile int* p = nullptr; *p = 1; }
	else if (fault == "abort") std::abort();
	else if (fault == "hang") { for (;;) os::sleep_ms(100); }
	else if (fault == "spin") { volatile uint64_t x = 0; for (;;) x = x + 1; }
	else if (fault == "throw") throw std::runtime_error("injected fast failure");
	else if (fault == "throw_unknown") throw 42;
	else if (fault == "oom") throw std::bad_alloc();
	else if (fault == "alloc") {
		// 上限に当たるまで実際に確保する（上限が効かなくても 4GB で止める）。
		std::vector<std::vector<uint8_t>> hog;
		for (int i = 0; i < 64; ++i) { hog.emplace_back(size_t(64) << 20, uint8_t(1)); }
		throw std::bad_alloc();
	}
	else if (fault == "write_input") { volatile uint8_t* p = const_cast<uint8_t*>(input); p[64] = uint8_t(p[64] + 1); }
	else if (fault == "exit_early") std::exit(0);
	else if (fault == "slow") os::sleep_ms(1500);
}

// solve の後で結果を壊すもの。
inline void fault_after(const std::string& fault, SolveOutput& o) {
	const size_t n = o.selected.size();
	if (fault == "mismatch_one") { if (n) o.selected[0] ^= 1u; }
	else if (fault == "mismatch_fields") {
		if (n) { const size_t p = n / 2; o.selected[p] ^= 1u; o.keep_ties[p] ^= 1u; o.vd_value[p] = int16_t(o.vd_value[p] + 1); o.vd_depth[p] = uint16_t(o.vd_depth[p] + 1); }
		if (n > 3) { o.vd_value[n - 1] = int16_t(o.vd_value[n - 1] - 1); o.vd_depth[1] = uint16_t(o.vd_depth[1] ^ 2u); }
	}
	else if (fault == "mismatch_many") { for (size_t p = 0; p < n; ++p) { o.vd_depth[p] = uint16_t(o.vd_depth[p] ^ 1u); if (p % 3 == 0) o.keep_ties[p] ^= 1u; } }
	else if (fault == "short_output") { if (n) { o.vd_depth.pop_back(); o.keep_ties.resize(n / 2); } }
	else if (fault == "long_output") { o.selected.push_back(0); o.vd_value.resize(n * 2 + 5); }
}

} // namespace detail

// `--fast-worker IN_NAME IN_BYTES OUT_NAME OUT_BYTES [FAULT]` で起動された子プロセスの本体。
// args は `--fast-worker` より後ろ。solve(graph, out) は高速版 solver。返り値をそのままプロセスの終了コードにする。
// FAULT（試験用の故障）は、ここでは無条件に受け取る。試験のときにしか渡さないのは親の役目で、petad 本体は
// PETAD_ENABLE_TEST_HOOKS=1 で起動したときだけ Options::fault を設定する（src/petad.cpp の run_fast_check）。
template<class SolveFn>
int worker_main(const std::vector<std::string>& args, SolveFn solve) {
	os::disable_crash_dialogs();
	if (args.size() < 4) return EXIT_USAGE;
	const std::string in_name = args[0], out_name = args[2];
	const uint64_t in_bytes = std::strtoull(args[1].c_str(), nullptr, 10), out_bytes = std::strtoull(args[3].c_str(), nullptr, 10);
	const std::string fault = args.size() > 4 ? args[4] : std::string();
	if (in_bytes < sizeof(InHeader) || out_bytes < sizeof(OutHeader)) return EXIT_USAGE;
	os::SharedMemory in, out;
	std::string error;
	if (!out.open(out_name, out_bytes, true, error)) return EXIT_BAD_INPUT;
	OutHeader* oh = static_cast<OutHeader*>(out.data());
	auto finish = [&](WorkerState state, const std::string& message, int code) {
		std::memset(oh->error, 0, sizeof(oh->error));
		std::memcpy(oh->error, message.data(), message.size() < sizeof(oh->error) - 1 ? message.size() : sizeof(oh->error) - 1);
		oh->state = state;
		return code;
	};
	if (std::memcmp(oh->magic, OUT_MAGIC, 8) || oh->protocol != PROTOCOL || oh->header_bytes != sizeof(OutHeader)) return EXIT_BAD_INPUT;
	const uint64_t n = oh->n;
	const OutLayout ol = out_layout(n);
	if (ol.total != out_bytes) return finish(W_BAD_INPUT, "result area has an unexpected size", EXIT_BAD_INPUT);
	if (!in.open(in_name, in_bytes, false, error)) return finish(W_BAD_INPUT, "cannot open the graph: " + error, EXIT_BAD_INPUT);
	const uint8_t* base = static_cast<const uint8_t*>(in.data());
	InHeader ih;
	std::memcpy(&ih, base, sizeof(ih));
	const InLayout il = in_layout(ih.n, ih.edges);
	if (std::memcmp(ih.magic, IN_MAGIC, 8) || ih.protocol != PROTOCOL || ih.header_bytes != sizeof(InHeader) || ih.n != n || !n
		|| ih.total_bytes != in_bytes || il.total != in_bytes || ih.off_g_off != il.off_g_off || ih.off_g != il.off_g || ih.off_checked != il.off_checked)
		return finish(W_BAD_INPUT, "graph area has an unexpected layout", EXIT_BAD_INPUT);
	GraphData d;
	d.n = n;
	d.g_off = reinterpret_cast<const uint64_t*>(base + il.off_g_off);
	d.g = reinterpret_cast<const GMove*>(base + il.off_g);
	d.checked = base + il.off_checked;
	if (d.g_off[0] != 0 || d.g_off[n] != ih.edges) return finish(W_BAD_INPUT, "graph offsets are inconsistent", EXIT_BAD_INPUT);
	oh->state = W_RUNNING;
	try {
		if (!fault.empty()) detail::fault_before(fault, base);
		const double t0 = os::monotonic_seconds();
		PetaGraph graph(d);
		const double t1 = os::monotonic_seconds();
		SolveOutput so;
		solve(graph, so);
		const double t2 = os::monotonic_seconds();
		if (!fault.empty()) detail::fault_after(fault, so);
		uint8_t* ob = static_cast<uint8_t*>(out.data());
		auto copy = [&](int field, const void* src, uint64_t count, size_t element) {
			oh->sizes[field] = count;
			const uint64_t kept = count < n ? count : n; // 結果用の領域は n 要素ぶんしかない
			if (kept) std::memcpy(ob + ol.off[field], src, size_t(kept * element));
		};
		copy(FIELD_SELECTED, so.selected.data(), so.selected.size(), sizeof(uint32_t));
		copy(FIELD_KEEP_TIES, so.keep_ties.data(), so.keep_ties.size(), 1);
		copy(FIELD_VD_VALUE, so.vd_value.data(), so.vd_value.size(), sizeof(int16_t));
		copy(FIELD_VD_DEPTH, so.vd_depth.data(), so.vd_depth.size(), sizeof(uint16_t));
		oh->restricted_positions = so.restricted_positions; oh->finite_depth_nodes = so.finite_depth_nodes;
		oh->core_states[0] = so.core_states[0]; oh->core_states[1] = so.core_states[1];
		oh->propagation_edges = so.propagation_edges; oh->local_calls = so.local_calls; oh->local_edges = so.local_edges;
		oh->graph_s = t1 - t0; oh->solve_s = t2 - t1;
		oh->values_s = so.values_s; oh->policy_s = so.policy_s; oh->ties_s = so.ties_s;
		const size_t count = so.timings.size() < MAX_TIMINGS ? so.timings.size() : MAX_TIMINGS;
		for (size_t i = 0; i < count; ++i) {
			std::memset(oh->timings[i].name, 0, sizeof(oh->timings[i].name));
			std::memcpy(oh->timings[i].name, so.timings[i].first.data(), so.timings[i].first.size() < sizeof(oh->timings[i].name) - 1 ? so.timings[i].first.size() : sizeof(oh->timings[i].name) - 1);
			oh->timings[i].seconds = so.timings[i].second;
		}
		oh->timing_count = uint32_t(count);
		oh->state = W_DONE;
		oh->done_marker = DONE_MARKER ^ n;
		if (fault == "garbage_header") std::memset(static_cast<void*>(oh), 0xff, sizeof(OutHeader));
		if (fault == "huge_sizes") for (int f = 0; f < FIELD_COUNT; ++f) oh->sizes[f] = ~uint64_t(0) - uint64_t(f);
		if (fault == "bad_exit") return 7;
		return EXIT_DONE;
	} catch (const std::bad_alloc&) {
		return finish(W_OUT_OF_MEMORY, "out of memory", EXIT_OUT_OF_MEMORY);
	} catch (const std::exception& e) {
		return finish(W_FAST_ERROR, e.what(), EXIT_FAST_ERROR);
	} catch (...) {
		return finish(W_FAST_ERROR, "unknown exception", EXIT_FAST_ERROR);
	}
}

// argv の先頭が `--fast-worker` なら、それより後ろを返す。
inline bool is_worker_invocation(int argc, char** argv, std::vector<std::string>& args) {
	if (argc < 2 || std::strcmp(argv[1], WORKER_FLAG) != 0) return false;
	for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);
	return true;
}

} // namespace fastcheck
} // namespace petad
