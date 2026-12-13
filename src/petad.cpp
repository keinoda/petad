// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 478 (shuhei-kc)
//
// このファイルは、やねうら王 (https://github.com/yaneurao/YaneuraOu、GPL v3) の source/book/makebook2025.cpp
// (commit 0f421391ae311df9df57dcfcb2b4a78a1972bdf8) の PetaShock の処理を移植・改変したものを含む。
// 移植 2026-10-27、変更 2026-11-04・2026-12-08・2026-12-12・2026-12-13。
// 移植した部分の著作権はやねうら王の作者 (yaneurao 氏と貢献者) にあり、やねうら王のライセンス (GPL v3) に従う。
// 表示の全体は THIRD_PARTY_NOTICES.md。
//
// petad: 常駐して完成snapshotの差分だけグラフを更新し、upstreamと同じペタショック定跡を書き出す。
// 正しさの基準は upstream.lock のYaneuraOuによる `makebook peta_shock S.ybb out.ybb` の出力とのbyte一致。
// convert・solve・出力の処理は、やねうら王の source/book/makebook2025.cpp (0f421391) の
// PetaShock::read_book / convergence_check / solve_repetition_game / make_output_moves / write_peta_shock_ybb_book を
// 意味を変えずに移植している(solve_repetition_game は src/solve_pipeline.h)。
// solver本体はupstreamのpeta_shock_solver.hを改変せずに使う(既定の ref)。
//
// コマンド(stdinに1行1コマンド、結果は1行JSON):
//   threads N | load PATH | apply PATH | solve | write PATH | verify-graph | check-retro | stats | quit
//   solver ref|safe|fast|checked|incremental(solve の方式。既定はビルド時に決める) | solve-compare(ref とも解いて一致を確かめる)
//   version | config | fast-timeout SECONDS | fast-memory-limit MB|auto | solve-budget SECONDS|default | fast-check reset
//
// checked 方式: reference で解いた結果だけを書き出しに使う。そのあと高速版を別プロセスで走らせ(src/fast_check.h)、
// 結果4配列を全要素で突き合わせて、世代ごとの記録を残す(src/ledger.h)。高速版に何が起きても reference の結果は変わらない。
// 設計と運用は docs/checked-solver.md。
//
// 起動時の引数(常駐せずに終わる):
//   --version | --fingerprint FILE | --replay-graph FILE | --fast-worker ...(checked 方式が内部で使う)

#include "types.h"
#include "position.h"
#include "movegen.h"
#include "misc.h"
#include "book/peta_shock_solver.h"
#include "solve_pipeline.h"
#include "incremental_solver.h"
// 高速版 solver。既定は src/petad_fast_solver.h。試験では PETAD_FAST_SOLVER で別の候補に差し替えられる。
#ifndef PETAD_FAST_SOLVER
#define PETAD_FAST_SOLVER "petad_fast_solver.h"
#endif
#include PETAD_FAST_SOLVER

#include "platform.h"
#include "build_info.h"
#include "fingerprint.h"
#include "graph_io.h"
#include "ledger.h"
#include "fast_check.h"
#include "packed_sfen_check.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace YaneuraOu::Zobrist {
extern Key side;
extern Key psq[PIECE_NB][SQ_NB_PLUS1];
extern Key hand[COLOR_NB][PIECE_HAND_NB];
}

using namespace YaneuraOu;
using std::string;
using std::vector;
namespace sys = petad::os;
using Index = Book::PetaRetrograde::Index;
constexpr Index NONE = Book::PetaRetrograde::None;
constexpr int BOOK_VALUE_MAX = 32000, BOOK_VALUE_MIN = -32000;
static_assert(Book::PetaRetrograde::Mate == BOOK_VALUE_MAX);
static_assert(HASH_KEY_BITS == 128, "petad must use the same 128bit keys as the oracle build");

static constexpr char YBB_MAGIC[16] = {'Y','A','N','E','-','B','I','N','B','O','O','K','-','V','1','\0'};
static constexpr u64 YBB_HEADER_SIZE = 32, YBB_INDEX_RECORD_SIZE = 44, YBB_FLAG_MOVE_DEPTH = 1;

static size_t g_threads = 4;
constexpr size_t MAX_THREADS = 256;

// ---------------------------------------------------------------- utilities

static u64 le(const u8* p, int n) { u64 v = 0; for (int i = n - 1; i >= 0; --i) v = (v << 8) | p[i]; return v; }
static void put(u8* p, u64 v, int n) { for (int i = 0; i < n; ++i) { p[i] = u8(v); v >>= 8; } }
static bool less_packed(const PackedSfen& a, const PackedSfen& b) { return std::memcmp(a.data, b.data, 32) < 0; }
static bool same_packed(const PackedSfen& a, const PackedSfen& b) { return std::memcmp(a.data, b.data, 32) == 0; }

static double seconds() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// [0,n)をchunk単位でworkerへ配る。fn(begin,end)。例外は呼出元へ戻す。
static void parallel_for(size_t n, size_t chunk, const std::function<void(size_t, size_t)>& fn) {
	if (n == 0) return;
	std::atomic<size_t> next{0};
	std::atomic<bool> failed{false};
	std::exception_ptr error;
	std::mutex error_mutex;
	auto work = [&] {
		for (;;) {
			size_t b = next.fetch_add(chunk);
			if (b >= n || failed) return;
			try { fn(b, std::min(n, b + chunk)); }
			catch (...) { std::lock_guard<std::mutex> lock(error_mutex); if (!error) error = std::current_exception(); failed = true; return; }
		}
	};
	size_t workers = std::max<size_t>(1, std::min(g_threads, (n + chunk - 1) / chunk));
	vector<std::thread> pool;
	// スレッドを作れなかったら、作れたぶんだけで続ける(joinable な thread を残したまま例外で抜けると terminate する)。
	try { for (size_t i = 1; i < workers; ++i) pool.emplace_back(work); }
	catch (const std::exception&) {}
	work();
	for (auto& t : pool) t.join();
	if (error) std::rethrow_exception(error);
}

// 指紋の計算を parallel_for に載せるためのもの。
struct ParallelRun {
	template<class F> void operator()(size_t count, F&& fn) const { parallel_for(count, 1, std::function<void(size_t, size_t)>(std::forward<F>(fn))); }
};

static string memory_json() {
	const sys::MemoryInfo m = sys::memory_info();
	std::ostringstream o;
	o << "\"private_bytes\":" << m.private_bytes << ",\"working_set\":" << m.working_set
	  << ",\"peak_working_set\":" << m.peak_working_set << ",\"peak_commit\":" << m.peak_commit;
	return o.str();
}

using petad::json_escape; // 引用符・バックスラッシュ・制御文字を逃がす(src/ledger.h)
using petad::json_string;

// ファイル全体を読む。読んでいる間に大きさが変わったら(書き込み途中の snapshot)失敗させる。
static vector<u8> read_file(const string& path) {
	FILE* f = sys::open_file(path, "rb");
	if (!f) throw std::runtime_error("cannot open " + path);
	struct Closer { FILE* f; ~Closer() { if (f) fclose(f); } } closer{f};
	if (sys::seek64(f, 0, SEEK_END)) throw std::runtime_error("cannot seek " + path);
	const int64_t end = sys::tell64(f);
	if (end < 0) throw std::runtime_error("cannot get the size of " + path);
	if (sys::seek64(f, 0, SEEK_SET)) throw std::runtime_error("cannot seek " + path);
	const u64 size = u64(end);
	vector<u8> bytes(size);
	u64 done = 0;
	while (done < size) {
		size_t got = fread(bytes.data() + done, 1, size_t(std::min<u64>(size - done, 64ull << 20)), f);
		if (!got) throw std::runtime_error("read failed " + path);
		done += got;
	}
	u8 extra;
	if (fread(&extra, 1, 1, f) != 0) throw std::runtime_error("file grew while reading (snapshot still being written?) " + path);
	if (sys::seek64(f, 0, SEEK_END) || sys::tell64(f) != end) throw std::runtime_error("file size changed while reading (snapshot still being written?) " + path);
	return bytes;
}

// ---------------------------------------------------------------- YBB input

struct YbbFile {
	vector<u8> bytes;
	u64 n = 0, flags = 0, base = 0, move_size = 4;
	explicit YbbFile(const string& path) : bytes(read_file(path)) {
		if (bytes.size() < YBB_HEADER_SIZE || std::memcmp(bytes.data(), YBB_MAGIC, 16)) throw std::runtime_error("bad ybb magic");
		n = le(&bytes[16], 8);
		flags = le(&bytes[24], 8);
		if (flags & ~YBB_FLAG_MOVE_DEPTH) throw std::runtime_error("unknown ybb flags");
		if (n > (bytes.size() - YBB_HEADER_SIZE) / YBB_INDEX_RECORD_SIZE || n >= u64(NONE) / 2) throw std::runtime_error("bad ybb record count");
		base = YBB_HEADER_SIZE + n * YBB_INDEX_RECORD_SIZE;
		move_size = (flags & YBB_FLAG_MOVE_DEPTH) ? 6 : 4;
	}
	const u8* entry(u64 i) const { return &bytes[YBB_HEADER_SIZE + i * YBB_INDEX_RECORD_SIZE]; }
	PackedSfen packed(u64 i) const { PackedSfen p; std::memcpy(p.data, entry(i), 32); return p; }
	u16 ply(u64 i) const { return u16(le(entry(i) + 40, 2)); }
	u16 count(u64 i) const { return u16(le(entry(i) + 42, 2)); }
	const u8* moves(u64 i) const {
		u64 off = le(entry(i) + 32, 8);
		if (off > bytes.size() - base || u64(count(i)) * move_size > bytes.size() - base - off) throw std::runtime_error("ybb moves out of range");
		return &bytes[base + off];
	}
	// 全局面の手数の合計。確保の前に呼ぶ。申告された手数の合計が、ファイルの手の領域に入る数を超えていたら拒否する
	// (小さなファイルで、多くの局面に同じ場所の手を指させて、巨大な確保をさせる入力を通さない。
	// upstream と petad が書く YBB は、手の領域を局面ごとに重ならないように並べる)。
	u64 total_moves() const {
		const u64 limit = (bytes.size() - base) / move_size;
		u64 total = 0;
		for (u64 i = 0; i < n; ++i) {
			total += count(i);
			if (total > limit) throw std::runtime_error("ybb moves out of range: the records declare more than " + std::to_string(limit) + " moves, which is all the file can hold");
		}
		return total;
	}
	bool strictly_sorted() const {
		for (u64 i = 1; i < n; ++i) if (std::memcmp(entry(i - 1), entry(i), 32) >= 0) return false;
		return true;
	}
};

// ---------------------------------------------------------------- state

struct RawMove { u16 move; s16 value; }; // 黒番化したMove16と、clamp済みの入力評価値。入力順のまま保持する。
static bool operator==(const RawMove& a, const RawMove& b) { return a.move == b.move && a.value == b.value; }

// upstreamのBookMove相当(定義は solve_pipeline.h)。
using petad::GMove;

// 局面番号をkey配列への添字として持つ開番地hash表。
struct IdTable {
	vector<u32> slot;
	u64 mask = 0;
	static u64 hash(const Key& k) { return u64(std::hash<Key>()(k)) * 0x9E3779B97F4A7C15ull; }
	// 同じkeyが2回現れたら例外を投げる(エラー文にその2つの局面番号を入れる)。upstreamは後勝ちだが、正規化済みsnapshotでは起こらないので拒否する。
	void build(const vector<Key>& keys) {
		u64 cap = 1; while (cap < keys.size() * 2 + 16) cap <<= 1;
		slot.assign(cap, NONE); mask = cap - 1;
		for (u32 i = 0; i < keys.size(); ++i) {
			u64 h = hash(keys[i]) & mask;
			while (slot[h] != NONE) {
				if (keys[slot[h]] == keys[i]) throw std::runtime_error("duplicate position key (flip duplicate?) at records " + std::to_string(slot[h]) + " and " + std::to_string(i));
				h = (h + 1) & mask;
			}
			slot[h] = i;
		}
	}
	u32 find(const Key& k, const vector<Key>& keys) const {
		for (u64 h = hash(k) & mask;; h = (h + 1) & mask) {
			u32 id = slot[h];
			if (id == NONE || keys[id] == k) return id;
		}
	}
};

struct State {
	u64 n = 0;
	vector<PackedSfen> packed;
	vector<u16> ply;
	vector<u8> color, checked;
	vector<Key> key;            // 後手番化した局面のkey(upstreamのhashkey_to_indexと同じ)
	vector<u64> raw_off;        // raw[raw_off[i]..raw_off[i+1])
	vector<RawMove> raw;
	vector<u64> g_off;          // g[g_off[i]..g_off[i+1]) はupstreamのBookNode::movesと同じ内容・順序
	vector<GMove> g;
	IdTable table;
	string source;
	bool sorted = false;
	// 以下は識別と記録のためのもの。出力には影響しない。
	u64 generation = 0;         // load / apply が成功するたびに新しい番号を振る(プロセス内で一意)
	u64 applies_since_load = 0; // 最後の load から重ねた apply の回数
	u64 file_bytes = 0;         // snapshot ファイルの大きさ
	u64 file_fingerprint = 0;   // snapshot ファイル全体の指紋(src/fingerprint.h)
};

