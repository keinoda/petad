// petad: 常駐して完成snapshotの差分だけグラフを更新し、upstreamと同じペタショック定跡を書き出す。
// 正しさの基準は upstream-lock.json のYaneuraOuによる `makebook peta_shock S.ybb out.ybb` の出力とのbyte一致。
// convert・solve・出力の処理は upstream/YaneuraOu/source/book/makebook2025.cpp (0f421391) の
// PetaShock::convergence_check / solve_repetition_game / make_output_moves / write_peta_shock_ybb_book を
// 意味を変えずに移植している。solver本体はupstreamのpeta_shock_solver.hを改変せずに使う(既定の ref)。
//
// コマンド(stdinに1行1コマンド、結果は1行JSON):
//   threads N | load PATH | apply PATH | solve | write PATH | verify-graph | check-retro | stats | quit
//   solver ref|safe|fast|checked(solve の方式。既定はビルド時に決める) | solve-compare(ref とも解いて一致を確かめる)

#include "types.h"
#include "position.h"
#include "movegen.h"
#include "misc.h"
#include "book/peta_shock_solver.h"
#include "solve_pipeline.h"
// 高速版 solver。既定は src/petad_fast_solver.h。試験では PETAD_FAST_SOLVER で別の候補に差し替えられる。
#ifndef PETAD_FAST_SOLVER
#define PETAD_FAST_SOLVER "petad_fast_solver.h"
#endif
#include PETAD_FAST_SOLVER

#include <windows.h>
#include <psapi.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace YaneuraOu::Zobrist {
extern Key side;
extern Key psq[PIECE_NB][SQ_NB_PLUS1];
extern Key hand[COLOR_NB][PIECE_HAND_NB];
}

using namespace YaneuraOu;
using std::string;
using std::vector;
using Index = Book::PetaRetrograde::Index;
constexpr Index NONE = Book::PetaRetrograde::None;
constexpr int BOOK_VALUE_MAX = 32000, BOOK_VALUE_MIN = -32000;
constexpr u16 BOOK_DEPTH_MAX = 9999;
static_assert(Book::PetaRetrograde::Mate == BOOK_VALUE_MAX);
static_assert(HASH_KEY_BITS == 128, "petad must use the same 128bit keys as the oracle build");

static constexpr char YBB_MAGIC[16] = {'Y','A','N','E','-','B','I','N','B','O','O','K','-','V','1','\0'};
static constexpr u64 YBB_HEADER_SIZE = 32, YBB_INDEX_RECORD_SIZE = 44, YBB_FLAG_MOVE_DEPTH = 1;

static size_t g_threads = 4;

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
	for (size_t i = 1; i < workers; ++i) pool.emplace_back(work);
	work();
	for (auto& t : pool) t.join();
	if (error) std::rethrow_exception(error);
}

static string memory_json() {
	PROCESS_MEMORY_COUNTERS_EX pmc{};
	GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc));
	std::ostringstream os;
	os << "\"private_bytes\":" << pmc.PrivateUsage << ",\"working_set\":" << pmc.WorkingSetSize
	   << ",\"peak_working_set\":" << pmc.PeakWorkingSetSize << ",\"peak_commit\":" << pmc.PeakPagefileUsage;
	return os.str();
}

static string json_escape(const string& s) {
	string r;
	for (char c : s) { if (c == '"' || c == '\\') r += '\\'; if (c == '\n') { r += "\\n"; continue; } r += c; }
	return r;
}

static vector<u8> read_file(const string& path) {
	FILE* f = _wfopen(std::filesystem::path(path).wstring().c_str(), L"rb");
	if (!f) throw std::runtime_error("cannot open " + path);
	_fseeki64(f, 0, SEEK_END);
	u64 size = u64(_ftelli64(f));
	_fseeki64(f, 0, SEEK_SET);
	vector<u8> bytes(size);
	u64 done = 0;
	while (done < size) {
		size_t got = fread(bytes.data() + done, 1, size_t(std::min<u64>(size - done, 64ull << 20)), f);
		if (!got) { fclose(f); throw std::runtime_error("read failed " + path); }
		done += got;
	}
	fclose(f);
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
	// 同じkeyが2回現れたら、その2つの番号を返す。upstreamは後勝ちだが、正規化済みsnapshotでは起こらないので拒否する。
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
};

// solveの結果。write用。
struct Solution {
	bool valid = false;
	vector<Index> selected;
	vector<u8> keep_ties;
	vector<s16> vd_value; // BookNode::vd
	vector<u16> vd_depth;
	string summary;
};

static State st;
static Solution sol;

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

