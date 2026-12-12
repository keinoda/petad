// 試験用の YBB snapshot を、実際の将棋の局面から合成する（やねうら王の局面・合法手生成を使う）。
// 本番の snapshot は使わない。世代列（局面の追加・削除・手の改変）も作れるので、apply の経路を試せる。
//
//   ybb_gen OUT_PREFIX [key=value ...]
//     positions=20000   最初の世代の局面数
//     generations=1     世代数。OUT_PREFIX-000.ybb, -001.ybb, ... を書く
//     add=200 delete=50 modify=100   世代ごとの追加・削除・改変の件数
//     seed=1
//     depth=0           1 なら手ごとに depth つき（6バイト）の形式で書く
//     check=0.3         王手になる手を優先して選ぶ割合（王手の循環を作るため）
//     tie=10            評価値をこの幅に丸める（同点を増やす）
//     cycles=0          「2手ずつ動かして元へ戻る」4局面の循環（千日手）を、この数だけ足す
//     lean=0            1 なら、局面を文字列でなく 32 バイトの符号で持つ（約3割遅くなるが、メモリが局面あたり約 700 バイトから約 330 バイトに減る。
//                       本番規模の 2,000 万局面超を作るため）。作られるデータは lean=0 と同じ
//
// 追加する局面は「既存局面から合法手1手で行ける局面」。その手が親の手のリストに無い場合も多いので、
// 親の記録は変わらないのに親のグラフ上の手が leaf から内部手へ変わる（逆算で親を探す経路を通る）。
// 同じ局面の先後反転（flip）は登録しない（petad は拒否する）。
#include "types.h"
#include "position.h"
#include "movegen.h"
#include "misc.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

using namespace YaneuraOu;

namespace {

struct RawMove { u16 move; s16 value; u16 depth; };
struct Entry {
	std::string sfen;   // 手数なしの sfen（実際の手番のまま）
	PackedSfen packed;
	u16 ply;
	std::vector<RawMove> moves; // 実際の手番での Move16
};

struct KeyHash { size_t operator()(const Key& k) const { return std::hash<Key>()(k); } };

std::mt19937_64 rng;
double p_check = 0.3;
int tie_step = 10;
std::unordered_map<Key, u32, KeyHash> by_key; // 後手番化した局面の key → entries の番号（削除済みは NONE）
std::vector<Entry> entries;
std::vector<u8> alive;
bool lean = false;

int uni(int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng); }
bool chance(double p) { return std::uniform_real_distribution<double>(0, 1)(rng) < p; }

std::string strip_ply(std::string sfen) { StringExtension::trim_number_inplace(sfen); return sfen; }

// upstream / petad と同じ求め方の、後手番化した局面の key。
Key white_key(const std::string& sfen_no_ply) {
	const bool white = sfen_no_ply.find('w') != std::string::npos;
	const std::string w = white ? sfen_no_ply : Position::sfen_to_flipped_sfen(sfen_no_ply);
	Position pos; StateInfo si;
	pos.set(w, &si);
	return pos.key();
}

s16 random_value() {
	if (chance(0.01)) return s16(chance(0.5) ? 32000 : -32000);
	if (chance(0.01)) return s16(chance(0.5) ? 31990 + uni(0, 9) : -31990 - uni(0, 9));
	if (chance(0.002)) return s16(chance(0.5) ? 32767 : -32768); // 範囲外。読み込み時に ±32000 へ丸められる
	const double v = std::normal_distribution<double>(0, 300)(rng);
	int r = int(v / tie_step) * tie_step;
	return s16(std::max(-31000, std::min(31000, r)));
}

// 記録の局面の sfen（手数なし）。lean のときは符号から戻す。
std::string entry_sfen(const Entry& e) { return e.sfen.empty() ? strip_ply(Position::sfen_unpack(e.packed)) : e.sfen; }