// solveの結果。write用。
struct Solution {
	bool valid = false;
	vector<Index> selected;
	vector<u8> keep_ties;
	vector<s16> vd_value; // BookNode::vd
	vector<u16> vd_depth;
	string summary;
	// どの state に対する結果か。write は、いまの state と一致することを確かめてから書く。
	u64 generation = 0;         // solve したときの State::generation
	u64 graph_fingerprint = 0;  // solve に渡したグラフ(g_off / g / checked)の指紋
	u64 output_fingerprint = 0; // 4配列の指紋(solve の直後に取る)
	string solver;              // 結果を作った方式(checked なら "ref")
};

static State st;
static Solution sol;
// 直前の解と、apply が付け替えた番号。次の solve だけに渡し、write からは参照しない。
struct PendingSolve {
	Solution previous;
	vector<Index> old_of;
};
static PendingSolve g_pending;
static void check_solution(const string& action);
static u64 g_generation_counter = 0;
// 直前の load / apply が失敗したら理由を入れる。空でない間は solve を受け付けない
// (apply が失敗すると state は前の snapshot のまま残る。それを新しい snapshot の結果として解いて書き出さないため)。
// 次の load / apply が成功すれば空に戻る。
static string g_state_blocked;

// hash表は load/apply/verify-graph/check-retro の間だけ持つ(常駐させると約268MB。apply は新stateの表を毎回作る)。
static void ensure_table(State& s) { if (s.table.slot.empty() && s.n) s.table.build(s.key); }
static void drop_table(State& s) { s.table = IdTable(); }

// ---------------------------------------------------------------- position helpers (upstreamと同じ文字列経路)

// upstream read_book: sfen_unpack→末尾手数除去→" "+ply付加。これが一時ファイルのsfen。
static string record_sfen(const PackedSfen& ps, u16 ply) {
	string sfen = Position::sfen_unpack(ps);
	StringExtension::trim_number_inplace(sfen);
	sfen += " " + std::to_string(ply);
	return sfen;
}

// 壊れた snapshot の符号列を upstream の復号へ渡さない(渡すとプロセスが落ちる。src/packed_sfen_check.h)。
static void require_valid_packed(const PackedSfen& ps, u64 record) {
	if (const char* problem = petad::packed_sfen_problem(ps.data))
		throw std::runtime_error("snapshot record " + std::to_string(record) + " is not a valid packed position: " + problem);
}

static void describe(const PackedSfen& ps, u16 ply, Position& pos, u8& color, u8& checked, Key& key) {
	string sfen = record_sfen(ps, ply);
	StringExtension::trim_number_inplace(sfen);
	Color stm = (sfen.find('w') != string::npos) ? WHITE : BLACK;
	string white_sfen = stm == WHITE ? sfen : Position::sfen_to_flipped_sfen(sfen);
	StateInfo si;
	pos.set(white_sfen, &si);
	key = pos.key();
	checked = bool(pos.checkers());
	color = u8(stm);
}

// convert用の先手番化した局面。
static void set_black(const PackedSfen& ps, u16 ply, u8 color, Position& pos, StateInfo& si) {
	string sfen = record_sfen(ps, ply);
	if (color == WHITE) sfen = Position::sfen_to_flipped_sfen(sfen);
	pos.set(sfen, &si);
}

static void parse_raw(const YbbFile& f, u64 i, u8 color, RawMove* out) {
	const u8* p = f.moves(i);
	for (u16 k = 0, c = f.count(i); k < c; ++k, p += f.move_size) {
		Move16 m(u16(le(p, 2)));
		if (color == WHITE) m = flip_move(m);
		out[k] = RawMove{m.raw(), s16(std::clamp(int(s16(le(p + 2, 2))), BOOK_VALUE_MIN, BOOK_VALUE_MAX))};
	}
}

// upstream PetaShock::convergence_check の convert と同じ規則で、局面iの指し手列を作る。
static void convert(const State& s, u64 i, Position& pos, vector<GMove>& out) {
	StateInfo si;
	set_black(s.packed[i], s.ply[i], s.color[i], pos, si);
	size_t start = out.size();
	for (auto move : MoveList<LEGAL_ALL>(pos)) {
		u32 id = s.table.find(pos.key_after(move), s.key);
		if (id != NONE) out.push_back(GMove::internal(move.to_move16().raw(), id));
	}
	for (u64 r = s.raw_off[i]; r < s.raw_off[i + 1]; ++r) {
		const auto& m = s.raw[r];
		if (m.move == Move16::none().raw()) continue;
		if (std::find_if(out.begin() + start, out.end(), [&](const GMove& g) { return g.move == m.move; }) == out.end())
			out.push_back(GMove::leaf_move(m.move, m.value));
	}
}

// ---------------------------------------------------------------- retro (親局面候補の列挙)

// Bは先手番化した局面(先手番)。直前に後手が指したとして1手戻した局面P(後手番)のkeyを列挙する。
// Pは親局面の後手番化した形なので、そのkeyはupstreamのhash表のkeyと同じ体系になる。
// 合法性は検査しない上位集合。hash表に当たった親は通常のconvertで作り直すので余分な候補は無害。
struct Step { int df, dr; };
static const Step S_PAWN[] = {{0,1}};
static const Step S_KNIGHT[] = {{1,2},{-1,2}};
static const Step S_SILVER[] = {{0,1},{1,1},{-1,1},{1,-1},{-1,-1}};
static const Step S_GOLD[] = {{0,1},{1,1},{-1,1},{1,0},{-1,0},{0,-1}};
static const Step S_KING[] = {{0,1},{1,1},{-1,1},{1,0},{-1,0},{0,-1},{1,-1},{-1,-1}};
static const Step S_ORTH[] = {{0,1},{0,-1},{1,0},{-1,0}};
static const Step S_DIAG[] = {{1,1},{-1,1},{1,-1},{-1,-1}};

template<class F> static void sources(const Position& B, PieceType pre, int to, F f) {
	const int tf = to / 9, tr = to % 9;
	auto step = [&](const Step* d, size_t n) {
		for (size_t i = 0; i < n; ++i) {
			int sf = tf - d[i].df, sr = tr - d[i].dr;
			if (sf < 0 || sf > 8 || sr < 0 || sr > 8) continue;
			int s = sf * 9 + sr;
			if (B.piece_on(Square(s)) == NO_PIECE) f(s);
		}
	};
	auto ray = [&](const Step* d, size_t n) {
		for (size_t i = 0; i < n; ++i)
			for (int k = 1;; ++k) {
				int sf = tf - k * d[i].df, sr = tr - k * d[i].dr;
				if (sf < 0 || sf > 8 || sr < 0 || sr > 8) break;
				int s = sf * 9 + sr;
				if (B.piece_on(Square(s)) != NO_PIECE) break;
				f(s);
			}
	};
	switch (pre) {
	case PAWN: step(S_PAWN, 1); break;
	case LANCE: ray(S_PAWN, 1); break;
	case KNIGHT: step(S_KNIGHT, 2); break;
	case SILVER: step(S_SILVER, 5); break;
	case GOLD: case PRO_PAWN: case PRO_LANCE: case PRO_KNIGHT: case PRO_SILVER: step(S_GOLD, 6); break;
	case KING: step(S_KING, 8); break;
	case BISHOP: ray(S_DIAG, 4); break;
	case ROOK: ray(S_ORTH, 4); break;
	case HORSE: ray(S_DIAG, 4); step(S_ORTH, 4); break;
	case DRAGON: ray(S_ORTH, 4); step(S_DIAG, 4); break;
	default: break;
	}
}

template<class Emit> static void retro_keys(const Position& B, Emit emit) {
	const StateInfo* si = B.state();
	const Key bk = si->board_key ^ Zobrist::side; // Pは後手番
	const Key hk = si->hand_key;
	const Hand wh = B.hand_of(WHITE);
	for (int to = 0; to < 81; ++to) {
		Piece pc = B.piece_on(Square(to));
		if (pc == NO_PIECE || color_of(pc) != WHITE) continue;
		PieceType pt = type_of(pc);
		Key b0 = bk ^ Zobrist::psq[pc][to];
		if (pt < KING) emit(b0 ^ (hk + Zobrist::hand[WHITE][pt])); // 駒打ちを戻す
		auto from = [&](PieceType pre, bool promote) {
			sources(B, pre, to, [&](int s) {
				if (promote && s % 9 < 6 && to % 9 < 6) return; // 後手の成りは移動元か移動先が7〜9段目
				Key b1 = b0 ^ Zobrist::psq[make_piece(WHITE, pre)][s];
				emit(b1 ^ hk);
				for (int h = PAWN; h < KING; ++h) {
					if (!hand_count(wh, PieceType(h))) continue;
					Key hk2 = hk;
					hk2 -= Zobrist::hand[WHITE][h]; // 取った先手の駒を盤上へ戻す
					emit((b1 ^ Zobrist::psq[make_piece(BLACK, PieceType(h))][to]) ^ hk2);
					if (h != GOLD) emit((b1 ^ Zobrist::psq[make_piece(BLACK, PieceType(h + PIECE_PROMOTE))][to]) ^ hk2);
				}
			});
		};
		from(pt, false);
		if (pt > KING) from(PieceType(pt - PIECE_PROMOTE), true);
	}
}

// 局面(packed,ply,color)へ1手で来られる、表に存在する局面番号。
static void retro_parents(const PackedSfen& ps, u16 ply, u8 color, const State& s, Position& pos, vector<u32>& out) {
	StateInfo si;
	set_black(ps, ply, color, pos, si);
	retro_keys(pos, [&](const Key& k) {
		u32 id = s.table.find(k, s.key);
		if (id != NONE) out.push_back(id);
	});
}

// ---------------------------------------------------------------- graph build

// 指定した局面だけをconvertし、結果を局面ごとのvectorで返す。
static vector<vector<GMove>> convert_many(const State& s, const vector<u32>& ids) {
	vector<vector<GMove>> out(ids.size());
	parallel_for(ids.size(), 256, [&](size_t b, size_t e) {
		Position pos;
		for (size_t k = b; k < e; ++k) convert(s, ids[k], pos, out[k]);
	});
	return out;
}

// 全局面をconvertしてCSRを作る。
static void convert_all(const State& s, vector<u64>& off, vector<GMove>& g) {
	constexpr size_t CH = 1 << 16;
	size_t chunks = (s.n + CH - 1) / CH;
	vector<vector<GMove>> parts(chunks);
	off.assign(s.n + 1, 0);
	parallel_for(chunks, 1, [&](size_t b, size_t e) {
		Position pos;
		for (size_t c = b; c < e; ++c) {
			auto& part = parts[c];
			for (u64 i = c * CH; i < std::min<u64>(s.n, (c + 1) * CH); ++i) {
				size_t before = part.size();
				convert(s, i, pos, part);
				off[i + 1] = part.size() - before;
			}
		}
	});
	for (u64 i = 0; i < s.n; ++i) off[i + 1] += off[i];
	g.clear(); g.shrink_to_fit();
	g.resize(off[s.n]);
	parallel_for(chunks, 1, [&](size_t b, size_t e) {
		for (size_t c = b; c < e; ++c) {
			std::copy(parts[c].begin(), parts[c].end(), g.begin() + off[c * CH]);
			vector<GMove>().swap(parts[c]);
		}
	});
}

// 全局面を convert し直し、s のグラフと食い違う局面を数える(s.table が要る)。
struct GraphMismatch { u64 positions = 0, first = NONE; };
static GraphMismatch compare_with_full_convert(const State& s) {
	vector<u64> off; vector<GMove> g;
	convert_all(s, off, g);
	GraphMismatch bad;
	for (u64 i = 0; i < s.n; ++i) {
		bool same = off[i + 1] - off[i] == s.g_off[i + 1] - s.g_off[i]
			&& std::equal(g.begin() + off[i], g.begin() + off[i + 1], s.g.begin() + s.g_off[i]);
		if (!same) { if (!bad.positions) bad.first = i; ++bad.positions; }
	}
	return bad;
}

// ---------------------------------------------------------------- commands

static u64 g_audit_every = 0; // PETAD_AUDIT_EVERY。0 なら apply の全量監査をしない