// ---------------------------------------------------------------- commands

static string cmd_load(const string& path) {
	double t0 = seconds();
	// 旧stateとsolve結果を先に捨てる(失敗後に旧世代を書き出さない・旧stateを抱えたまま全量を作らない)。
	st = State();
	sol = Solution();
	State s;
	s.source = path;
	{
		YbbFile f(path);
		if (!f.n) throw std::runtime_error("snapshot has no positions");
		double t_read = seconds();
		s.n = f.n;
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
		st = std::move(s);
		std::ostringstream r;
		r << "{\"ok\":true,\"cmd\":\"load\",\"positions\":" << st.n << ",\"raw_moves\":" << st.raw.size()
		  << ",\"graph_moves\":" << st.g.size() << ",\"sorted\":" << (st.sorted ? "true" : "false") << "," << os.str()
		  << ",\"convert_s\":" << t2 - t1 << ",\"total_s\":" << seconds() - t0 << "," << memory_json() << "}";
		return r.str();
	}
}

// 完成snapshotを受け取り、旧stateとの差分だけを作り直す。旧stateは成功するまで変更しない。
static string cmd_apply(const string& path) {
	sol = Solution(); // 失敗しても前の世代のsolve結果を残さない
	if (!st.n) throw std::runtime_error("apply requires a loaded state");
	if (!st.sorted) throw std::runtime_error("apply requires the loaded snapshot to be strictly sorted; use load");
	double t0 = seconds();
	YbbFile f(path);
	if (!f.n) throw std::runtime_error("snapshot has no positions");
	if (!f.strictly_sorted()) throw std::runtime_error("apply requires a strictly sorted snapshot; use load");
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
			} else describe(s.packed[i], s.ply[i], pos, s.color[i], s.checked[i], s.key[i]);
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
	drop_table(s);
	st = std::move(s);
	std::ostringstream r;
	r << "{\"ok\":true,\"cmd\":\"apply\",\"positions\":" << st.n << ",\"added\":" << added.size() << ",\"deleted\":" << deleted.size()
	  << ",\"modified\":" << modified << ",\"reconverted\":" << dirty.size() << ",\"graph_moves\":" << st.g.size()
	  << ",\"read_s\":" << t_read - t0 << ",\"merge_s\":" << t_merge - t_read << ",\"retro_s\":" << t_retro - t_merge
	  << ",\"convert_s\":" << t_convert - t_retro << ",\"graph_s\":" << t_graph - t_convert << ",\"total_s\":" << seconds() - t0
	  << "," << memory_json() << "}";
	return r.str();
}

static petad::GraphData graph_data(const State& s) {
	return petad::GraphData{s.n, s.g_off.data(), s.g.data(), s.checked.data()};
}

// solve の方式。GUI は指定しないので、本番はビルド時の既定(PETAD_DEFAULT_SOLVER。無指定なら Ref)で解く。
//   ref    : 2026-11-04 版と同じ手順(upstream の solver を改変せずに使う)
//   safe   : ref から、必ず通る certify を1回省いたもの(docs/analysis/fable-r2-synthesis.md §2.5 案1)
//   fast   : 高速版 solver(src/petad_fast_solver.h)
//   checked: ref で解いて、書き出しには ref の結果を使う。そのあと fast でも解き、一致したかを応答の fast_check に載せる。
//            食い違っても失敗にはしない(本番データで高速版を見張るためのもの。時間は ref に fast の分が足される)。
enum class SolveMode { Ref, Safe, Fast, Checked };
#ifndef PETAD_DEFAULT_SOLVER
#define PETAD_DEFAULT_SOLVER Ref
#endif
static SolveMode g_solve_mode = SolveMode::PETAD_DEFAULT_SOLVER;
static const char* mode_name(SolveMode m) {
	return m == SolveMode::Ref ? "ref" : m == SolveMode::Safe ? "safe" : m == SolveMode::Fast ? "fast" : "checked";
}

static void run_solve(SolveMode mode, const petad::PetaGraph& graph, petad::SolveOutput& out) {
	switch (mode) {
	case SolveMode::Ref: case SolveMode::Checked: petad::solve_reference<Book::PetaRetrograde::Solver>(graph, out); return;
	case SolveMode::Safe: petad::solve_safe<Book::PetaRetrograde::Solver>(graph, out); return;
	case SolveMode::Fast: petad_fast::solve(graph, out); return;
	}
}