// sfen の局面から、合法手を何手か選んで記録を作る。next_children には子の sfen を返す。
bool make_entry(const std::string& sfen_no_ply, u16 ply, Entry& e, std::vector<std::pair<std::string, u16>>* children) {
	Position pos; StateInfo si;
	pos.set(sfen_no_ply + " " + std::to_string(ply), &si);
	std::vector<Move> legal;
	for (auto m : MoveList<LEGAL_ALL>(pos)) legal.push_back(m);
	if (legal.empty()) return false; // 詰み・手なしの局面は登録しない（petad も oracle も「手のない局面」で失敗する）
	e.sfen = sfen_no_ply;
	e.ply = ply;
	pos.sfen_pack(e.packed);
	std::vector<Move> checks, quiet;
	for (auto m : legal) (pos.gives_check(m) ? checks : quiet).push_back(m);
	const int want = std::min<int>(int(legal.size()), uni(1, chance(0.2) ? 10 : 5));
	std::vector<Move> chosen;
	for (int k = 0; k < want; ++k) {
		auto& pool = (!checks.empty() && (quiet.empty() || chance(p_check))) ? checks : quiet;
		if (pool.empty()) break;
		const size_t i = size_t(uni(0, int(pool.size()) - 1));
		chosen.push_back(pool[i]);
		pool[i] = pool.back(); pool.pop_back();
	}
	e.moves.clear();
	for (auto m : chosen) {
		e.moves.push_back(RawMove{m.to_move16().raw(), random_value(), u16(uni(0, 40))});
		if (children) {
			StateInfo st2;
			pos.do_move(m, st2);
			children->emplace_back(strip_ply(pos.sfen()), u16(std::min(60000, int(ply) + 1)));
			pos.undo_move(m);
		}
	}
	return true;
}

// 既にあれば（flip 違いを含む）登録しない。
bool add_position(const std::string& sfen_no_ply, u16 ply, std::vector<std::pair<std::string, u16>>* children) {
	const Key k = white_key(sfen_no_ply);
	auto it = by_key.find(k);
	if (it != by_key.end() && alive[it->second]) return false;
	Entry e;
	if (!make_entry(sfen_no_ply, ply, e, children)) return false;
	by_key[k] = u32(entries.size());
	if (lean) { e.sfen.clear(); e.sfen.shrink_to_fit(); e.moves.shrink_to_fit(); }
	entries.push_back(std::move(e));
	alive.push_back(1);
	return true;
}

// 既存局面から、合法手1手（親の記録にあるとは限らない）で行ける新しい局面を1つ足す。
bool add_child_of_random() {
	for (int attempt = 0; attempt < 200; ++attempt) {
		const u32 i = u32(uni(0, int(entries.size()) - 1));
		if (!alive[i]) continue;
		Position pos; StateInfo si;
		pos.set(entry_sfen(entries[i]) + " " + std::to_string(entries[i].ply), &si);
		std::vector<Move> legal;
		for (auto m : MoveList<LEGAL_ALL>(pos)) legal.push_back(m);
		if (legal.empty()) continue;
		Move m = legal[size_t(uni(0, int(legal.size()) - 1))];
		if (chance(0.5) && !entries[i].moves.empty()) {
			// 親の記録にある手の先を足す（leaf だった手が内部手になる）
			const u16 raw = entries[i].moves[size_t(uni(0, int(entries[i].moves.size()) - 1))].move;
			for (auto x : legal) if (x.to_move16().raw() == raw) { m = x; break; }
		}
		StateInfo st2;
		pos.do_move(m, st2);
		const std::string child = strip_ply(pos.sfen());
		if (add_position(child, u16(std::min(60000, int(entries[i].ply) + 1)), nullptr)) return true;
	}
	return false;
}

// 既存局面 P から、両者が駒を1つ動かしてそのまま戻す 4 手の循環 P→A→B→C→P を作り、A・B・C を登録する。
// convert は合法手を全部見るので、局面を登録するだけで循環の辺ができる（王手が絡めば連続王手の循環にもなる）。
bool add_cycle() {
	for (int attempt = 0; attempt < 200; ++attempt) {
		const u32 i = u32(uni(0, int(entries.size()) - 1));
		if (!alive[i]) continue;
		Position pos; StateInfo si;
		pos.set(entry_sfen(entries[i]) + " " + std::to_string(entries[i].ply), &si);
		// 取らない・成らない・打たない手だけが、逆向きに戻せる。
		auto reversible = [&](Move m) { return !m.is_drop() && !m.is_promote() && !pos.capture(m) && type_of(pos.moved_piece_before(m)) != PAWN
			&& type_of(pos.moved_piece_before(m)) != LANCE && type_of(pos.moved_piece_before(m)) != KNIGHT; };
		auto pick = [&](Move& out) {
			std::vector<Move> c;
			for (auto m : MoveList<LEGAL_ALL>(pos)) if (reversible(m)) c.push_back(m);
			if (c.empty()) return false;
			// 王手になる手を優先する
			std::vector<Move> chk;
			for (auto m : c) if (pos.gives_check(m)) chk.push_back(m);
			auto& pool = (!chk.empty() && chance(p_check)) ? chk : c;
			out = pool[size_t(uni(0, int(pool.size()) - 1))];
			return true;
		};
		auto back = [&](Move m, Move& out) { // m を戻す手が合法か
			for (auto x : MoveList<LEGAL_ALL>(pos))
				if (!x.is_drop() && !x.is_promote() && x.from_sq() == m.to_sq() && x.to_sq() == m.from_sq() && !pos.capture(x)) { out = x; return true; }
			return false;
		};
		Move m1, m2, r1, r2;
		StateInfo s1, s2, s3;
		if (!pick(m1)) continue;
		pos.do_move(m1, s1);
		const std::string a = strip_ply(pos.sfen());
		if (!pick(m2) || m2.from_sq() == m1.to_sq()) continue;
		pos.do_move(m2, s2);
		const std::string b = strip_ply(pos.sfen());
		if (!back(m1, r1)) continue;
		pos.do_move(r1, s3);
		const std::string c = strip_ply(pos.sfen());
		if (!back(m2, r2)) continue;
		const u16 ply = entries[i].ply;
		bool any = add_position(a, u16(ply + 1), nullptr);
		any = add_position(b, u16(ply + 2), nullptr) || any;
		any = add_position(c, u16(ply + 3), nullptr) || any;
		if (any) return true;
	}
	return false;
}