static string cmd_load(const string& path) {
	double t0 = seconds();
	// 旧stateとsolve結果を先に捨てる(失敗後に旧世代を書き出さない・旧stateを抱えたまま全量を作らない)。
	st = State();
	sol = Solution();
	g_pending = {};
	State s;
	s.source = path;
	{
		YbbFile f(path);
		if (!f.n) throw std::runtime_error("snapshot has no positions");
		s.file_bytes = f.bytes.size();
		s.file_fingerprint = petad::chunked_fingerprint(f.bytes.data(), f.bytes.size(), ParallelRun());
		double t_read = seconds();
		s.n = f.n;
		f.total_moves(); // 確保の前に、手数の申告がファイルの大きさに収まることを確かめる
		s.sorted = f.strictly_sorted();
		s.packed.resize(s.n); s.ply.resize(s.n); s.color.resize(s.n); s.checked.resize(s.n); s.key.resize(s.n);
		s.raw_off.assign(s.n + 1, 0);
		for (u64 i = 0; i < s.n; ++i) s.raw_off[i + 1] = s.raw_off[i] + f.count(i);
		s.raw.resize(s.raw_off[s.n]);
		parallel_for(s.n, 4096, [&](size_t b, size_t e) {
			Position pos;
			for (size_t i = b; i < e; ++i) {
				s.packed[i] = f.packed(i);
				s.ply[i] = f.ply(i);
				require_valid_packed(s.packed[i], i);
				describe(s.packed[i], s.ply[i], pos, s.color[i], s.checked[i], s.key[i]);
				parse_raw(f, i, s.color[i], &s.raw[s.raw_off[i]]);
			}
		});
		double t_describe = seconds();
		s.table.build(s.key);
		double t_table = seconds();
		std::ostringstream os;
		os << "\"read_s\":" << t_read - t0 << ",\"describe_s\":" << t_describe - t_read << ",\"table_s\":" << t_table - t_describe;
		f.bytes.clear(); f.bytes.shrink_to_fit();
		double t1 = seconds();
		convert_all(s, s.g_off, s.g);
		double t2 = seconds();
		drop_table(s);
		s.generation = ++g_generation_counter;
		s.applies_since_load = 0;
		st = std::move(s);
		std::ostringstream r;
		r << "{\"ok\":true,\"cmd\":\"load\",\"positions\":" << st.n << ",\"raw_moves\":" << st.raw.size()
		  << ",\"graph_moves\":" << st.g.size() << ",\"sorted\":" << (st.sorted ? "true" : "false") << "," << os.str()
		  << ",\"convert_s\":" << t2 - t1 << ",\"total_s\":" << seconds() - t0
		  << ",\"file_bytes\":" << st.file_bytes << ",\"file_fingerprint\":\"" << petad::hex64(st.file_fingerprint) << "\"," << memory_json() << "}";
		return r.str();
	}
}

// 完成snapshotを受け取り、旧stateとの差分だけを作り直す。旧stateは成功するまで変更しない。
static string cmd_apply(const string& path, bool incremental) {
	double t0 = seconds();
	g_pending = {};
	Solution previous;
	if (incremental && sol.valid && sol.solver == "incremental") {
		check_solution("reuse");
		previous = std::move(sol);
	}
	sol = Solution(); // 失敗しても前の世代のsolve結果を残さない
	if (!st.n) throw std::runtime_error("apply requires a loaded state");
	if (!st.sorted) throw std::runtime_error("apply requires the loaded snapshot to be strictly sorted; use load");
	YbbFile f(path);
	if (!f.n) throw std::runtime_error("snapshot has no positions");
	if (!f.strictly_sorted()) throw std::runtime_error("apply requires a strictly sorted snapshot; use load");
	f.total_moves(); // 確保の前に、手数の申告がファイルの大きさに収まることを確かめる
	const u64 file_bytes = f.bytes.size();
	const u64 file_fingerprint = petad::chunked_fingerprint(f.bytes.data(), f.bytes.size(), ParallelRun());
	double t_read = seconds();

	// 1. PackedSfenの昇順で突き合わせる。
	enum : u8 { UNCHANGED, MODIFIED, ADDED };
	vector<u8> status(f.n);
	vector<u32> old_of(f.n, NONE), new_of(st.n, NONE);
	{
		u64 j = 0;
		for (u64 i = 0; i < f.n; ++i) {
			PackedSfen p = f.packed(i);
			while (j < st.n && less_packed(st.packed[j], p)) ++j;
			if (j < st.n && same_packed(st.packed[j], p)) { old_of[i] = u32(j); new_of[j] = u32(i); ++j; }
		}
	}
	State s;
	s.source = path;
	s.sorted = true;
	s.file_bytes = file_bytes;
	s.file_fingerprint = file_fingerprint;
	s.n = f.n;
	s.packed.resize(s.n); s.ply.resize(s.n); s.color.resize(s.n); s.checked.resize(s.n); s.key.resize(s.n);
	s.raw_off.assign(s.n + 1, 0);
	for (u64 i = 0; i < s.n; ++i) s.raw_off[i + 1] = s.raw_off[i] + f.count(i);
	s.raw.resize(s.raw_off[s.n]);
	parallel_for(s.n, 4096, [&](size_t b, size_t e) {
		Position pos;
		for (size_t i = b; i < e; ++i) {
			s.packed[i] = f.packed(i);
			s.ply[i] = f.ply(i);
			u32 j = old_of[i];
			if (j != NONE) {
				s.color[i] = st.color[j]; s.checked[i] = st.checked[j]; s.key[i] = st.key[j];
			} else {
				require_valid_packed(s.packed[i], i);
				describe(s.packed[i], s.ply[i], pos, s.color[i], s.checked[i], s.key[i]);
			}
			parse_raw(f, i, s.color[i], &s.raw[s.raw_off[i]]);
			if (j == NONE) status[i] = ADDED;
			else {
				bool same = s.ply[i] == st.ply[j] && f.count(i) == st.raw_off[j + 1] - st.raw_off[j]
					&& std::equal(s.raw.begin() + s.raw_off[i], s.raw.begin() + s.raw_off[i + 1], st.raw.begin() + st.raw_off[j]);
				status[i] = same ? UNCHANGED : MODIFIED;
			}
		}
	});
	vector<u8>().swap(f.bytes);
	s.table.build(s.key);
	double t_merge = seconds();

	// 2. 作り直す局面: 追加・変更、追加局面の親、削除局面の(残る)親。親は最終の局面集合で引く。
	vector<u32> added, deleted, dirty;
	u64 modified = 0;
	for (u64 i = 0; i < s.n; ++i) {
		if (status[i] == ADDED) added.push_back(u32(i));
		if (status[i] != UNCHANGED) dirty.push_back(u32(i));
		modified += status[i] == MODIFIED;
	}
	for (u64 j = 0; j < st.n; ++j) if (new_of[j] == NONE) deleted.push_back(u32(j));
	vector<vector<u32>> parents(added.size() + deleted.size());
	parallel_for(parents.size(), 64, [&](size_t b, size_t e) {
		Position pos;
		for (size_t k = b; k < e; ++k) {
			if (k < added.size()) { u32 i = added[k]; retro_parents(s.packed[i], s.ply[i], s.color[i], s, pos, parents[k]); }
			else { u32 j = deleted[k - added.size()]; retro_parents(st.packed[j], st.ply[j], st.color[j], s, pos, parents[k]); }
		}
	});
	for (auto& p : parents) dirty.insert(dirty.end(), p.begin(), p.end());
	std::sort(dirty.begin(), dirty.end());
	dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
	double t_retro = seconds();

	// 3. dirtyだけconvertし、他は旧グラフの辺を新番号へ移す。削除局面への辺が残っていたら親の見落としなので失敗。
	auto fresh = convert_many(s, dirty);
	double t_convert = seconds();
	vector<u32> dirty_slot(s.n, NONE);
	for (u32 k = 0; k < dirty.size(); ++k) dirty_slot[dirty[k]] = k;
	s.g_off.assign(s.n + 1, 0);
	for (u64 i = 0; i < s.n; ++i) {
		u32 k = dirty_slot[i];
		s.g_off[i + 1] = s.g_off[i] + (k != NONE ? fresh[k].size() : st.g_off[old_of[i] + 1] - st.g_off[old_of[i]]);
	}
	s.g.resize(s.g_off[s.n]);
	std::atomic<u64> missed{0};
	parallel_for(s.n, 1 << 16, [&](size_t b, size_t e) {
		for (size_t i = b; i < e; ++i) {
			u32 k = dirty_slot[i];
			if (k != NONE) { std::copy(fresh[k].begin(), fresh[k].end(), s.g.begin() + s.g_off[i]); continue; }
			u64 o = st.g_off[old_of[i]];
			for (u64 t = 0; t < s.g_off[i + 1] - s.g_off[i]; ++t) {
				GMove m = st.g[o + t];
				if (!m.leaf) {
					u32 next = new_of[m.data];
					if (next == NONE) { ++missed; continue; }
					m.data = next;
				}
				s.g[s.g_off[i] + t] = m;
			}
		}
	});
	if (missed) throw std::runtime_error("retro parent search missed " + std::to_string(missed.load()) + " edges to deleted positions; state unchanged, use load");
	double t_graph = seconds();
	// 任意の全量監査(PETAD_AUDIT_EVERY=N)。N 回に1回、差分で作ったグラフを全局面の作り直しと突き合わせる。
	// 食い違えば apply を失敗させる(旧 state は変えない)。既定は行わない(verify-graph を別に呼べる)。
	bool audited = false;
	if (g_audit_every && (st.applies_since_load + 1) % g_audit_every == 0) {
		const GraphMismatch bad = compare_with_full_convert(s);
		if (bad.positions) throw std::runtime_error("apply audit: incremental graph differs from a full rebuild at " + std::to_string(bad.positions)
			+ " positions (first " + std::to_string(bad.first) + "); state unchanged, use load");
		audited = true;
	}
	double t_audit = seconds();
	drop_table(s);
	s.generation = ++g_generation_counter;
	s.applies_since_load = st.applies_since_load + 1;
	st = std::move(s);
	if (previous.valid) {
		for (Index p : dirty) old_of[p] = NONE;
		g_pending = {std::move(previous), std::move(old_of)};
	}
	std::ostringstream r;
	r << "{\"ok\":true,\"cmd\":\"apply\",\"positions\":" << st.n << ",\"added\":" << added.size() << ",\"deleted\":" << deleted.size()
	  << ",\"modified\":" << modified << ",\"reconverted\":" << dirty.size() << ",\"graph_moves\":" << st.g.size()
	  << ",\"read_s\":" << t_read - t0 << ",\"merge_s\":" << t_merge - t_read << ",\"retro_s\":" << t_retro - t_merge
	  << ",\"convert_s\":" << t_convert - t_retro << ",\"graph_s\":" << t_graph - t_convert << ",\"total_s\":" << seconds() - t0
	  << ",\"applies_since_load\":" << st.applies_since_load << ",\"audited\":" << (audited ? "true" : "false") << ",\"audit_s\":" << t_audit - t_graph
	  << ",\"file_bytes\":" << st.file_bytes << ",\"file_fingerprint\":\"" << petad::hex64(st.file_fingerprint) << "\"," << memory_json() << "}";
	return r.str();
}

static petad::GraphData graph_data(const State& s) {
	return petad::GraphData{s.n, s.g_off.data(), s.g.data(), s.checked.data()};
}

// solve の方式。GUI は指定しないので、本番はビルド時の既定(PETAD_DEFAULT_SOLVER。無指定なら Ref)で解く。
//   ref    : 初回コミットの petad.cpp(本番で動いていた 2026-11-04 版)と同じ手順(upstream の solver を改変せずに使う)
//   safe   : ref から、必ず通る certify を1回省いたもの(docs/analysis/fable-r2-synthesis.md §2.5 案1)
//   fast   : 高速版 solver(src/petad_fast_solver.h)。検査なしで結果を使う。本番の既定にはしない。
//   checked: ref で解いて、書き出しには ref の結果だけを使う。そのあと高速版を別プロセスで走らせて全要素を突き合わせ、
//            結果を応答の fast_check と世代ごとの記録に残す。高速版の食い違い・失敗・異常終了・時間切れは solve の失敗にしない
//            (ref の結果はそのまま書き出せる)。ref が失敗したら solve は失敗し、何も書き出せない。
//   incremental: apply 前の解があれば、変更にも循環にも到達しない部分の解を再利用し、残りを Fast で解く（実験用）。
enum class SolveMode { Ref, Safe, Fast, Checked, Incremental };
#ifndef PETAD_DEFAULT_SOLVER
#define PETAD_DEFAULT_SOLVER Ref
#endif
static SolveMode g_solve_mode = SolveMode::PETAD_DEFAULT_SOLVER;
static const char* mode_name(SolveMode m) {
	if (m == SolveMode::Incremental) return "incremental";
	return m == SolveMode::Ref ? "ref" : m == SolveMode::Safe ? "safe" : m == SolveMode::Fast ? "fast" : "checked";
}

static petad::OutputArrays solution_arrays(const Solution& s);
static void run_solve(SolveMode mode, const petad::PetaGraph& graph, petad::SolveOutput& out,
                      const PendingSolve& pending, petad::IncrementalStats& stats) {
	switch (mode) {
	case SolveMode::Ref: case SolveMode::Checked: petad::solve_reference<Book::PetaRetrograde::Solver>(graph, out); return;
	case SolveMode::Safe: petad::solve_safe<Book::PetaRetrograde::Solver>(graph, out); return;
	case SolveMode::Fast: petad_fast::solve(graph, out); return;
	case SolveMode::Incremental:
		petad::solve_incremental(graph, pending.old_of, solution_arrays(pending.previous), out, stats,
			[](const petad::PetaGraph& g, petad::SolveOutput& o) { petad_fast::solve(g, o); });
		return;
	}
}

// ---------------------------------------------------------------- checked 方式の設定と記録

