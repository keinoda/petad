// e2e 試験用の定跡（通常DBの snapshot。書式は ybb.py の冒頭）を、やねうら王の指し手生成で作る・検査する。
// やねうら王のソースと一緒にビルドする（setup_linux.sh）。fixture を作り直すときだけ要る。
//
//   gen_fixture SEED POSITIONS PLAYOUT_PLIES OUT.ybb [CLOSURE_PERCENT] > OUT.txt     作る
//   gen_fixture check IN.txt OUT.ybb                                                 検査する
//
// 作る: 既知の局面から合法手を数手選んで評価値を付け、選んだ手の先を新しい局面として足していく。
//   PLAYOUT_PLIES が 0 なら平手から広げる。1以上なら、平手からその手数だけ乱数で進めた局面をいくつか作り、
//   そこからも広げる（持ち駒・王手・成りが多い形になる）。
//   王手になる手と既知の局面へ戻る手を選びやすくしたうえで、次の構造を埋め込む。
//     千日手の4手循環 / 連続王手の4手循環 / 合流 /
//     閉じた部分グラフ（双方が数枚の駒を往復させるだけで届く局面を全部入れる。CLOSURE_PERCENT はその頻度）
//   構造ごとに評価値の偏りを決め、循環が最善になる形（depth が 9999 に飽和する）と、同点が多い形を混ぜる。
//   標準出力に本文、OUT.ybb に同じ内容の YBB（やねうら王の sfen_pack で作る）を書く。
// 検査する: 手で書いた fixture の局面と指し手が合法かを確かめ、同じ内容の YBB を書く。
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
#include <vector>

using namespace YaneuraOu;
using std::string;
using std::vector;

struct Rec { string sfen; int ply; vector<std::pair<Move, int>> moves; PackedSfen packed; };

static string trimmed(string sfen) { StringExtension::trim_number_inplace(sfen); return sfen; }
// 反転等価をまとめるための正規形（後手番の形、手数なし）。
static string canonical(const string& sfen) {
	string s = trimmed(sfen);
	return s.find(" b ") != string::npos ? trimmed(Position::sfen_to_flipped_sfen(s + " 1")) : s;
}
static void put(FILE* f, unsigned long long v, int n) { for (int i = 0; i < n; ++i) { fputc(int(v & 0xff), f); v >>= 8; } }

// YBB（flags=0、1手4バイト）。PackedSfen の昇順（同じ局面が複数あれば入力順）。
static bool write_ybb(const vector<Rec>& recs, const char* path) {
	vector<size_t> order(recs.size());
	for (size_t i = 0; i < order.size(); ++i) order[i] = i;
	std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return std::memcmp(recs[a].packed.data, recs[b].packed.data, 32) < 0; });
	FILE* f = fopen(path, "wb");
	if (!f) { fprintf(stderr, "cannot write %s\n", path); return false; }
	fwrite("YANE-BINBOOK-V1\0", 1, 16, f);
	put(f, recs.size(), 8); put(f, 0, 8);
	unsigned long long off = 0;
	for (size_t i : order) {
		fwrite(recs[i].packed.data, 1, 32, f);
		put(f, off, 8); put(f, (unsigned long long)recs[i].ply, 2); put(f, recs[i].moves.size(), 2);
		off += recs[i].moves.size() * 4;
	}
	for (size_t i : order)
		for (auto& mv : recs[i].moves) { put(f, mv.first.to_move16().raw(), 2); put(f, (unsigned long long)(unsigned short)(short)mv.second, 2); }
	return fclose(f) == 0;
}