// upstream PetaShock::solve_repetition_game の移植(手順は solve_pipeline.h)。
// compare なら ref でも解き、成否・エラー文・出力配列が一致することを確かめる(検証用)。
static string cmd_solve(bool compare) {
	if (!st.n) throw std::runtime_error("solve requires a loaded state");
	double t0 = seconds();
	sol = Solution();
	petad::PetaGraph graph(graph_data(st));
	double t_graph = seconds();
	petad::SolveOutput out;
	string error;
	try { run_solve(g_solve_mode, graph, out); }
	catch (const std::exception& e) { if (!compare) throw; error = e.what(); }
	string compared;
	if (g_solve_mode == SolveMode::Checked && error.empty()) {
		// ref の結果(out)を残したまま fast で解く。ピークは ref 単独のときを超えない(fast の作業量は ref より小さい)。
		double tc = seconds();
		petad::SolveOutput fast;
		string fast_error, diff;
		try { petad_fast::solve(graph, fast); }
		catch (const std::exception& e) { fast_error = e.what(); }
		if (!fast_error.empty()) diff = "fast failed: " + fast_error;
		else diff = petad::compare_outputs(out, fast);
		compared = ",\"fast_check\":{\"identical\":" + string(diff.empty() ? "true" : "false") + ",\"total_s\":" + std::to_string(seconds() - tc)
			+ (diff.empty() ? string() : ",\"diff\":\"" + json_escape(diff) + "\"") + "}";
	} else if (compare && g_solve_mode != SolveMode::Ref) {
		double tc = seconds();
		petad::SolveOutput ref;
		string ref_error;
		try { petad::solve_reference<Book::PetaRetrograde::Solver>(graph, ref); }
		catch (const std::exception& e) { ref_error = e.what(); }
		if (ref_error != error)
			throw std::runtime_error(string("solver ") + mode_name(g_solve_mode) + " differs from ref: error \"" + error + "\" vs \"" + ref_error + "\"");
		if (!error.empty()) throw std::runtime_error(error);
		string diff = petad::compare_outputs(ref, out);
		if (!diff.empty()) throw std::runtime_error(string("solver ") + mode_name(g_solve_mode) + " differs from ref: " + diff);
		compared = ",\"compared_with_ref\":true,\"ref_total_s\":" + std::to_string(seconds() - tc);
	} else if (!error.empty()) throw std::runtime_error(error);
	const u64 n = st.n;
	sol.selected = std::move(out.selected);
	sol.keep_ties = std::move(out.keep_ties);
	sol.vd_value = std::move(out.vd_value);
	sol.vd_depth = std::move(out.vd_depth);
	sol.valid = true;
	std::ostringstream r;
	r << "{\"ok\":true,\"cmd\":\"solve\",\"solver\":\"" << mode_name(g_solve_mode) << "\",\"source\":\"" << json_escape(st.source) << "\",\"restricted_positions\":" << out.restricted_positions
	  << ",\"core_states\":[" << out.core_states[0] << "," << out.core_states[1] << "],\"propagated_edges\":" << out.propagation_edges
	  << ",\"local_calls\":" << out.local_calls << ",\"local_edges\":" << out.local_edges << ",\"finite_depth_nodes\":" << out.finite_depth_nodes
	  << ",\"saturated_nodes\":" << n - out.finite_depth_nodes << ",\"graph_s\":" << t_graph - t0 << ",\"values_s\":" << out.values_s
	  << ",\"policy_s\":" << out.policy_s << ",\"ties_s\":" << out.ties_s << ",\"timings\":{";
	for (size_t i = 0; i < out.timings.size(); ++i) r << (i ? "," : "") << "\"" << out.timings[i].first << "\":" << out.timings[i].second;
	r << "}" << compared << ",\"total_s\":" << seconds() - t0 << "," << memory_json() << "}";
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

static string cmd_write(const string& path) {
	if (!sol.valid) throw std::runtime_error("write requires solve");
	double t0 = seconds();
	if (std::filesystem::exists(path)) throw std::runtime_error("output already exists: " + path);
	const string tmp = path + ".tmp";
	FILE* f = _wfopen(std::filesystem::path(tmp).wstring().c_str(), L"wb");
	if (!f) throw std::runtime_error("cannot create " + tmp);
	auto fail = [&](const char* what) { fclose(f); std::filesystem::remove(tmp); throw std::runtime_error(what); };
	const u64 index_size = YBB_HEADER_SIZE + st.n * YBB_INDEX_RECORD_SIZE;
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
		if (_fseeki64(f, (long long)(YBB_HEADER_SIZE + first * YBB_INDEX_RECORD_SIZE), SEEK_SET) || fwrite(ibuf.data(), 1, ibuf.size(), f) != ibuf.size()) fail("write failed");
		if (_fseeki64(f, (long long)(index_size + st.g_off[first] * 6), SEEK_SET) || fwrite(mbuf.data(), 1, mbuf.size(), f) != mbuf.size()) fail("write failed");
	}
	if (fflush(f) || _commit(_fileno(f))) fail("flush failed");
	fclose(f);
	std::filesystem::rename(tmp, path);
	std::ostringstream r;
	r << "{\"ok\":true,\"cmd\":\"write\",\"path\":\"" << json_escape(path) << "\",\"source\":\"" << json_escape(st.source) << "\",\"bytes\":" << index_size + st.g.size() * 6
	  << ",\"total_s\":" << seconds() - t0 << "," << memory_json() << "}";
	return r.str();
}