struct CheckedConfig {
	double timeout_fixed_s = 0;     // 0 より大きければこの秒数で打ち切る(PETAD_FAST_TIMEOUT_S / fast-timeout)
	double timeout_min_s = 180;     // 自動のときの下限
	double timeout_factor = 3;      // 自動のとき: ref の solve 時間のこの倍
	bool memory_limit_auto = true;  // 子のメモリ上限を自動で決める(共有するグラフの3倍 + 512MB)
	u64 memory_limit_bytes = 0;     // memory_limit_auto でないときの上限。PETAD_FAST_MEM_LIMIT_MB / fast-memory-limit(0 なら上限なし。明示したときだけ)
	// solve 1回(ref + 高速版の検査 + 記録)に使ってよい時間。GUI は1命令の応答を 1,800 秒までしか待たないので、それより短くしておく。
	// ref が終わった時点の残り時間で高速版の制限時間を決め、足りなければ検査をしない(ref の結果はそのまま返す)。0 なら枠なし。
	double solve_budget_s = 1500;   // PETAD_SOLVE_BUDGET_S / solve-budget
	double budget_reserve_s = 60;   // 子の強制終了・突き合わせ・記録のために残しておく時間
	double min_check_s = 30;        // 高速版に与えられる時間がこれより短ければ、検査をしない
	u64 breaker_threshold = 2;      // 子の異常(異常終了・時間切れ・メモリ不足・起動失敗)がこの回数続いたら検査を休む(PETAD_FAST_BREAKER。0 なら休まない)
	u64 retry_every = 12;           // 休んでいる間、この世代数ごとに1回だけ試す(PETAD_FAST_RETRY_EVERY。0 なら再起動まで試さない)
	u64 max_mismatch_reports = 50;  // 食い違いの詳細ファイルの上限(PETAD_MAX_MISMATCH_REPORTS)
	u64 max_graph_dumps = 2;        // 再現用のグラフ書き出しの上限(PETAD_MAX_GRAPH_DUMPS。1個が本番規模で約1.7GB)
	bool test_hooks = false;        // PETAD_ENABLE_TEST_HOOKS=1 のときだけ試験用の命令を受け付ける
	string test_fault;              // test-fast-fault で指定した故障(test_hooks のときだけ使う)
	bool test_trust_job = false;    // PETAD_TEST_TRUST_JOB=1(test_hooks のときだけ): Job の設定の読み戻しを省く。wine での試験専用
	bool test_ref_fault = false;    // test-ref-fault on: solve 本体(ref)を失敗させる(test_hooks のときだけ使う)
	bool test_ledger_fault = false; // test-ledger-fault on: 記録の準備で例外を投げさせる(test_hooks のときだけ使う)
};
struct CheckedRuntime {
	u64 solve_seq = 0;              // このプロセスでの checked solve の通し番号
	u64 consecutive_failures = 0;   // 子の異常が続いている回数
	bool breaker_open = false;      // 検査を休んでいるか
	u64 skipped_since_open = 0;
	string started_utc;
};
static CheckedConfig g_cfg;
static vector<string> g_config_warnings; // 起動時に読めなかった環境変数(既定値で動かす。config と ready の応答に載せる)
static CheckedRuntime g_checked;
static petad::ledger::Ledger g_ledger;

static string build_json() {
	std::ostringstream o;
	o << "{\"version\":" << json_string(PETAD_VERSION) << ",\"git\":" << json_string(PETAD_GIT_COMMIT) << ",\"git_state\":" << json_string(PETAD_GIT_DIRTY)
	  << ",\"source_sha256\":" << json_string(PETAD_SOURCE_SHA256) << ",\"fast_solver\":" << json_string(PETAD_FAST_SOLVER_ID)
	  << ",\"fast_solver_sha256\":" << json_string(PETAD_FAST_SOLVER_SHA256) << ",\"upstream\":" << json_string(PETAD_UPSTREAM_COMMIT)
	  << ",\"compiler\":" << json_string(petad::compiler_string()) << ",\"platform\":" << json_string(petad::platform_string())
	  << ",\"default_solver\":" << json_string(mode_name(SolveMode::PETAD_DEFAULT_SOLVER)) << "}";
	return o.str();
}

static string snapshot_json(u64 graph_fp, u64 internal_edges) {
	std::ostringstream o;
	o << "{\"source\":" << json_string(st.source) << ",\"file_bytes\":" << st.file_bytes << ",\"file_fingerprint\":\"" << petad::hex64(st.file_fingerprint)
	  << "\",\"positions\":" << st.n << ",\"edges\":" << st.g.size() << ",\"internal_edges\":" << internal_edges
	  << ",\"graph_fingerprint\":\"" << petad::hex64(graph_fp) << "\",\"generation\":" << st.generation << ",\"applies_since_load\":" << st.applies_since_load << "}";
	return o.str();
}

static petad::OutputArrays solution_arrays(const Solution& s) {
	petad::OutputArrays a;
	a.selected = s.selected.data(); a.keep_ties = s.keep_ties.data(); a.vd_value = s.vd_value.data(); a.vd_depth = s.vd_depth.data();
	a.sizes[petad::FIELD_SELECTED] = s.selected.size(); a.sizes[petad::FIELD_KEEP_TIES] = s.keep_ties.size();
	a.sizes[petad::FIELD_VD_VALUE] = s.vd_value.size(); a.sizes[petad::FIELD_VD_DEPTH] = s.vd_depth.size();
	return a;
}

static string values_json(const petad::OutputValues& v) {
	return "{\"selected\":" + std::to_string(v.selected) + ",\"keep_ties\":" + std::to_string(int(v.keep_ties))
		+ ",\"vd_value\":" + std::to_string(int(v.vd_value)) + ",\"vd_depth\":" + std::to_string(int(v.vd_depth)) + "}";
}

static string compact_utc() {
	string s = sys::utc_now_iso(), r;
	for (char c : s) if (c != '-' && c != ':') r += c;
	return r;
}

// 食い違いの詳細を1ファイルに書く(件数と、決まった数までの代表例)。書いたファイル名を返す。書かなければ空で、note に理由。
static string write_mismatch_report(const petad::fastcheck::Result& res, u64 graph_fp, u64 internal_edges, const string& graph_dump, string& note) {
	constexpr size_t MAX_MOVES = 64;
	if (g_ledger.count_files("mismatch-", ".json") >= g_cfg.max_mismatch_reports) { note = "mismatch report limit reached; details not written"; return string(); }
	const petad::OutputDiff& d = res.diff;
	std::ostringstream o;
	o << "{\"schema\":1,\"kind\":\"petad_fast_mismatch\",\"time_utc\":\"" << sys::utc_now_iso() << "\",\"build\":" << build_json()
	  << ",\"label\":" << json_string(g_ledger.label()) << ",\"snapshot\":" << snapshot_json(graph_fp, internal_edges)
	  << ",\"summary\":" << json_string(res.detail)
	  << ",\"totals\":{\"positions\":" << d.expected_positions << ",\"compared_positions\":" << d.compared_positions << ",\"mismatched_positions\":" << d.mismatched_positions
	  << ",\"size_mismatch\":" << (d.size_mismatch ? "true" : "false") << ",\"by_field\":{";
	for (int f = 0; f < petad::FIELD_COUNT; ++f) o << (f ? "," : "") << "\"" << petad::output_field_name(f) << "\":" << d.field_mismatches[f];
	o << "},\"first_mismatch\":" << (d.first_mismatch == petad::OutputDiff::NO_POSITION ? string("null") : std::to_string(d.first_mismatch)) << ",\"first_by_field\":{";
	for (int f = 0; f < petad::FIELD_COUNT; ++f)
		o << (f ? "," : "") << "\"" << petad::output_field_name(f) << "\":" << (d.first_by_field[f] == petad::OutputDiff::NO_POSITION ? string("null") : std::to_string(d.first_by_field[f]));
	o << "},\"sizes_ref\":[" << d.sizes_a[0] << "," << d.sizes_a[1] << "," << d.sizes_a[2] << "," << d.sizes_a[3]
	  << "],\"sizes_fast\":[" << d.sizes_b[0] << "," << d.sizes_b[1] << "," << d.sizes_b[2] << "," << d.sizes_b[3] << "]}"
	  << ",\"examples_note\":\"moves are those of the solver graph (position normalized to black to move); usi is the move in the real position\",\"examples\":[";
	bool first = true;
	for (const auto& e : d.examples) {
		if (e.position >= st.n) continue;
		const u64 i = e.position;
		o << (first ? "" : ",") << "{\"position\":" << i << ",\"sfen\":" << json_string(record_sfen(st.packed[i], st.ply[i])) << ",\"packed_sfen_hex\":\"";
		first = false;
		static const char hex[] = "0123456789abcdef";
		for (int b = 0; b < 32; ++b) o << hex[st.packed[i].data[b] >> 4] << hex[st.packed[i].data[b] & 15];
		o << "\",\"ply\":" << st.ply[i] << ",\"side_to_move\":\"" << (st.color[i] == WHITE ? "w" : "b") << "\",\"checked\":" << (st.checked[i] ? "true" : "false") << ",\"fields\":[";
		bool ff = true;
		for (int f = 0; f < petad::FIELD_COUNT; ++f) if (e.fields & (1u << f)) { o << (ff ? "" : ",") << "\"" << petad::output_field_name(f) << "\""; ff = false; }
		o << "],\"ref\":" << values_json(e.a) << ",\"fast\":" << values_json(e.b);
		const u64 degree = st.g_off[i + 1] - st.g_off[i];
		o << ",\"move_count\":" << degree << ",\"moves\":[";
		for (u64 j = 0; j < degree && j < MAX_MOVES; ++j) {
			const GMove& m = st.g[st.g_off[i] + j];
			const Move16 real = st.color[i] == WHITE ? flip_move(Move16(m.move)) : Move16(m.move);
			o << (j ? "," : "") << "{\"index\":" << j << ",\"move16\":" << m.move << ",\"usi\":" << json_string(to_usi_string(real));
			if (m.leaf) o << ",\"leaf\":true,\"value\":" << m.value();
			else {
				o << ",\"leaf\":false,\"child\":" << m.data;
				if (m.data < sol.vd_value.size()) o << ",\"child_ref_vd_value\":" << sol.vd_value[m.data] << ",\"child_ref_vd_depth\":" << sol.vd_depth[m.data];
			}
			o << "}";
		}
		o << "]}";
	}
	o << "],\"graph_dump\":" << (graph_dump.empty() ? string("null") : json_string(graph_dump))
	  << ",\"reproduce\":\"petad --replay-graph <graph_dump> (runs ref and fast on the dumped graph and compares)\"}\n";
	const string name = "mismatch-" + compact_utc() + "-g" + std::to_string(st.generation) + "-" + petad::hex64(graph_fp) + ".json";
	const string path = g_ledger.file_in_dir(name), tmp = path + ".tmp";
	const string body = o.str();
	FILE* f = sys::open_file(tmp, "wb");
	if (!f) { note = "cannot create " + tmp; return string(); }
	const bool ok = fwrite(body.data(), 1, body.size(), f) == body.size() && sys::flush_to_disk(f);
	const bool closed = fclose(f) == 0;
	string error;
	if (!ok || !closed || !sys::rename_noreplace(tmp, path, error)) {
		std::error_code ec;
		std::filesystem::remove(std::filesystem::path(tmp), ec);
		note = "cannot write mismatch report: " + (error.empty() ? string("write error") : error);
		return string();
	}
	return name;
}

// 再現用にグラフを書き出す(上限と空き容量を確かめる)。書いたファイル名を返す。
// time_left が 0 以上なら、その秒数のうちに書き終わらなければやめる(solve の時間枠を超えないため)。負なら時間の制限なし。
static string dump_graph_for_reproduction(const petad::GraphData& gd, u64 graph_fp, double time_left, string& note) {
	const string name = "graph-" + petad::hex64(graph_fp) + ".bin";
	const string path = g_ledger.file_in_dir(name);
	std::error_code ec;
	if (std::filesystem::exists(std::filesystem::path(path), ec)) return name; // 同じグラフは既に書いてある
	if (g_ledger.count_files("graph-", ".bin") >= g_cfg.max_graph_dumps) { note = "graph dump limit reached; graph not written"; return string(); }
	const u64 need = petad::graph_dump_bytes(gd);
	const u64 free_bytes = sys::free_disk_bytes(g_ledger.dir());
	if (free_bytes < need * 2 + (u64(1) << 30)) { note = "not enough free disk space for a graph dump (" + std::to_string(need >> 20) + " MB needed with margin)"; return string(); }
	if (time_left >= 0 && time_left < 5 + double(need) / double(u64(32) << 20)) {
		note = "graph dump skipped: not enough time left in the solve budget";
		return string();
	}
	petad::write_graph_dump(path, gd, graph_fp, time_left >= 0 ? sys::monotonic_seconds() + time_left : 0);
	return name;
}