void modify_random() {
	for (int attempt = 0; attempt < 100; ++attempt) {
		const u32 i = u32(uni(0, int(entries.size()) - 1));
		if (!alive[i]) continue;
		Entry& e = entries[i];
		const int kind = uni(0, 5);
		if (kind == 0 && e.moves.size() >= 2) std::swap(e.moves[0], e.moves[size_t(uni(1, int(e.moves.size()) - 1))]);      // 順序だけ
		else if (kind == 1) e.moves[size_t(uni(0, int(e.moves.size()) - 1))].value = random_value();                       // 評価値
		else if (kind == 2 && e.moves.size() >= 2) e.moves.pop_back();                                                    // 手を削る
		else if (kind == 3) e.ply = u16(e.ply % 500 + 1);                                                                  // ply だけ
		else if (kind == 4) {                                                                                             // 手を足す
			Entry fresh;
			if (!make_entry(entry_sfen(e), e.ply, fresh, nullptr)) continue;
			for (const auto& m : fresh.moves)
				if (std::find_if(e.moves.begin(), e.moves.end(), [&](const RawMove& x) { return x.move == m.move; }) == e.moves.end()) { e.moves.push_back(m); break; }
		} else if (kind == 5) e.moves[size_t(uni(0, int(e.moves.size()) - 1))].depth ^= 1;                                  // depth だけ（petad は無視する）
		else continue;
		return;
	}
}

void delete_random() {
	for (int attempt = 0; attempt < 100; ++attempt) {
		const u32 i = u32(uni(0, int(entries.size()) - 1));
		if (!alive[i]) continue;
		alive[i] = 0;
		return;
	}
}

void put(u8* p, u64 v, int n) { for (int i = 0; i < n; ++i) { p[i] = u8(v); v >>= 8; } }

bool write_ybb(const std::string& path, bool with_depth) {
	std::vector<u32> order;
	for (u32 i = 0; i < entries.size(); ++i) if (alive[i]) order.push_back(i);
	std::sort(order.begin(), order.end(), [](u32 a, u32 b) { return std::memcmp(entries[a].packed.data, entries[b].packed.data, 32) < 0; });
	for (size_t k = 1; k < order.size(); ++k)
		if (!std::memcmp(entries[order[k - 1]].packed.data, entries[order[k]].packed.data, 32)) { std::printf("duplicate packed sfen\n"); return false; }
	const int ms = with_depth ? 6 : 4;
	std::vector<u8> head(32 + order.size() * 44), body;
	static const char magic[16] = {'Y','A','N','E','-','B','I','N','B','O','O','K','-','V','1','\0'};
	std::memcpy(head.data(), magic, 16);
	put(&head[16], order.size(), 8);
	put(&head[24], with_depth ? 1 : 0, 8);
	for (size_t k = 0; k < order.size(); ++k) {
		const Entry& e = entries[order[k]];
		u8* p = &head[32 + k * 44];
		std::memcpy(p, e.packed.data, 32);
		put(p + 32, body.size(), 8);
		put(p + 40, e.ply, 2);
		put(p + 42, e.moves.size(), 2);
		for (const auto& m : e.moves) {
			u8 rec[6];
			put(rec, m.move, 2); put(rec + 2, u16(m.value), 2); put(rec + 4, m.depth, 2);
			body.insert(body.end(), rec, rec + ms);
		}
	}
	FILE* f = std::fopen(path.c_str(), "wb");
	if (!f) return false;
	const bool ok = std::fwrite(head.data(), 1, head.size(), f) == head.size() && std::fwrite(body.data(), 1, body.size(), f) == body.size();
	return std::fclose(f) == 0 && ok;
}

} // namespace

