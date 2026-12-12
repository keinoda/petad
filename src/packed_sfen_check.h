// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 478 (shuhei-kc)
//
// ハフマン符号の表（CODE / BITS）と読む順序は、やねうら王 (https://github.com/yaneurao/YaneuraOu、GPL v3) の
// source/extra/sfen_packer.cpp (commit 0f421391ae311df9df57dcfcb2b4a78a1972bdf8) の huffman_table と復号処理に合わせて写したもの
// （2026-12-12）。検査の処理は独自に書いた。THIRD_PARTY_NOTICES.md を参照。
//
// PackedSfen（32バイト）が、やねうら王の復号処理へ渡してよい形をしているかを確かめる。
//
// upstream の復号（extra/sfen_packer.cpp）は入力を信用していて、壊れたバイト列を渡すと
// 盤の外へ書き込んだり、256ビットを越えて読み続けたりする（プロセスが落ちる）。
// snapshot が壊れていた場合に常駐を落とさず、明示的なエラーにするため、渡す前にここで確かめる。
//
// 確かめるのは「形」だけ:
//   - ビット列が符号表どおりに読め、ちょうど256ビットで終わる
//   - 玉が先後とも盤上にあり、同じ升にない
//   - 駒種ごとの枚数（盤上 + 手駒 + 駒箱）が1組の枚数を越えない
// 二歩・行き所のない駒・王手放置などの将棋としての正しさは見ない（upstream も見ない。出力の正しさは oracle との照合で確かめる）。
//
// やねうら王には依存しない（符号表は upstream と同じ値を写してある。test/fast_check_test が upstream の例と突き合わせる）。
#pragma once

#include <cstdint>

namespace petad {

// 問題がなければ nullptr、あれば理由（英語の短い文）を返す。
inline const char* packed_sfen_problem(const uint8_t data[32]) {
	int cursor = 0;
	bool overrun = false;
	auto bit = [&]() -> int {
		if (cursor >= 256) { overrun = true; return 0; }
		const int b = (data[cursor >> 3] >> (cursor & 7)) & 1;
		++cursor;
		return b;
	};
	auto bits = [&](int n) { int v = 0; for (int i = 0; i < n; ++i) v |= bit() << i; return v; };

	// 駒種: 0 なし, 1 歩, 2 香, 3 桂, 4 銀, 5 角, 6 飛, 7 金（upstream の huffman_table と同じ並び）
	static const int CODE[8] = {0x00, 0x01, 0x03, 0x0b, 0x07, 0x1f, 0x3f, 0x0f};
	static const int BITS[8] = {1, 2, 4, 4, 4, 6, 6, 5};
	static const int LIMIT[8] = {0, 18, 4, 4, 4, 2, 2, 4};
	enum { GOLD = 7, SILVER = 4 };
	int count[8] = {0, 0, 0, 0, 0, 0, 0, 0};

	bit(); // 手番
	const int king_black = bits(7), king_white = bits(7);
	if (king_black >= 81 || king_white >= 81) return "a king is not on the board";
	if (king_black == king_white) return "both kings are on the same square";

	// 盤上の駒
	for (int sq = 0; sq < 81; ++sq) {
		if (sq == king_black || sq == king_white) continue;
		int code = 0, n = 0, piece = -1;
		while (piece < 0) {
			code |= bit() << n;
			++n;
			if (overrun) return "the board does not fit in 256 bits";
			for (int p = 0; p < 8; ++p) if (CODE[p] == code && BITS[p] == n) { piece = p; break; }
			if (piece < 0 && n >= 6) return "unknown piece code on the board";
		}
		if (piece == 0) continue;
		if (piece != GOLD) bit(); // 成り
		bit();                    // 先後
		if (overrun) return "the board does not fit in 256 bits";
		if (++count[piece] > LIMIT[piece]) return "too many pieces of one kind";
	}

	// 手駒と駒箱（256ビットに達するまで）。符号は盤上の符号から最初の1ビットを除いたもの。
	while (cursor < 256) {
		int code = 0, n = 0, piece = -1;
		while (piece < 0) {
			code |= bit() << n;
			++n;
			if (overrun) return "the pieces in hand do not end at 256 bits";
			for (int p = 1; p < 8; ++p) if ((CODE[p] >> 1) == code && BITS[p] - 1 == n) { piece = p; break; }
			if (piece < 0 && n >= 5) return "unknown piece code in hand";
		}
		int promoted = 0;
		if (piece != GOLD) promoted = bit();
		const int white = bit();
		if (overrun) return "the pieces in hand do not end at 256 bits";
		// 成りフラグつきは駒箱の駒。駒箱の金は「後手の成銀」として書かれる（upstream / cshogi の取り決め）。
		if (promoted && piece == SILVER && white) piece = GOLD;
		if (++count[piece] > LIMIT[piece]) return "too many pieces of one kind";
	}
	if (cursor != 256 || overrun) return "the pieces in hand do not end at 256 bits";
	return nullptr;
}

} // namespace petad