// checked 方式の後半。ref の結果(sol)は確定済み。ここで起きた失敗は solve の失敗にしない。
// 返すのは応答に足す `,"fast_check":{...}`。
// cmd_t0 は solve 命令を受け取った時刻(seconds())。時間枠はそこから数える。
static string run_fast_check(const petad::GraphData& gd, u64 graph_fp, u64 internal_edges, double ref_solve_s, double ref_total_s, double cmd_t0) noexcept {
	namespace fc = petad::fastcheck;
	string status = "setup_failed", detail, report, graph_dump, ledger_error, notes, skip_reason;
	fc::Result res;
	double timeout_s = 0, timeout_wanted_s = 0;
	u64 memory_limit = 0;
	bool ran = false, ledger_ok = false, budget_limited = false;
	const double t0 = seconds();
	const double elapsed_before_check_s = t0 - cmd_t0;
	const u64 n = gd.n, edges = gd.g_off[gd.n];
	try {
		++g_checked.solve_seq;
		bool skip = false;
		if (g_checked.breaker_open) {
			++g_checked.skipped_since_open;
			skip = !(g_cfg.retry_every && g_checked.skipped_since_open % g_cfg.retry_every == 0);
		}
		// 高速版に与える時間。solve 全体の時間枠に収まるように、ref までに使った時間を引いて決める。
		timeout_wanted_s = g_cfg.timeout_fixed_s > 0 ? g_cfg.timeout_fixed_s : std::max(g_cfg.timeout_min_s, g_cfg.timeout_factor * ref_solve_s);
		const double budget_left = g_cfg.solve_budget_s > 0 ? g_cfg.solve_budget_s - g_cfg.budget_reserve_s - elapsed_before_check_s : -1;
		if (skip) {
			status = "skipped";
			skip_reason = "breaker";
			detail = "fast check is paused after " + std::to_string(g_checked.consecutive_failures) + " consecutive worker failures"
				+ (g_cfg.retry_every ? "; it is retried every " + std::to_string(g_cfg.retry_every) + " generations" : string("; restart or `fast-check reset` to resume"));
		} else if (g_cfg.solve_budget_s > 0 && budget_left < g_cfg.min_check_s) {
			// ref だけで時間枠をほぼ使い切った。高速版は走らせない(検証していない世代として記録する)。子の異常には数えない。
			status = "skipped";
			skip_reason = "time_budget";
			detail = "fast check was not run: " + std::to_string((long long)elapsed_before_check_s) + " s of the " + std::to_string((long long)g_cfg.solve_budget_s)
				+ " s solve budget were already used when ref finished";
		} else {
			fc::Options opt;
			timeout_s = timeout_wanted_s;
			if (g_cfg.solve_budget_s > 0) {
				if (budget_left < timeout_s) { timeout_s = budget_left; budget_limited = true; }
				opt.deadline = sys::monotonic_seconds() + budget_left;
			}
			memory_limit = g_cfg.memory_limit_auto ? fc::in_layout(n, edges).total * 3 + (u64(512) << 20) : g_cfg.memory_limit_bytes;
			opt.timeout_s = timeout_s;
			opt.memory_limit = memory_limit;
			if (g_cfg.test_hooks) { opt.fault = g_cfg.test_fault; opt.test_trust_unverified_limits = g_cfg.test_trust_job; }
			res = fc::run_isolated(gd, solution_arrays(sol), opt);
			ran = true;
			status = fc::status_name(res.status);
			detail = res.detail;
			if (res.timeout_used_s > 0 || res.status == fc::Status::Timeout) timeout_s = res.timeout_used_s;
			budget_limited = budget_limited || res.deadline_limited;
			const bool worker_failure = res.status == fc::Status::Crash || res.status == fc::Status::Timeout
				|| res.status == fc::Status::OutOfMemory || res.status == fc::Status::SetupFailed;
			if (worker_failure) {
				++g_checked.consecutive_failures;
				if (g_cfg.breaker_threshold && g_checked.consecutive_failures >= g_cfg.breaker_threshold && !g_checked.breaker_open) {
					g_checked.breaker_open = true;
					g_checked.skipped_since_open = 0;
				}
			} else {
				g_checked.consecutive_failures = 0;
				g_checked.breaker_open = false;
				g_checked.skipped_since_open = 0;
			}
		}
	} catch (const std::exception& e) { status = "setup_failed"; detail = string("fast check failed to run: ") + e.what(); }
	catch (...) { status = "setup_failed"; detail = "fast check failed to run: unknown exception"; }

	// 記録。失敗しても solve は成功のまま(応答に載せる)。この関数は noexcept なので、ここから先も例外を外へ出さない
	// (記録先のパスの変換や文字列の確保が例外を投げても、ref の結果と solve の成功は変えない)。
	string prepare_error;
	bool ledger_ready = false;
	try {
		if (g_cfg.test_hooks && g_cfg.test_ledger_fault) throw std::runtime_error("injected ledger failure (test hook)");
		ledger_ready = g_ledger.enabled() && g_ledger.prepare(prepare_error);
	}
	catch (const std::exception& e) { ledger_ready = false; try { prepare_error = string("cannot prepare the ledger: ") + e.what(); } catch (...) {} }
	catch (...) { ledger_ready = false; }
	try {
		if (ledger_ready && ran && res.status != fc::Status::Identical && res.status != fc::Status::SetupFailed) {
			string note;
			const double time_left = g_cfg.solve_budget_s > 0 ? std::max(0.0, g_cfg.solve_budget_s - (seconds() - cmd_t0)) : -1;
			try { graph_dump = dump_graph_for_reproduction(gd, graph_fp, time_left, note); }
			catch (const std::exception& e) { note = string("graph dump failed: ") + e.what(); }
			if (!note.empty()) notes += (notes.empty() ? "" : "; ") + note;
		}
		if (ledger_ready && ran && res.status == fc::Status::Mismatch) {
			string note;
			report = write_mismatch_report(res, graph_fp, internal_edges, graph_dump, note);
			if (!note.empty()) notes += (notes.empty() ? "" : "; ") + note;
		}
	} catch (const std::exception& e) { notes += (notes.empty() ? "" : "; ") + string("report failed: ") + e.what(); }
	catch (...) { notes += (notes.empty() ? "" : "; ") + string("report failed"); }

	const bool identical = ran && res.identical(), verified = ran && res.verified();
	g_ledger.session.record(status, n, edges); // 文字列の比較と加算だけ(例外を投げない)
	g_ledger.cumulative.record(status, n, edges);
	const double total_s = seconds() - t0;
	try {
	const sys::MemoryInfo mem = sys::memory_info();
	std::ostringstream mm; // 食い違いの件数(応答と記録で共通)
	mm << "\"compared_positions\":" << res.diff.compared_positions << ",\"mismatched_positions\":" << res.diff.mismatched_positions
	   << ",\"size_mismatch\":" << (res.diff.size_mismatch ? "true" : "false") << ",\"mismatch_by_field\":{";
	for (int f = 0; f < petad::FIELD_COUNT; ++f) mm << (f ? "," : "") << "\"" << petad::output_field_name(f) << "\":" << res.diff.field_mismatches[f];
	mm << "},\"first_mismatch\":" << (res.diff.first_mismatch == petad::OutputDiff::NO_POSITION ? string("null") : std::to_string(res.diff.first_mismatch));
	std::ostringstream wk;
	wk << "{\"wall_s\":" << res.worker_wall_s << ",\"graph_s\":" << res.worker_graph_s << ",\"solve_s\":" << res.worker_solve_s
	   << ",\"peak_memory\":" << res.worker_peak_memory << ",\"exit_code\":" << res.exit_code << ",\"memory_limited\":" << (res.memory_limited ? "true" : "false")
	   << ",\"started\":" << (res.worker_started ? "true" : "false") << ",\"contained\":" << (res.contained ? "true" : "false") << "}";
	std::ostringstream bd; // 時間枠(応答と記録で共通)
	bd << "\"skip_reason\":" << (skip_reason.empty() ? string("null") : json_string(skip_reason)) << ",\"timeout_wanted_s\":" << timeout_wanted_s
	   << ",\"budget_s\":" << g_cfg.solve_budget_s << ",\"budget_reserve_s\":" << g_cfg.budget_reserve_s
	   << ",\"budget_limited\":" << (budget_limited ? "true" : "false") << ",\"elapsed_before_check_s\":" << elapsed_before_check_s;
	try {
		if (ledger_ready) {
			std::ostringstream l;
			l << "{\"schema\":1,\"time_utc\":\"" << sys::utc_now_iso() << "\",\"label\":" << json_string(g_ledger.label())
			  << ",\"fast_solver\":" << json_string(g_ledger.fast_id())
			  << ",\"daemon\":{\"pid\":" << sys::process_id() << ",\"started_utc\":\"" << g_checked.started_utc << "\",\"seq\":" << g_checked.solve_seq << "}"
			  << ",\"build\":" << build_json() << ",\"snapshot\":" << snapshot_json(graph_fp, internal_edges)
			  << ",\"ref\":{\"ok\":true,\"solve_s\":" << ref_solve_s << ",\"total_s\":" << ref_total_s << ",\"output_fingerprint\":\"" << petad::hex64(sol.output_fingerprint) << "\"}"
			  << ",\"fast\":{\"status\":\"" << status << "\",\"identical\":" << (identical ? "true" : "false") << ",\"verified\":" << (verified ? "true" : "false")
			  << ",\"total_s\":" << total_s << ",\"timeout_s\":" << timeout_s << ",\"memory_limit\":" << memory_limit << "," << bd.str() << "," << mm.str()
			  << ",\"output_fingerprint\":" << (res.has_fast_fingerprint ? "\"" + petad::hex64(res.fast_fingerprint) + "\"" : string("null"))
			  << ",\"worker\":" << wk.str() << ",\"copy_s\":" << res.copy_s << ",\"compare_s\":" << res.compare_s << ",\"shared_bytes\":" << res.shared_bytes
			  << ",\"detail\":" << json_string(detail.substr(0, 600)) << ",\"report\":" << (report.empty() ? string("null") : json_string(report))
			  << ",\"graph_dump\":" << (graph_dump.empty() ? string("null") : json_string(graph_dump)) << ",\"notes\":" << json_string(notes.substr(0, 300))
			  << ",\"breaker_open\":" << (g_checked.breaker_open ? "true" : "false") << ",\"consecutive_failures\":" << g_checked.consecutive_failures << "}"
			  << ",\"memory\":{\"private_bytes\":" << mem.private_bytes << ",\"peak_commit\":" << mem.peak_commit << ",\"peak_working_set\":" << mem.peak_working_set << "}"
			  << ",\"cumulative\":" << g_ledger.cumulative.json() << "}";
			ledger_ok = g_ledger.append(l.str(), ledger_error);
		} else ledger_error = g_ledger.enabled() ? (prepare_error.empty() ? string("cannot prepare the ledger") : prepare_error) : string("ledger is disabled");
	} catch (const std::exception& e) { ledger_ok = false; ledger_error = e.what(); }
	catch (...) { ledger_ok = false; ledger_error = "unknown exception"; }

	{
		string ledger_path; // パスを文字列にできなければ空のまま(応答は返す)
		try { if (g_ledger.enabled()) ledger_path = g_ledger.path(); } catch (...) {}
		std::ostringstream j;
		j << ",\"fast_check\":{\"identical\":" << (identical ? "true" : "false") << ",\"status\":\"" << status << "\",\"verified\":" << (verified ? "true" : "false")
		  << ",\"total_s\":" << total_s << ",\"positions\":" << n << "," << mm.str();
		if (!identical) j << ",\"diff\":" << json_string(detail.substr(0, 600));
		j << ",\"timeout_s\":" << timeout_s << ",\"memory_limit\":" << memory_limit << "," << bd.str() << ",\"worker\":" << wk.str()
		  << ",\"copy_s\":" << res.copy_s << ",\"compare_s\":" << res.compare_s << ",\"shared_bytes\":" << res.shared_bytes
		  << ",\"breaker_open\":" << (g_checked.breaker_open ? "true" : "false") << ",\"consecutive_failures\":" << g_checked.consecutive_failures
		  << ",\"report\":" << (report.empty() ? string("null") : json_string(report)) << ",\"graph_dump\":" << (graph_dump.empty() ? string("null") : json_string(graph_dump))
		  << ",\"notes\":" << json_string(notes.substr(0, 300))
		  << ",\"ledger\":{\"ok\":" << (ledger_ok ? "true" : "false") << ",\"path\":" << json_string(ledger_path)
		  << ",\"error\":" << json_string(ledger_ok ? string() : ledger_error) << "}"
		  << ",\"cumulative\":" << g_ledger.cumulative.json() << ",\"session\":" << g_ledger.session.json() << "}";
		return j.str();
	}
	} catch (...) {}
	// 応答を組み立てられなかった(メモリ不足など)。判定だけの短い応答にする。記録は書けていないものとして返す。
	try {
		return string(",\"fast_check\":{\"identical\":") + (identical ? "true" : "false") + ",\"status\":\"" + status + "\",\"verified\":" + (verified ? "true" : "false")
			+ ",\"positions\":" + std::to_string(n) + ",\"diff\":\"cannot format the fast check result\",\"ledger\":{\"ok\":false,\"path\":\"\",\"error\":\"cannot format the fast check result\"}}";
	} catch (...) {}
	try { return string(",\"fast_check\":{\"identical\":false,\"status\":\"setup_failed\",\"verified\":false,\"diff\":\"cannot format the fast check result\"}"); }
	catch (...) { return string(); }
}