// 全局面をconvertし直し、現在のグラフと一致するか検査する(差分更新の独立検査)。
static string cmd_verify_graph() {
	if (!st.n) throw std::runtime_error("verify-graph requires a loaded state");
	double t0 = seconds();
	vector<u64> off; vector<GMove> g;
	ensure_table(st);
	convert_all(st, off, g);
	drop_table(st);
	u64 bad = 0, first_bad = NONE;
	for (u64 i = 0; i < st.n; ++i) {
		bool same = off[i + 1] - off[i] == st.g_off[i + 1] - st.g_off[i]
			&& std::equal(g.begin() + off[i], g.begin() + off[i + 1], st.g.begin() + st.g_off[i]);
		if (!same) { if (!bad) first_bad = i; ++bad; }
	}
	std::ostringstream r;
	r << "{\"ok\":" << (bad ? "false" : "true") << ",\"cmd\":\"verify-graph\",\"mismatched_positions\":" << bad
	  << ",\"first_mismatch\":" << (bad ? std::to_string(first_bad) : string("null")) << ",\"total_s\":" << seconds() - t0 << "," << memory_json() << "}";
	return r.str();
}

// 全内部辺(親→子)について、親が子からの逆算候補に含まれるか検査する。
static string cmd_check_retro() {
	if (!st.n) throw std::runtime_error("check-retro requires a loaded state");
	double t0 = seconds();
	ensure_table(st);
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
	drop_table(st);
	return r.str();
}

static string cmd_stats() {
	u64 internal = 0;
	for (const auto& m : st.g) internal += !m.leaf;
	std::ostringstream r;
	r << "{\"ok\":true,\"cmd\":\"stats\",\"source\":\"" << json_escape(st.source) << "\",\"positions\":" << st.n
	  << ",\"raw_moves\":" << st.raw.size() << ",\"graph_moves\":" << st.g.size() << ",\"internal_moves\":" << internal
	  << ",\"solved\":" << (sol.valid ? "true" : "false") << ",\"threads\":" << g_threads << "," << memory_json() << "}";
	return r.str();
}

int main() {
	Bitboards::init();
	Position::init();
	std::ios::sync_with_stdio(false);
	string line;
	std::cout << "{\"ok\":true,\"cmd\":\"ready\",\"solver\":\"" << mode_name(g_solve_mode) << "\"}" << std::endl;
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
			if (cmd == "threads") { g_threads = std::max(1, std::stoi(arg)); out = "{\"ok\":true,\"cmd\":\"threads\",\"threads\":" + std::to_string(g_threads) + "}"; }
			else if (cmd == "load") out = cmd_load(arg);
			else if (cmd == "apply") out = cmd_apply(arg);
			else if (cmd == "solve") out = cmd_solve(false);
			else if (cmd == "solve-compare") out = cmd_solve(true);
			else if (cmd == "solver") {
				if (arg == "ref") g_solve_mode = SolveMode::Ref;
				else if (arg == "safe") g_solve_mode = SolveMode::Safe;
				else if (arg == "fast") g_solve_mode = SolveMode::Fast;
				else if (arg == "checked") g_solve_mode = SolveMode::Checked;
				else throw std::runtime_error("solver must be ref, safe or fast");
				out = string("{\"ok\":true,\"cmd\":\"solver\",\"solver\":\"") + mode_name(g_solve_mode) + "\"}";
			}
			else if (cmd == "write") out = cmd_write(arg);
			else if (cmd == "verify-graph") out = cmd_verify_graph();
			else if (cmd == "check-retro") out = cmd_check_retro();
			else if (cmd == "stats") out = cmd_stats();
			else throw std::runtime_error("unknown command");
		} catch (const std::exception& e) {
			out = "{\"ok\":false,\"cmd\":\"" + json_escape(cmd) + "\",\"error\":\"" + json_escape(e.what()) + "\"}";
		}
		std::cout << out << std::endl;
	}
	return 0;
}