// 手で書いた fixture の検査。局面が読めること、指し手が合法で重複が無いことを確かめる。
static int check(const char* in, const char* out) {
	FILE* f = fopen(in, "rb");
	if (!f) { fprintf(stderr, "cannot read %s\n", in); return 1; }
	Position pos;
	StateInfo si;
	vector<Rec> recs;
	char buf[1024];
	int line = 0, errors = 0;
	while (fgets(buf, sizeof(buf), f)) {
		++line;
		string s(buf);
		while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
		if (s.empty() || s[0] == '#' || s.rfind("case ", 0) == 0 || s.rfind("snapshot ", 0) == 0 || s.rfind("expect ", 0) == 0) continue;
		if (s.rfind("sfen ", 0) == 0) {
			const string sfen = s.substr(5);
			pos.set(sfen, &si);
			if (pos.sfen() != sfen) { fprintf(stderr, "%s:%d: sfen does not round-trip: %s -> %s\n", in, line, sfen.c_str(), pos.sfen().c_str()); ++errors; }
			if (pos.pos_is_ok() == false) { fprintf(stderr, "%s:%d: position is not ok\n", in, line); ++errors; }
			Rec r;
			r.sfen = trimmed(sfen);
			r.ply = std::atoi(sfen.substr(sfen.rfind(' ') + 1).c_str());
			pos.sfen_pack(r.packed);
			recs.push_back(std::move(r));
			continue;
		}
		if (s[0] != ' ' || recs.empty()) { fprintf(stderr, "%s:%d: cannot read this line\n", in, line); ++errors; continue; }
		char usi[16]; int value = 0;
		if (sscanf(s.c_str(), " %15s %d", usi, &value) != 2) { fprintf(stderr, "%s:%d: cannot read this move\n", in, line); ++errors; continue; }
		Rec& r = recs.back();
		pos.set(r.sfen + " " + std::to_string(r.ply), &si);
		Move found = Move::none();
		for (auto em : MoveList<LEGAL_ALL>(pos)) if (to_usi_string(Move(em)) == usi) found = em;
		if (found == Move::none()) { fprintf(stderr, "%s:%d: illegal move %s in %s\n", in, line, usi, r.sfen.c_str()); ++errors; continue; }
		for (auto& mv : r.moves) if (mv.first == found) fprintf(stderr, "%s:%d: note: duplicate move %s\n", in, line, usi); // 試験でわざと入れることがある
		r.moves.emplace_back(found, value);
	}
	fclose(f);
	for (auto& r : recs) if (r.moves.empty()) { fprintf(stderr, "%s: position without moves: %s\n", in, r.sfen.c_str()); ++errors; }
	if (errors) return 1;
	fprintf(stderr, "%s: %zu positions ok\n", in, recs.size());
	return write_ybb(recs, out) ? 0 : 1;
}