// ref が失敗した世代も記録に残す(高速版は走らせない)。失敗しても何もしない。
static void record_ref_failure(u64 graph_fp, u64 internal_edges, const string& error) noexcept {
	try {
		++g_checked.solve_seq;
		string e;
		const bool ready = g_ledger.enabled() && g_ledger.prepare(e); // 先に累積を引き継いでから数える
		g_ledger.session.record("ref_failed", st.n, st.g.size());
		g_ledger.cumulative.record("ref_failed", st.n, st.g.size());
		if (!ready) return;
		std::ostringstream l;
		l << "{\"schema\":1,\"time_utc\":\"" << sys::utc_now_iso() << "\",\"label\":" << json_string(g_ledger.label())
		  << ",\"fast_solver\":" << json_string(g_ledger.fast_id())
		  << ",\"daemon\":{\"pid\":" << sys::process_id() << ",\"started_utc\":\"" << g_checked.started_utc << "\",\"seq\":" << g_checked.solve_seq << "}"
		  << ",\"build\":" << build_json() << ",\"snapshot\":" << snapshot_json(graph_fp, internal_edges)
		  << ",\"ref\":{\"ok\":false,\"error\":" << json_string(error.substr(0, 600)) << "}"
		  << ",\"fast\":{\"status\":\"ref_failed\",\"identical\":false,\"verified\":false}"
		  << ",\"cumulative\":" << g_ledger.cumulative.json() << "}";
		g_ledger.append(l.str(), e);
	} catch (...) {}
}

// upstream PetaShock::solve_repetition_game の移植(手順は solve_pipeline.h)。
// compare なら ref でも解き、成否・エラー文・出力配列が一致することを確かめる(検証用)。
static string cmd_solve(bool compare) {
	sol = Solution(); // 失敗したら、前の結果を書き出せないようにする
	auto pending = std::exchange(g_pending, PendingSolve{});
	petad::IncrementalStats stats;
	if (!st.n) throw std::runtime_error("solve requires a loaded state");
	if (!g_state_blocked.empty())
		throw std::runtime_error("solve refused: " + g_state_blocked + "; the state is still the previous snapshot (" + st.source + "). apply or load a snapshot successfully first");
	double t0 = seconds();
	const SolveMode mode = g_solve_mode;
	const petad::GraphData gd = graph_data(st);
	const u64 graph_fp = petad::graph_fingerprint(gd, ParallelRun());
	double t_graph = t0;
	u64 internal_edges = 0;
	petad::SolveOutput out;
	string error, compared;
	{
		petad::PetaGraph graph(gd);
		t_graph = seconds();
		internal_edges = graph.predecessors.size();
		try { run_solve(mode, graph, out, pending, stats); }
		catch (const std::exception& e) { error = e.what(); if (error.empty()) error = "solver failed"; }
		catch (...) { error = "unknown exception in solver"; }
		pending = {};
		if (g_cfg.test_hooks && g_cfg.test_ref_fault && error.empty()) { out = petad::SolveOutput(); error = "injected solver failure (test hook)"; }
		if (mode == SolveMode::Checked) {
			if (!error.empty()) {
				record_ref_failure(graph_fp, internal_edges, error);
				throw std::runtime_error(error);
			}
		} else if (compare && mode != SolveMode::Ref) {
			double tc = seconds();
			petad::SolveOutput ref;
			string ref_error;
			try { petad::solve_reference<Book::PetaRetrograde::Solver>(graph, ref); }
			catch (const std::exception& e) { ref_error = e.what(); if (ref_error.empty()) ref_error = "solver failed"; }
			catch (...) { ref_error = "unknown exception in solver"; }
			if (ref_error != error)
				throw std::runtime_error(string("solver ") + mode_name(mode) + " differs from ref: error \"" + error + "\" vs \"" + ref_error + "\"");
			if (!error.empty()) throw std::runtime_error(error);
			string diff = petad::compare_outputs(ref, out);
			if (!diff.empty()) throw std::runtime_error(string("solver ") + mode_name(mode) + " differs from ref: " + diff);
			compared = ",\"compared_with_ref\":true,\"ref_total_s\":" + std::to_string(seconds() - tc);
		} else if (!error.empty()) throw std::runtime_error(error);
	} // ここで逆辺(PetaGraph)を手放す。高速版の検査中に親が抱えるメモリを減らす。
	const u64 n = st.n;
	if (out.selected.size() != n || out.keep_ties.size() != n || out.vd_value.size() != n || out.vd_depth.size() != n)
		throw std::runtime_error("solver returned arrays of unexpected size");
	const double t_solved = seconds();
	sol.selected = std::move(out.selected);
	sol.keep_ties = std::move(out.keep_ties);
	sol.vd_value = std::move(out.vd_value);
	sol.vd_depth = std::move(out.vd_depth);
	sol.generation = st.generation;
	sol.graph_fingerprint = graph_fp;
	sol.output_fingerprint = petad::output_fingerprint(solution_arrays(sol), ParallelRun());
	sol.solver = mode == SolveMode::Checked ? "ref" : mode_name(mode);
	sol.valid = true;
	if (mode == SolveMode::Checked)
		compared = run_fast_check(gd, graph_fp, internal_edges, out.values_s + out.policy_s + out.ties_s, t_solved - t0, t0);
	std::ostringstream r;
	r << "{\"ok\":true,\"cmd\":\"solve\",\"solver\":\"" << mode_name(mode) << "\",\"source\":\"" << json_escape(st.source) << "\",\"restricted_positions\":" << out.restricted_positions
	  << ",\"core_states\":[" << out.core_states[0] << "," << out.core_states[1] << "],\"propagated_edges\":" << out.propagation_edges
	  << ",\"local_calls\":" << out.local_calls << ",\"local_edges\":" << out.local_edges << ",\"finite_depth_nodes\":" << out.finite_depth_nodes
	  << ",\"saturated_nodes\":" << n - out.finite_depth_nodes << ",\"graph_s\":" << t_graph - t0 << ",\"values_s\":" << out.values_s
	  << ",\"policy_s\":" << out.policy_s << ",\"ties_s\":" << out.ties_s << ",\"timings\":{";
	for (size_t i = 0; i < out.timings.size(); ++i) r << (i ? "," : "") << "\"" << out.timings[i].first << "\":" << out.timings[i].second;
	r << "}" << compared;
	if (mode == SolveMode::Incremental)
		r << ",\"incremental\":{\"affected_positions\":" << stats.affected << ",\"boundary_positions\":" << stats.boundary
		  << ",\"reused_positions\":" << stats.reused << ",\"select_s\":" << stats.select_s << "}";
	r << ",\"positions\":" << n << ",\"graph_moves\":" << st.g.size() << ",\"internal_moves\":" << internal_edges
	  << ",\"generation\":" << st.generation << ",\"graph_fingerprint\":\"" << petad::hex64(graph_fp) << "\",\"output_fingerprint\":\"" << petad::hex64(sol.output_fingerprint)
	  << "\",\"total_s\":" << seconds() - t0 << "," << memory_json() << "}";
	return r.str();
}

struct OutMove { u16 move; s16 value; u16 depth; };

// upstream PetaShock::make_output_moves の移植(shrinkなし)。std::sortも同じ比較関数・同じ初期順序で呼ぶ。
static void output_moves(Index index, vector<OutMove>& result) {
	result.clear();
	const auto selected = sol.selected[index];
	const int best = -sol.vd_value[index];
	const auto& chosen = st.g[st.g_off[index] + selected];
	const u16 chosen_depth = chosen.leaf ? 0 : sol.vd_depth[chosen.data];
	for (u64 j = 0; j < st.g_off[index + 1] - st.g_off[index]; ++j) {
		const auto& move = st.g[st.g_off[index] + j];
		OutMove vd = move.leaf ? OutMove{move.move, move.value(), 0} : OutMove{move.move, sol.vd_value[move.data], sol.vd_depth[move.data]};
		if (j != selected && vd.value == best && (!sol.keep_ties[index] || vd.depth != chosen_depth)) --vd.value;
		result.push_back(vd);
	}
	std::sort(result.begin(), result.end(), [](const OutMove& a, const OutMove& b) {
		if (a.value != b.value) return a.value > b.value;
		return a.value >= 0 ? a.depth < b.depth : a.depth > b.depth;
	});
}

// 書き出しや再利用の前に、solve の結果がいまの state のものであり、solve の後で変わっていないことを確かめる。
// 1つでも合わなければ結果を捨てて失敗させる(古い世代・壊れた結果を書き出さない)。
static void check_solution(const string& action) {
	if (!sol.valid) throw std::runtime_error(action + " requires solve");
	auto reject = [&](const string& why) { sol = Solution(); throw std::runtime_error("refusing to " + action + ": " + why + "; solve again"); };
	if (!st.n) reject("no state is loaded");
	if (sol.generation != st.generation) reject("the solve result belongs to another generation");
	if (sol.selected.size() != st.n || sol.keep_ties.size() != st.n || sol.vd_value.size() != st.n || sol.vd_depth.size() != st.n) reject("the solve result has an unexpected size");
	if (petad::graph_fingerprint(graph_data(st), ParallelRun()) != sol.graph_fingerprint) reject("the graph changed after solve");
	if (petad::output_fingerprint(solution_arrays(sol), ParallelRun()) != sol.output_fingerprint) reject("the solve result changed after solve");
	std::atomic<bool> bad{false};
	parallel_for(st.n, 1 << 16, [&](size_t b, size_t e) {
		for (size_t i = b; i < e; ++i) if (sol.selected[i] >= st.g_off[i + 1] - st.g_off[i]) { bad = true; return; }
	});
	if (bad) reject("the solve result selects a move that does not exist");
}

static string cmd_write(const string& path) {
	double t0 = seconds();
	check_solution("write");
	if (path.empty()) throw std::runtime_error("write requires a path");
	if (std::filesystem::exists(path)) throw std::runtime_error("output already exists: " + path);
	const string tmp = path + ".tmp";
	// 途中で失敗したら(例外を含む)、作りかけの .tmp を閉じて消す。path は最後の rename まで現れない。
	struct Pending {
		FILE* f = nullptr; string tmp; bool keep = false;
		~Pending() {
			if (f) fclose(f);
			if (!keep) { std::error_code ec; std::filesystem::remove(std::filesystem::path(tmp), ec); }
		}
	} pending;
	pending.tmp = tmp;
	pending.f = sys::open_file(tmp, "wb");
	if (!pending.f) { pending.keep = true; throw std::runtime_error("cannot create " + tmp); }
	FILE* f = pending.f;
	auto fail = [&](const char* what) { throw std::runtime_error(what); };
	const u64 index_size = YBB_HEADER_SIZE + st.n * YBB_INDEX_RECORD_SIZE;
	const u64 total_bytes = index_size + st.g.size() * 6;
	u8 header[32];
	std::memcpy(header, YBB_MAGIC, 16); put(header + 16, st.n, 8); put(header + 24, YBB_FLAG_MOVE_DEPTH, 8);
	if (fwrite(header, 1, 32, f) != 32) fail("write failed");
	constexpr u64 CH = 1 << 20;
	vector<u8> ibuf, mbuf;
	for (u64 first = 0; first < st.n; first += CH) {
		u64 last = std::min(st.n, first + CH);
		ibuf.assign((last - first) * YBB_INDEX_RECORD_SIZE, 0);
		mbuf.assign((st.g_off[last] - st.g_off[first]) * 6, 0);
		parallel_for(last - first, 8192, [&](size_t b, size_t e) {
			vector<OutMove> moves;
			for (size_t k = b; k < e; ++k) {
				Index i = Index(first + k);
				output_moves(i, moves);
				if (moves.size() > 0xffff) throw std::runtime_error("too many moves in ybb record");
				u8* p = &ibuf[k * YBB_INDEX_RECORD_SIZE];
				std::memcpy(p, st.packed[i].data, 32);
				put(p + 32, st.g_off[i] * 6, 8);
				put(p + 40, st.ply[i], 2);
				put(p + 42, moves.size(), 2);
				u8* q = &mbuf[(st.g_off[i] - st.g_off[first]) * 6];
				for (const auto& m : moves) {
					u16 m16 = st.color[i] == WHITE ? flip_move(Move16(m.move)).raw() : m.move;
					put(q, m16, 2); put(q + 2, u16(m.value), 2); put(q + 4, m.depth, 2); q += 6;
				}
			}
		});
		if (sys::seek64(f, (long long)(YBB_HEADER_SIZE + first * YBB_INDEX_RECORD_SIZE), SEEK_SET) || fwrite(ibuf.data(), 1, ibuf.size(), f) != ibuf.size()) fail("write failed");
		if (sys::seek64(f, (long long)(index_size + st.g_off[first] * 6), SEEK_SET) || fwrite(mbuf.data(), 1, mbuf.size(), f) != mbuf.size()) fail("write failed");
	}
	if (!sys::flush_to_disk(f)) fail("flush failed");
	pending.f = nullptr;
	if (fclose(f)) fail("close failed");
	// 書いた大きさを確かめてから、上書きしない rename で完成させる。
	std::error_code ec;
	const auto written = std::filesystem::file_size(std::filesystem::path(tmp), ec);
	if (ec || u64(written) != total_bytes) fail("written file has an unexpected size");
	string rename_error;
	if (!sys::rename_noreplace(tmp, path, rename_error)) throw std::runtime_error("cannot finish " + path + ": " + rename_error);
	pending.keep = true;
	std::ostringstream r;
	r << "{\"ok\":true,\"cmd\":\"write\",\"path\":\"" << json_escape(path) << "\",\"source\":\"" << json_escape(st.source) << "\",\"bytes\":" << total_bytes
	  << ",\"solver\":\"" << sol.solver << "\",\"generation\":" << st.generation << ",\"output_fingerprint\":\"" << petad::hex64(sol.output_fingerprint)
	  << "\",\"total_s\":" << seconds() - t0 << "," << memory_json() << "}";
	return r.str();
}