int main(int argc, char** argv) {
	if (argc < 2) { std::printf("usage: ybb_gen OUT_PREFIX [positions=N generations=G add=A delete=D modify=M seed=S depth=0|1 check=P tie=W cycles=C lean=0|1]\n"); return 2; }
	const std::string prefix = argv[1];
	std::map<std::string, double> opt = {{"positions", 20000}, {"generations", 1}, {"add", 200}, {"delete", 50}, {"modify", 100}, {"seed", 1}, {"depth", 0}, {"check", 0.3}, {"tie", 10}, {"cycles", 0}, {"lean", 0}};
	for (int a = 2; a < argc; ++a) {
		const std::string s = argv[a];
		const auto eq = s.find('=');
		if (eq == std::string::npos || !opt.count(s.substr(0, eq))) { std::printf("unknown option %s\n", s.c_str()); return 2; }
		opt[s.substr(0, eq)] = std::atof(s.c_str() + eq + 1);
	}
	Bitboards::init();
	Position::init();
	rng.seed(u64(opt["seed"]));
	p_check = opt["check"];
	tie_step = std::max(1, int(opt["tie"]));
	const size_t target = size_t(opt["positions"]);
	lean = opt["lean"] != 0;

	// 根: 平手の初期局面と、持ち駒が多く王手が掛かりやすい局面（王手の循環・千日手を出すため）。
	const std::vector<std::string> roots = {
		"lnsgkgsnl/1r5b1/ppppppppp/9/9/9/PPPPPPPPP/1B5R1/LNSGKGSNL b -",
		"4k4/9/4p4/9/9/9/4P4/9/4K4 b RB2G2S2N2L8Prb2g2s2n2l8p",
		"3gkg3/9/9/9/9/9/9/9/3GKG3 w RBSNLPrbsnlp",
		"ln1g1g1nl/1ks4r1/1pppp1bpp/p4pp2/9/P1P1P4/1P1PSPPPP/1BK1G2R1/LNSG3NL b -",
		"7kl/6sg1/5pnpp/9/9/9/9/9/K8 b R2Gr2b3s3n3l15p",
	};
	if (!lean) {
		std::vector<std::pair<std::string, u16>> frontier;
		for (const auto& r : roots) frontier.emplace_back(r, u16(1));
		while (entries.size() < target && !frontier.empty()) {
			// 幅優先に近いが、ときどき深い側を選んで長い一本道も作る。
			const size_t i = chance(0.3) ? frontier.size() - 1 - size_t(uni(0, int(std::min<size_t>(frontier.size(), 8)) - 1)) : size_t(uni(0, int(frontier.size()) - 1));
			auto item = frontier[i];
			frontier[i] = frontier.back(); frontier.pop_back();
			std::vector<std::pair<std::string, u16>> children;
			if (add_position(item.first, item.second, &children))
				for (auto& c : children) frontier.push_back(std::move(c));
		}
	} else {
		// 同じ進め方で、待ち行列の局面を 32 バイトの符号で持つ。
		struct Item { PackedSfen packed; u16 ply; };
		auto pack = [](const std::string& sfen_no_ply, u16 ply) {
			Position pos; StateInfo si;
			pos.set(sfen_no_ply + " " + std::to_string(ply), &si);
			Item it; pos.sfen_pack(it.packed); it.ply = ply;
			return it;
		};
		std::vector<Item> frontier;
		for (const auto& r : roots) frontier.push_back(pack(r, u16(1)));
		while (entries.size() < target && !frontier.empty()) {
			const size_t i = chance(0.3) ? frontier.size() - 1 - size_t(uni(0, int(std::min<size_t>(frontier.size(), 8)) - 1)) : size_t(uni(0, int(frontier.size()) - 1));
			const Item item = frontier[i];
			frontier[i] = frontier.back(); frontier.pop_back();
			std::vector<std::pair<std::string, u16>> children;
			if (add_position(strip_ply(Position::sfen_unpack(item.packed)), item.ply, &children))
				for (auto& c : children) frontier.push_back(pack(c.first, c.second));
		}
	}
	const int generations = int(opt["generations"]);
	for (int g = 0; g < generations; ++g) {
		if (g) {
			for (int k = 0; k < int(opt["delete"]); ++k) delete_random();
			for (int k = 0; k < int(opt["modify"]); ++k) modify_random();
			for (int k = 0; k < int(opt["add"]); ++k) add_child_of_random();
			for (int k = 0; k < int(opt["cycles"]) / 20; ++k) add_cycle();
		}
		char name[32];
		std::snprintf(name, sizeof(name), "-%03d.ybb", g);
		if (!write_ybb(prefix + name, opt["depth"] != 0)) { std::printf("write failed\n"); return 1; }
		size_t live = 0;
		for (u8 a : alive) live += a;
		std::printf("%s%s positions %zu\n", prefix.c_str(), name, live);
	}
	return 0;
}