int main(int argc, char** argv) {
	if (argc < 4 || (argc < 5 && string(argv[1]) != "check")) {
		fprintf(stderr, "usage: gen_fixture SEED POSITIONS PLAYOUT_PLIES OUT.ybb [CLOSURE_PERCENT] > OUT.txt\n       gen_fixture check IN.txt OUT.ybb\n");
		return 2;
	}
	Bitboards::init();
	Position::init();
	if (string(argv[1]) == "check") return check(argv[2], argv[3]);
	std::mt19937_64 rng(std::strtoull(argv[1], nullptr, 10));
	const size_t target = std::strtoull(argv[2], nullptr, 10);
	const int playout = std::atoi(argv[3]);
	auto uni = [&](int lo, int hi) { return int(lo + rng() % (unsigned long long)(hi - lo + 1)); };
	auto chance = [&](double p) { return double(rng() >> 11) / 9007199254740992.0 < p; };

	Position pos;
	std::map<string, int> known; // 正規形 → 1（展開待ち）/ 2（記録済み）
	vector<std::pair<string, int>> frontier; // (sfen 手数なし, ply)
	auto add = [&](const string& sfen, int ply) {
		string c = canonical(sfen);
		if (known.count(c)) return;
		known[c] = 1;
		frontier.emplace_back(trimmed(sfen), ply);
	};
	{
		StateInfo si;
		pos.set_hirate(&si);
		add(pos.sfen(), 1);
		for (int k = 0; playout > 0 && k < 6; ++k) {
			vector<StateInfo> states(size_t(playout) + 2);
			pos.set_hirate(&states[0]);
			int ply = 1;
			for (int d = 0; d < playout + k * 7; ++d) {
				MoveList<LEGAL_ALL> ml(pos);
				if (ml.size() == 0) break;
				if (size_t(d + 1) >= states.size()) break;
				// 駒を取る手と王手を選びやすくして、持ち駒のある形にする。
				Move best = ml.begin()[uni(0, int(ml.size()) - 1)];
				for (int t = 0; t < 3; ++t) {
					Move m = ml.begin()[uni(0, int(ml.size()) - 1)];
					if (pos.piece_on(m.to_sq()) != NO_PIECE || pos.gives_check(m)) { best = m; break; }
				}
				pos.do_move(best, states[size_t(d) + 1]);
				++ply;
			}
			if (MoveList<LEGAL_ALL>(pos).size()) add(pos.sfen(), ply);
		}
	}
	// 構造の埋め込み: 展開時に必ず入れる手（正規形 → 手の一覧）。向き（手番）が保存済みの sfen と同じときだけ使う。
	std::map<string, vector<Move>> forced;
	// 構造ごとの評価値の偏り（正規形 → 0..3）。循環の全局面で同じにしないと、循環が最善にならない。
	std::map<string, int> bias_of;
	// その局面にまだ手を足せるか（未知か、展開待ちで向きが同じ）。
	auto can_force = [&](const string& sfen) {
		string c = canonical(sfen);
		auto it = known.find(c);
		if (it == known.end()) return true;
		if (it->second != 1) return false; // 記録済み・詰み
		for (auto& f : frontier) if (canonical(f.first) == c) return f.first == trimmed(sfen);
		return false;
	};
	int structure_bias = 0;
	vector<string> urgent; // 構造の局面は先に展開する（親だけ・子だけが定跡に入るのを避ける）
	auto force = [&](const string& sfen, int ply, Move m) {
		string c = canonical(sfen);
		if (!known.count(c)) add(sfen, ply);
		forced[c].push_back(m);
		bias_of.emplace(c, structure_bias);
		urgent.push_back(c);
	};
	auto quiet = [&](const Position& p, Move m) { return !m.is_drop() && !m.is_promote() && p.piece_on(m.to_sq()) == NO_PIECE; };
	auto find_back = [&](const Position& p, Move m, Move& out) { // m を戻す手（同じ駒を元の升へ）
		for (auto em : MoveList<LEGAL_ALL>(p)) { Move r = em; if (!r.is_drop() && !r.is_promote() && r.from_sq() == m.to_sq() && r.to_sq() == m.from_sq() && p.piece_on(r.to_sq()) == NO_PIECE) { out = r; return true; } }
		return false;
	};
	// 千日手の4手循環: a, b, a の戻し, b の戻し。
	auto inject_repetition = [&](const string& sfen, int ply) {
		StateInfo s0, s1, s2, s3, s4;
		pos.set(sfen + " " + std::to_string(ply), &s0);
		const string c0 = canonical(pos.sfen());
		vector<Move> as;
		for (auto em : MoveList<LEGAL_ALL>(pos)) if (quiet(pos, em) && !pos.gives_check(em)) as.push_back(em);
		if (as.empty()) return;
		Move a = as[size_t(uni(0, int(as.size()) - 1))];
		pos.do_move(a, s1);
		const string f1 = pos.sfen();
		vector<Move> bs;
		for (auto em : MoveList<LEGAL_ALL>(pos)) if (quiet(pos, em) && !pos.gives_check(em)) bs.push_back(em);
		if (bs.empty()) return;
		Move b = bs[size_t(uni(0, int(bs.size()) - 1))];
		pos.do_move(b, s2);
		const string f2 = pos.sfen();
		Move ra, rb;
		if (!find_back(pos, a, ra)) return;
		pos.do_move(ra, s3);
		const string f3 = pos.sfen();
		if (!find_back(pos, b, rb)) return;
		pos.do_move(rb, s4);
		if (canonical(pos.sfen()) != c0) return;
		if (!can_force(f1) || !can_force(f2) || !can_force(f3)) return;
		forced[c0].push_back(a); bias_of.emplace(c0, structure_bias);
		force(f1, ply + 1, b); force(f2, ply + 2, ra); force(f3, ply + 3, rb);
	};
	// 連続王手の4手循環: 王手 a, 逃げ k, 王手 a2, 逃げ k2 で元の局面。逃げる側は王手を返さない（双方王手の循環を避ける）。
	auto inject_perpetual = [&](const string& sfen, int ply) {
		StateInfo s0, s1, s2, s3, s4;
		pos.set(sfen + " " + std::to_string(ply), &s0);
		const string c0 = canonical(pos.sfen());
		int budget = 4000;
		for (auto e1 : MoveList<LEGAL_ALL>(pos)) {
			Move a = e1;
			if (!pos.gives_check(a)) continue;
			pos.do_move(a, s1);
			const string f1 = pos.sfen();
			for (auto e2 : MoveList<LEGAL_ALL>(pos)) {
				Move k = e2;
				if (pos.gives_check(k)) continue;
				pos.do_move(k, s2);
				const string f2 = pos.sfen();
				for (auto e3 : MoveList<LEGAL_ALL>(pos)) {
					Move a2 = e3;
					if (!pos.gives_check(a2)) continue;
					pos.do_move(a2, s3);
					const string f3 = pos.sfen();
					for (auto e4 : MoveList<LEGAL_ALL>(pos)) {
						Move k2 = e4;
						if (--budget < 0) break;
						if (pos.gives_check(k2)) continue;
						pos.do_move(k2, s4);
						const bool hit = canonical(pos.sfen()) == c0;
						pos.undo_move(k2);
						if (!hit || !can_force(f1) || !can_force(f2) || !can_force(f3)) continue;
						forced[c0].push_back(a); bias_of.emplace(c0, structure_bias);
						force(f1, ply + 1, k); force(f2, ply + 2, a2); force(f3, ply + 3, k2);
						pos.undo_move(a2); pos.undo_move(k); pos.undo_move(a);
						return true;
					}
					pos.undo_move(a2);
					if (budget < 0) break;
				}
				pos.undo_move(k);
				if (budget < 0) break;
			}
			pos.undo_move(a);
			if (budget < 0) break;
		}
		return false;
	};
	// 合流: 手番側の a, c を、相手の b を挟んで2通りの順で指す。
	auto inject_transposition = [&](const string& sfen, int ply) {
		StateInfo s0, s1, s2, s3;
		pos.set(sfen + " " + std::to_string(ply), &s0);
		const string c0 = canonical(pos.sfen());
		vector<Move> ms;
		for (auto em : MoveList<LEGAL_ALL>(pos)) if (quiet(pos, em) && !pos.gives_check(em)) ms.push_back(em);
		if (ms.size() < 2) return;
		Move a = ms[size_t(uni(0, int(ms.size()) - 1))], c = ms[size_t(uni(0, int(ms.size()) - 1))];
		if (a == c || a.from_sq() == c.from_sq() || a.to_sq() == c.to_sq() || a.to_sq() == c.from_sq() || c.to_sq() == a.from_sq()) return;
		auto path = [&](Move x, Move y, Move16& b16, bool choose) {
			pos.set(sfen + " " + std::to_string(ply), &s0);
			pos.do_move(x, s1);
			const string f1 = pos.sfen();
			Move b = Move::none();
			vector<Move> bs;
			for (auto em : MoveList<LEGAL_ALL>(pos)) { Move m = em; if (choose ? (quiet(pos, m) && !pos.gives_check(m)) : m.to_move16() == b16) bs.push_back(m); }
			if (bs.empty()) return false;
			b = bs[size_t(uni(0, int(bs.size()) - 1))];
			b16 = b.to_move16();
			pos.do_move(b, s2);
			const string f2 = pos.sfen();
			Move y2 = Move::none();
			for (auto em : MoveList<LEGAL_ALL>(pos)) { Move m = em; if (m.to_move16() == y.to_move16()) y2 = m; }
			if (y2 == Move::none() || !can_force(f1) || !can_force(f2)) return false;
			forced[c0].push_back(x); bias_of.emplace(c0, structure_bias);
			force(f1, ply + 1, b); force(f2, ply + 2, y2);
			return true;
		};
		Move16 b16 = Move16::none();
		if (path(a, c, b16, true)) path(c, a, b16, false);
	};
	// 閉じた部分グラフ: 双方が数枚の駒を2升の間で往復させるだけの手で届く局面を全部入れる（循環だらけになる）。
	auto inject_closure = [&](const string& sfen, int ply) {
		StateInfo s0, s1;
		pos.set(sfen + " " + std::to_string(ply), &s0);
		const string c0 = canonical(pos.sfen());
		const Color us = pos.side_to_move();
		vector<std::pair<Square, Square>> pairs[2];
		vector<Square> used;
		auto pick = [&](vector<std::pair<Square, Square>>& out, int k) {
			vector<Move> ms;
			for (auto em : MoveList<LEGAL_ALL>(pos)) { Move m = em; if (quiet(pos, m) && !pos.gives_check(m) && type_of(pos.piece_on(m.from_sq())) != PAWN) ms.push_back(m); }
			for (size_t i = ms.size(); i > 1; --i) std::swap(ms[i - 1], ms[size_t(rng() % i)]); // std::shuffle は処理系で結果が変わるので使わない
			for (Move m : ms) {
				if (int(out.size()) >= k) break;
				if (std::find(used.begin(), used.end(), m.from_sq()) != used.end() || std::find(used.begin(), used.end(), m.to_sq()) != used.end()) continue;
				used.push_back(m.from_sq()); used.push_back(m.to_sq());
				out.emplace_back(m.from_sq(), m.to_sq());
			}
			return !out.empty();
		};
		if (!pick(pairs[0], uni(1, 3))) return false;
		{
			Move first = Move::none();
			for (auto em : MoveList<LEGAL_ALL>(pos)) { Move m = em; if (!m.is_drop() && m.from_sq() == pairs[0][0].first && m.to_sq() == pairs[0][0].second && !m.is_promote()) first = m; }
			if (first == Move::none()) return false;
			pos.do_move(first, s1);
			const bool ok = !pos.in_check() && pick(pairs[1], uni(1, 3));
			pos.undo_move(first);
			if (!ok) return false;
		}
		struct St { string sfen; int ply; vector<Move> ms; };
		vector<St> sts;
		std::map<string, size_t> idx;
		sts.push_back({trimmed(sfen), ply, {}});
		idx[c0] = 0;
		for (size_t i = 0; i < sts.size(); ++i) {
			if (sts.size() > 80) return false;
			StateInfo a, b;
			pos.set(sts[i].sfen + " " + std::to_string(sts[i].ply), &a);
			if (pos.in_check()) return false;
			const auto& allowed = pairs[pos.side_to_move() == us ? 0 : 1];
			vector<Move> ms;
			for (auto em : MoveList<LEGAL_ALL>(pos)) {
				Move m = em;
				if (!quiet(pos, m) || pos.gives_check(m)) continue;
				for (auto& pr : allowed)
					if ((m.from_sq() == pr.first && m.to_sq() == pr.second) || (m.from_sq() == pr.second && m.to_sq() == pr.first)) { ms.push_back(m); break; }
			}
			if (ms.empty()) return false;
			for (Move m : ms) {
				pos.do_move(m, b);
				const string f = trimmed(pos.sfen());
				pos.undo_move(m);
				auto it = idx.find(canonical(f));
				if (it == idx.end()) { idx[canonical(f)] = sts.size(); sts.push_back({f, sts[i].ply + 1, {}}); }
				else if (sts[it->second].sfen != f) return false; // 反転すると同じになる形は使わない
			}
			sts[i].ms = ms;
		}
		for (size_t i = 1; i < sts.size(); ++i) if (!can_force(sts[i].sfen)) return false;
		for (Move m : sts[0].ms) forced[c0].push_back(m);
		bias_of.emplace(c0, structure_bias);
		for (size_t i = 1; i < sts.size(); ++i) for (Move m : sts[i].ms) force(sts[i].sfen, sts[i].ply, m);
		return true;
	};
	const double closure_rate = argc > 5 ? std::atof(argv[5]) / 100.0 : 0.02;
	static const int palette[] = {0, 0, 50, -50, 100, -100, 100, 300, -300, 800, -800, 2000, -2000, 31999, -31999, 32000, -32000};
	vector<Rec> recs;
	while ((recs.size() < target || !urgent.empty()) && !frontier.empty()) {
		// 新しい局面を選びやすくする（深く進む）一方で、古い局面も残す（幅を持たせる）。
		size_t at = chance(0.6) ? frontier.size() - 1 - size_t(uni(0, int(std::min<size_t>(frontier.size(), 8)) - 1)) : size_t(uni(0, int(frontier.size()) - 1));
		while (!urgent.empty()) {
			const string c = urgent.back();
			urgent.pop_back();
			size_t k = frontier.size();
			while (k-- > 0) if (canonical(frontier[k].first) == c) break;
			if (k < frontier.size()) { at = k; break; }
		}
		auto [sfen, ply] = frontier[at];
		frontier.erase(frontier.begin() + std::ptrdiff_t(at));
		StateInfo si;
		pos.set(sfen + " " + std::to_string(ply), &si);
		if (MoveList<LEGAL_ALL>(pos).size() == 0) { known[canonical(sfen)] = 0; continue; } // 詰み。定跡には入れない
		if (!pos.in_check() && !forced.count(canonical(sfen))) {
			structure_bias = uni(0, 3);
			if (chance(closure_rate) && inject_closure(sfen, ply)) {}
			else if (chance(0.5) && inject_perpetual(sfen, ply)) {}
			else if (chance(0.10)) inject_repetition(sfen, ply);
			else if (chance(0.08)) inject_transposition(sfen, ply);
		}
		pos.set(sfen + " " + std::to_string(ply), &si);
		MoveList<LEGAL_ALL> ml(pos);
		Rec r;
		r.sfen = sfen; r.ply = ply;
		pos.sfen_pack(r.packed);
		// 重みを付けて、重複なしで数手選ぶ。
		vector<std::pair<double, Move>> cand;
		for (auto em : ml) {
			Move m = em;
			double w = 1.0;
			if (pos.gives_check(m)) w *= 6;
			StateInfo s2;
			pos.do_move(m, s2);
			auto it = known.find(canonical(pos.sfen()));
			if (it != known.end() && it->second) w *= 8; // 既知の局面へ行く手
			pos.undo_move(m);
			cand.emplace_back(w, m);
		}
		vector<Move> must;
		{
			auto it = forced.find(canonical(sfen));
			if (it != forced.end()) for (Move m : it->second) if (std::find(must.begin(), must.end(), m) == must.end()) must.push_back(m);
		}
		int want = std::min<int>(int(cand.size()), int(must.size()) + (chance(0.15) ? uni(5, 9) : uni(1, 4)));
		// 構造（循環・合流）の局面では、他の手を悪くして構造の手が選ばれやすくする。0 は千日手の値と同点。
		// 0: そのまま 1: 全部0以下 2: 全部負（循環が最善になる） 3: 0 を多めに
		const int bias = must.empty() ? 0 : bias_of.count(canonical(sfen)) ? bias_of[canonical(sfen)] : 0;
		for (int k = 0; k < want; ++k) {
			size_t pick = 0;
			if (size_t(k) < must.size()) {
				for (; pick < cand.size(); ++pick) if (cand[pick].second == must[size_t(k)]) break;
				if (pick == cand.size()) continue; // 合法手に無い（向きが違うなど）
			} else {
				double total = 0;
				for (auto& c : cand) total += c.first;
				double x = double(rng() >> 11) / 9007199254740992.0 * total;
				for (; pick + 1 < cand.size(); ++pick) { if (x < cand[pick].first) break; x -= cand[pick].first; }
			}
			Move m = cand[pick].second;
			cand.erase(cand.begin() + std::ptrdiff_t(pick));
			int value = chance(0.5) ? palette[uni(0, int(sizeof(palette) / sizeof(palette[0])) - 1)] : uni(-6, 6) * 50;
			if (bias == 1 && value > 0) value = -value;
			if (bias == 2) value = value == 0 ? -50 : -std::abs(value);
			if (bias == 3) value = chance(0.6) ? 0 : -std::abs(value);
			r.moves.emplace_back(m, value);
			if (size_t(k) < must.size() || (bias != 2 && chance(0.75))) { // 偏り2では、構造の外へ出る手は leaf のままにする
				StateInfo s2;
				pos.do_move(m, s2);
				add(pos.sfen(), ply + 1);
				pos.undo_move(m);
			}
		}
		known[canonical(sfen)] = 2;
		recs.push_back(std::move(r));
	}
	if (getenv("GEN_DEBUG")) {
		std::map<string, int> in;
		for (auto& r : recs) in[canonical(r.sfen)] = 0;
		size_t edges = 0;
		for (auto& r : recs) {
			StateInfo si, s2;
			pos.set(r.sfen + " " + std::to_string(r.ply), &si);
			vector<Move> ms; for (auto em : MoveList<LEGAL_ALL>(pos)) ms.push_back(em);
			for (Move m : ms) { pos.do_move(m, s2); auto it = in.find(canonical(pos.sfen())); if (it != in.end()) { ++it->second; ++edges; } pos.undo_move(m); }
		}
		size_t orphans = 0; string ex;
		for (auto& r : recs) if (!in[canonical(r.sfen)]) { ++orphans; if (ex.empty() || orphans == 5) ex = r.sfen + " ply " + std::to_string(r.ply); }
		fprintf(stderr, "debug: records %zu edges %zu orphans %zu e.g. %s\n", recs.size(), edges, orphans, ex.c_str());
	}
	printf("# gen_fixture seed=%s positions=%zu playout=%d closure=%s\n", argv[1], recs.size(), playout, argc > 5 ? argv[5] : "2");
	for (auto& r : recs) {
		printf("sfen %s %d\n", r.sfen.c_str(), r.ply);
		for (auto& mv : r.moves) printf(" %s %d\n", to_usi_string(mv.first).c_str(), mv.second);
	}
	return write_ybb(recs, argv[4]) ? 0 : 1;
}