// verify-graph / check-retro の間だけ hash 表を持つ。例外で抜けても(表を作る途中の失敗を含む)必ず手放す。
struct TableScope {
	State& s;
	explicit TableScope(State& state) : s(state) { try { ensure_table(s); } catch (...) { drop_table(s); throw; } }
	~TableScope() { drop_table(s); }
	TableScope(const TableScope&) = delete;
	TableScope& operator=(const TableScope&) = delete;
};

// 全局面をconvertし直し、現在のグラフと一致するか検査する(差分更新の独立検査)。
static string cmd_verify_graph() {
	if (!st.n) throw std::runtime_error("verify-graph requires a loaded state");
	double t0 = seconds();
	GraphMismatch m;
	{
		TableScope table(st);
		m = compare_with_full_convert(st);
	}
	const u64 bad = m.positions, first_bad = m.first;
	std::ostringstream r;
	r << "{\"ok\":" << (bad ? "false" : "true") << ",\"cmd\":\"verify-graph\",\"mismatched_positions\":" << bad
	  << ",\"first_mismatch\":" << (bad ? std::to_string(first_bad) : string("null")) << ",\"total_s\":" << seconds() - t0 << "," << memory_json() << "}";
	return r.str();
}

// 全内部辺(親→子)について、親が子からの逆算候補に含まれるか検査する。
static string cmd_check_retro() {
	if (!st.n) throw std::runtime_error("check-retro requires a loaded state");
	double t0 = seconds();
	TableScope table(st); // 途中で例外が出ても表を残さない(常駐させると約268MB)
	vector<u64> poff(st.n + 1, 0);
	for (const auto& m : st.g) if (!m.leaf) ++poff[m.data + 1];
	for (u64 i = 0; i < st.n; ++i) poff[i + 1] += poff[i];
	vector<u32> pred(poff[st.n]);
	{
		auto cur = poff;
		for (u32 v = 0; v < st.n; ++v)
			for (u64 t = st.g_off[v]; t < st.g_off[v + 1]; ++t)
				if (!st.g[t].leaf) pred[cur[st.g[t].data]++] = v;
	}
	std::atomic<u64> edges{0}, missed{0}, candidates{0}, hits{0};
	std::mutex lock;
	vector<string> examples;
	parallel_for(st.n, 4096, [&](size_t b, size_t e) {
		Position pos;
		vector<u32> found;
		u64 local_edges = 0, local_missed = 0, local_candidates = 0, local_hits = 0;
		for (size_t w = b; w < e; ++w) {
			if (poff[w] == poff[w + 1]) continue;
			found.clear();
			StateInfo si;
			set_black(st.packed[w], st.ply[w], st.color[w], pos, si);
			retro_keys(pos, [&](const Key& k) { ++local_candidates; u32 id = st.table.find(k, st.key); if (id != NONE) found.push_back(id); });
			local_hits += found.size();
			std::sort(found.begin(), found.end());
			for (u64 t = poff[w]; t < poff[w + 1]; ++t) {
				++local_edges;
				if (!std::binary_search(found.begin(), found.end(), pred[t])) {
					++local_missed;
					std::lock_guard<std::mutex> g(lock);
					if (examples.size() < 10)
						examples.push_back("parent " + record_sfen(st.packed[pred[t]], st.ply[pred[t]]) + " -> child " + record_sfen(st.packed[w], st.ply[w]));
				}
			}
		}
		edges += local_edges; missed += local_missed; candidates += local_candidates; hits += local_hits;
	});
	std::ostringstream r;
	r << "{\"ok\":" << (missed ? "false" : "true") << ",\"cmd\":\"check-retro\",\"internal_edges\":" << edges.load()
	  << ",\"missed\":" << missed.load() << ",\"candidate_keys\":" << candidates.load() << ",\"table_hits\":" << hits.load()
	  << ",\"examples\":[";
	for (size_t i = 0; i < examples.size(); ++i) r << (i ? "," : "") << "\"" << json_escape(examples[i]) << "\"";
	r << "],\"total_s\":" << seconds() - t0 << "," << memory_json() << "}";
	return r.str();
}

static string cmd_stats() {
	u64 internal = 0;
	for (const auto& m : st.g) internal += !m.leaf;
	std::ostringstream r;
	r << "{\"ok\":true,\"cmd\":\"stats\",\"source\":\"" << json_escape(st.source) << "\",\"positions\":" << st.n
	  << ",\"raw_moves\":" << st.raw.size() << ",\"graph_moves\":" << st.g.size() << ",\"internal_moves\":" << internal
	  << ",\"solved\":" << (sol.valid ? "true" : "false") << ",\"solve_blocked\":" << (g_state_blocked.empty() ? "false" : "true") << ",\"threads\":" << g_threads
	  << ",\"solver\":\"" << mode_name(g_solve_mode) << "\",\"generation\":" << st.generation << ",\"applies_since_load\":" << st.applies_since_load
	  << ",\"file_bytes\":" << st.file_bytes << ",\"file_fingerprint\":\"" << petad::hex64(st.file_fingerprint) << "\""
	  << ",\"fast_check\":{\"breaker_open\":" << (g_checked.breaker_open ? "true" : "false") << ",\"consecutive_failures\":" << g_checked.consecutive_failures
	  << ",\"session\":" << g_ledger.session.json() << ",\"cumulative\":" << g_ledger.cumulative.json() << "}," << memory_json() << "}";
	return r.str();
}

static string cmd_version() {
	return "{\"ok\":true,\"cmd\":\"version\",\"build\":" + build_json() + "}";
}

// 設定の数値を読む。受け付けるのは 10 進の数だけ: 数字、小数点1つまで、指数は e±2桁まで(例: 30、2.5、1e3)。
// 符号・inf・nan・16進・前後の余分な文字は受け付けない。integer なら数字だけ(小数・指数も不可)。
// 値が [0, max] に入っていなければ false。
// 字面で先に絞るので、strtod が inf / nan を返すことはない(-ffast-math でビルドするので isfinite / isnan による判定には頼れない。
// inf をそのまま通すと、応答の JSON が壊れ、整数への変換が未定義になる)。
static bool parse_setting(const string& text, bool integer, double max, double& out) {
	size_t b = 0, e = text.size();
	while (b < e && (text[b] == ' ' || text[b] == '\t')) ++b;
	while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t')) --e;
	const string t = text.substr(b, e - b);
	if (t.empty() || t.size() > 32) return false;
	size_t i = 0, digits = 0;
	while (i < t.size() && t[i] >= '0' && t[i] <= '9') { ++i; ++digits; }
	if (!integer && i < t.size() && t[i] == '.') {
		++i;
		while (i < t.size() && t[i] >= '0' && t[i] <= '9') { ++i; ++digits; }
	}
	if (!digits) return false;
	if (!integer && i < t.size() && (t[i] == 'e' || t[i] == 'E')) {
		++i;
		if (i < t.size() && (t[i] == '+' || t[i] == '-')) ++i;
		size_t exp_digits = 0;
		while (i < t.size() && t[i] >= '0' && t[i] <= '9') { ++i; ++exp_digits; }
		if (exp_digits < 1 || exp_digits > 2) return false;
	}
	if (i != t.size()) return false;
	const double x = std::strtod(t.c_str(), nullptr);
	if (!(x >= 0) || !(x <= max)) return false;
	out = x;
	return true;
}
constexpr double MAX_SETTING_SECONDS = 1e9;                     // 時間の設定の上限(約 31 年。これより大きい指定は誤りとみなす)
constexpr double MAX_SETTING_MEMORY_MB = 16.0 * 1024 * 1024;    // メモリ上限の指定の上限(16TiB)
constexpr double MAX_SETTING_COUNT = 1e9;                       // 回数・個数の設定の上限

static string config_warnings_json() {
	string r = "[";
	for (size_t i = 0; i < g_config_warnings.size(); ++i) r += (i ? "," : "") + json_string(g_config_warnings[i]);
	return r + "]";
}

static string cmd_config() {
	std::ostringstream r;
	r << "{\"ok\":true,\"cmd\":\"config\",\"solver\":\"" << mode_name(g_solve_mode) << "\",\"threads\":" << g_threads
	  << ",\"fast_timeout_s\":" << g_cfg.timeout_fixed_s << ",\"fast_timeout_min_s\":" << g_cfg.timeout_min_s << ",\"fast_timeout_factor\":" << g_cfg.timeout_factor
	  << ",\"fast_memory_limit\":" << (g_cfg.memory_limit_auto ? string("\"auto\"") : std::to_string(g_cfg.memory_limit_bytes))
	  << ",\"solve_budget_s\":" << g_cfg.solve_budget_s << ",\"solve_budget_reserve_s\":" << g_cfg.budget_reserve_s << ",\"min_check_s\":" << g_cfg.min_check_s
	  << ",\"breaker_threshold\":" << g_cfg.breaker_threshold << ",\"retry_every\":" << g_cfg.retry_every
	  << ",\"max_mismatch_reports\":" << g_cfg.max_mismatch_reports << ",\"max_graph_dumps\":" << g_cfg.max_graph_dumps << ",\"audit_every\":" << g_audit_every
	  << ",\"test_hooks\":" << (g_cfg.test_hooks ? "true" : "false") << ",\"test_trust_job\":" << (g_cfg.test_trust_job ? "true" : "false")
	  << ",\"ledger\":{\"enabled\":" << (g_ledger.enabled() ? "true" : "false") << ",\"path\":" << json_string(g_ledger.enabled() ? g_ledger.path() : string())
	  << ",\"label\":" << json_string(g_ledger.label()) << ",\"fast_solver\":" << json_string(g_ledger.fast_id()) << ",\"note\":" << json_string(g_ledger.resume_note()) << "}"
	  << ",\"warnings\":" << config_warnings_json() << ",\"build\":" << build_json() << "}";
	return r.str();
}

// 環境変数から設定を読む。GUI は何も渡さないので、既定のままでも動く。
// 読めない値(数でない・範囲外・余分な文字つき)は使わず、その項目は既定値のままにして、g_config_warnings に残す
// (config と ready の応答に載る)。起動を止めないのは、これらの設定がどれも検査(高速版の照合・apply の監査)と記録だけに関わり、書き出す結果
// (ref)を変えないため。GUI が無人で起動する常駐を設定の書き間違いで止めるより、検証済みの既定値で動かすほうが安全。
// 既定値はどれも安全側(メモリ上限は自動、時間枠は 1,500 秒)で、「読めない値」が「上限なし」「枠なし」になることはない。
static void configure_from_environment() {
	auto warn = [](const char* name, const string& value, const char* fallback) {
		string shown;
		for (const char ch : value.substr(0, 40)) shown += (ch >= 0x20 && ch < 0x7f) ? ch : '?';
		g_config_warnings.push_back(string(name) + "=\"" + shown + "\" is not a valid value; using " + fallback);
	};
	auto seconds_setting = [&](const char* name, double& target, const char* fallback) {
		const string v = sys::getenv_str(name);
		double x = 0;
		if (v.empty()) return;
		if (parse_setting(v, false, MAX_SETTING_SECONDS, x)) target = x; else warn(name, v, fallback);
	};
	auto count_setting = [&](const char* name, u64& target) {
		const string v = sys::getenv_str(name);
		double x = 0;
		if (v.empty()) return;
		if (parse_setting(v, true, MAX_SETTING_COUNT, x)) target = u64(x); else warn(name, v, "the default");
	};
	seconds_setting("PETAD_FAST_TIMEOUT_S", g_cfg.timeout_fixed_s, "the default (automatic)");
	{
		// 空・auto = 自動(共有するグラフの3倍 + 512MB)。整数の MB = その値(0 は「上限なし」の明示)。読めない値は自動のまま。
		const string mem = sys::getenv_str("PETAD_FAST_MEM_LIMIT_MB");
		double mb = 0;
		if (mem.empty() || mem == "auto") {}
		else if (parse_setting(mem, true, MAX_SETTING_MEMORY_MB, mb)) { g_cfg.memory_limit_auto = false; g_cfg.memory_limit_bytes = u64(mb) << 20; }
		else warn("PETAD_FAST_MEM_LIMIT_MB", mem, "the default (auto)");
	}
	seconds_setting("PETAD_SOLVE_BUDGET_S", g_cfg.solve_budget_s, "the default (1500)");
	count_setting("PETAD_FAST_BREAKER", g_cfg.breaker_threshold);
	count_setting("PETAD_FAST_RETRY_EVERY", g_cfg.retry_every);
	count_setting("PETAD_MAX_MISMATCH_REPORTS", g_cfg.max_mismatch_reports);
	count_setting("PETAD_MAX_GRAPH_DUMPS", g_cfg.max_graph_dumps);
	count_setting("PETAD_AUDIT_EVERY", g_audit_every);
	g_cfg.test_hooks = sys::getenv_str("PETAD_ENABLE_TEST_HOOKS") == "1";
	g_cfg.test_trust_job = g_cfg.test_hooks && sys::getenv_str("PETAD_TEST_TRUST_JOB") == "1";
	if (g_cfg.test_hooks) {
		// 試験を短い時間で回すためだけの設定(本番では変えられない)。
		seconds_setting("PETAD_TEST_BUDGET_RESERVE_S", g_cfg.budget_reserve_s, "the default");
		seconds_setting("PETAD_TEST_MIN_CHECK_S", g_cfg.min_check_s, "the default");
	}
	// 記録の置き場所。既定は exe のあるフォルダの petad_checked_log。PETAD_LEDGER_DIR=off で記録しない。
	string dir = sys::getenv_str("PETAD_LEDGER_DIR");
	if (dir.empty()) {
		const string exe_dir = sys::exe_dir();
		dir = exe_dir.empty() ? string("off") : (std::filesystem::path(exe_dir) / "petad_checked_log").string();
	}
	g_ledger.configure(dir, sys::getenv_str("PETAD_LABEL"), PETAD_FAST_SOLVER_ID);
	g_checked.started_utc = sys::utc_now_iso();
}

// --replay-graph FILE: 書き出してあるグラフを ref と高速版で解き直して比べる(食い違いの再現用。常駐しない)。
static int replay_graph(const string& path) {
	string json;
	int code = 1;
	try {
		const petad::LoadedGraph lg = petad::read_graph_dump(path);
		const petad::GraphData gd = lg.data();
		const u64 fp = petad::graph_fingerprint(gd, ParallelRun());
		petad::PetaGraph graph(gd);
		auto run = [&](bool fast, petad::SolveOutput& out, string& error, double& s) {
			const double t = seconds();
			try { if (fast) petad_fast::solve(graph, out); else petad::solve_reference<Book::PetaRetrograde::Solver>(graph, out); }
			catch (const std::exception& e) { error = e.what(); if (error.empty()) error = "solver failed"; }
			catch (...) { error = "unknown exception in solver"; }
			s = seconds() - t;
		};
		petad::SolveOutput ref, fast;
		string ref_error, fast_error;
		double ref_s = 0, fast_s = 0;
		run(false, ref, ref_error, ref_s);
		run(true, fast, fast_error, fast_s);
		string diff;
		bool identical = false;
		if (ref_error != fast_error) diff = "error \"" + ref_error + "\" vs \"" + fast_error + "\"";
		else if (!ref_error.empty()) identical = true; // 同じ理由で失敗
		else { const petad::OutputDiff d = petad::diff_outputs(ref, fast); identical = d.identical(); diff = petad::describe_output_diff(d, "ref", "fast"); }
		std::ostringstream r;
		r << "{\"ok\":true,\"cmd\":\"replay-graph\",\"path\":" << json_string(path) << ",\"positions\":" << gd.n << ",\"edges\":" << lg.g.size()
		  << ",\"graph_fingerprint\":\"" << petad::hex64(fp) << "\",\"fingerprint_matches_header\":" << (fp == lg.fingerprint ? "true" : "false")
		  << ",\"ref\":{\"error\":" << json_string(ref_error) << ",\"total_s\":" << ref_s << "},\"fast\":{\"error\":" << json_string(fast_error) << ",\"total_s\":" << fast_s
		  << "},\"identical\":" << (identical ? "true" : "false") << ",\"diff\":" << json_string(diff) << ",\"build\":" << build_json() << "}";
		json = r.str();
		code = identical && fp == lg.fingerprint ? 0 : 1;
	} catch (const std::exception& e) {
		json = "{\"ok\":false,\"cmd\":\"replay-graph\",\"error\":" + json_string(e.what()) + "}";
		code = 2;
	}
	std::cout << json << std::endl;
	return code;
}

int main(int argc, char** argv) {
	{
		// checked 方式の子プロセス。やねうら王の初期化は要らない。標準入出力には触らない。
		// 引数の末尾の FAULT(試験用の故障)は、ここでは PETAD_ENABLE_TEST_HOOKS を確かめずに受け取る。親(run_fast_check)が
		// test_hooks のときにしか渡さないことで守っている(--fast-worker を手で起動して FAULT を渡しても、壊れるのはその子だけ)。
		vector<string> worker_args;
		if (petad::fastcheck::is_worker_invocation(argc, argv, worker_args))
			return petad::fastcheck::worker_main(worker_args, [](const petad::PetaGraph& g, petad::SolveOutput& o) { petad_fast::solve(g, o); });
	}
	if (argc >= 2) {
		const string a1 = argv[1];
		if (a1 == "--version" && argc == 2) { std::cout << cmd_version() << std::endl; return 0; }
		if (a1 == "--replay-graph" && argc == 3) return replay_graph(argv[2]);
		if (a1 == "--fingerprint" && argc == 3) {
			try {
				const vector<u8> bytes = read_file(argv[2]);
				std::cout << "{\"ok\":true,\"cmd\":\"fingerprint\",\"path\":" << json_string(argv[2]) << ",\"file_bytes\":" << bytes.size()
				          << ",\"file_fingerprint\":\"" << petad::hex64(petad::chunked_fingerprint(bytes.data(), bytes.size(), ParallelRun())) << "\"}" << std::endl;
				return 0;
			} catch (const std::exception& e) {
				std::cout << "{\"ok\":false,\"cmd\":\"fingerprint\",\"error\":" << json_string(e.what()) << "}" << std::endl;
				return 2;
			}
		}
		std::cout << "{\"ok\":false,\"cmd\":\"startup\",\"error\":\"unknown arguments (run without arguments to start the daemon)\"}" << std::endl;
		return 2;
	}
	sys::disable_crash_dialogs();
	configure_from_environment();
	Bitboards::init();
	Position::init();
	std::ios::sync_with_stdio(false);
	string line;
	// config_warnings は、読めなかった環境変数があるときだけ足す(無ければ応答はこれまでと同じ)。
	std::cout << "{\"ok\":true,\"cmd\":\"ready\",\"solver\":\"" << mode_name(g_solve_mode) << "\",\"version\":" << json_string(PETAD_VERSION)
	          << ",\"git\":" << json_string(PETAD_GIT_COMMIT) << (g_config_warnings.empty() ? string() : ",\"config_warnings\":" + config_warnings_json()) << "}" << std::endl;
	while (std::getline(std::cin, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		std::istringstream is(line);
		string cmd, arg;
		is >> cmd;
		std::getline(is >> std::ws, arg);
		if (cmd.empty()) continue;
		if (cmd == "quit") break;
		string out;
		try {
			if (cmd == "threads") {
				const int t = std::stoi(arg);
				g_threads = size_t(std::max(1, std::min(t, int(MAX_THREADS))));
				out = "{\"ok\":true,\"cmd\":\"threads\",\"threads\":" + std::to_string(g_threads) + "}";
			}
			else if (cmd == "load" || cmd == "apply") {
				// 失敗したら、成功するまで solve を止める(理由は g_state_blocked の説明)。
				try { out = cmd == "load" ? cmd_load(arg) : cmd_apply(arg, g_solve_mode == SolveMode::Incremental); g_state_blocked.clear(); }
				catch (const std::exception& e) { sol = Solution(); g_pending = {}; g_state_blocked = "the last " + cmd + " failed (" + string(e.what()).substr(0, 200) + ")"; throw; }
				catch (...) { sol = Solution(); g_pending = {}; g_state_blocked = "the last " + cmd + " failed"; throw; }
			}
			else if (cmd == "solve") out = cmd_solve(false);
			else if (cmd == "solve-compare") out = cmd_solve(true);
			else if (cmd == "solver") {
				if (arg == "ref") g_solve_mode = SolveMode::Ref;
				else if (arg == "safe") g_solve_mode = SolveMode::Safe;
				else if (arg == "fast") g_solve_mode = SolveMode::Fast;
				else if (arg == "checked") g_solve_mode = SolveMode::Checked;
				else if (arg == "incremental") g_solve_mode = SolveMode::Incremental;
				else throw std::runtime_error("solver must be ref, safe, fast, checked or incremental");
				if (g_solve_mode != SolveMode::Incremental) g_pending = {};
				out = string("{\"ok\":true,\"cmd\":\"solver\",\"solver\":\"") + mode_name(g_solve_mode) + "\"}";
			}
			else if (cmd == "write") out = cmd_write(arg);
			else if (cmd == "verify-graph") out = cmd_verify_graph();
			else if (cmd == "check-retro") out = cmd_check_retro();
			else if (cmd == "stats") out = cmd_stats();
			else if (cmd == "version") out = cmd_version();
			else if (cmd == "config") out = cmd_config();
			else if (cmd == "fast-timeout") {
				double v = 0;
				if (!parse_setting(arg, false, MAX_SETTING_SECONDS, v)) throw std::runtime_error("fast-timeout requires seconds (a plain decimal number; 0 = automatic)");
				g_cfg.timeout_fixed_s = v;
				out = "{\"ok\":true,\"cmd\":\"fast-timeout\",\"fast_timeout_s\":" + std::to_string(v) + "}";
			}
			else if (cmd == "fast-memory-limit") {
				// 高速版の子プロセスが自分で確保できるメモリの上限(MB、整数)。auto = グラフの3倍 + 512MB、0 = 上限なし。
				// 読めない値は拒否して、設定を変えない(小数を切り捨てて 0 = 上限なしにしない)。
				if (arg == "auto") { g_cfg.memory_limit_auto = true; g_cfg.memory_limit_bytes = 0; }
				else {
					double v = 0;
					if (!parse_setting(arg, true, MAX_SETTING_MEMORY_MB, v)) throw std::runtime_error("fast-memory-limit requires whole megabytes, 0 (no limit) or auto");
					g_cfg.memory_limit_auto = false; g_cfg.memory_limit_bytes = u64(v) << 20;
				}
				out = "{\"ok\":true,\"cmd\":\"fast-memory-limit\",\"fast_memory_limit\":" + (g_cfg.memory_limit_auto ? string("\"auto\"") : std::to_string(g_cfg.memory_limit_bytes)) + "}";
			}
			else if (cmd == "solve-budget") {
				// solve 1回に使ってよい秒数(ref + 高速版の検査 + 記録)。default = 1500、0 = 枠なし。
				if (arg == "default") g_cfg.solve_budget_s = CheckedConfig().solve_budget_s;
				else {
					double v = 0;
					if (!parse_setting(arg, false, MAX_SETTING_SECONDS, v)) throw std::runtime_error("solve-budget requires seconds (a plain decimal number; 0 = no budget) or default");
					g_cfg.solve_budget_s = v;
				}
				out = "{\"ok\":true,\"cmd\":\"solve-budget\",\"solve_budget_s\":" + std::to_string(g_cfg.solve_budget_s) + "}";
			}
			else if (cmd == "fast-check" && arg == "reset") {
				g_checked.breaker_open = false; g_checked.consecutive_failures = 0; g_checked.skipped_since_open = 0;
				out = "{\"ok\":true,\"cmd\":\"fast-check\",\"breaker_open\":false}";
			}
			else if (cmd == "test-fast-fault" && g_cfg.test_hooks) {
				// 試験専用(PETAD_ENABLE_TEST_HOOKS=1 で起動したときだけ)。次からの checked solve で、子プロセスに故障を起こさせる。
				g_cfg.test_fault = arg == "none" ? string() : arg;
				out = "{\"ok\":true,\"cmd\":\"test-fast-fault\",\"fault\":" + json_string(g_cfg.test_fault) + "}";
			}
			else if (cmd == "test-ref-fault" && g_cfg.test_hooks) {
				// 試験専用。solve 本体が失敗したときの扱い(書き出し禁止・記録)を確かめるためのもの。
				g_cfg.test_ref_fault = arg == "on";
				out = string("{\"ok\":true,\"cmd\":\"test-ref-fault\",\"on\":") + (g_cfg.test_ref_fault ? "true" : "false") + "}";
			}
			else if (cmd == "test-ledger-fault" && g_cfg.test_hooks) {
				// 試験専用。記録の準備が例外を投げても solve が成功のまま返ることを確かめるためのもの。
				g_cfg.test_ledger_fault = arg == "on";
				out = string("{\"ok\":true,\"cmd\":\"test-ledger-fault\",\"on\":") + (g_cfg.test_ledger_fault ? "true" : "false") + "}";
			}
			else throw std::runtime_error("unknown command");
		} catch (const std::exception& e) {
			out = "{\"ok\":false,\"cmd\":\"" + json_escape(cmd) + "\",\"error\":\"" + json_escape(e.what()) + "\"}";
		} catch (...) {
			out = "{\"ok\":false,\"cmd\":\"" + json_escape(cmd) + "\",\"error\":\"unknown exception\"}";
		}
		std::cout << out << std::endl;
	}
	return 0;
}
