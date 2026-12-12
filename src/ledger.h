// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 478 (shuhei-kc)
//
// checked 方式の世代ごとの記録（1世代1行の JSON Lines）と、累積の件数。
// 標準ライブラリと platform.h だけに依存する。
//
// 置き場所: <dir>/ledger-<label>.jsonl
//   - 追記のみ。1行は数 KB 以内（食い違いの詳細は別ファイルに、件数を限って書く）。
//   - 大きくなったら ledger-<label>.<時刻>.jsonl へ回し、古いものは決まった数だけ残す。
//   - 累積の件数は、同じ高速版 solver（fast_solver の識別子が同じ）の最後の行から引き継ぐ。
//     識別子が変われば 0 から数え直す（別の実装の実績を混ぜない）。
//     引き継ぐ前（記録先を用意できなかった間）にこのプロセスで数えた分は、引き継いだ値に足す（捨てない）。
// 記録に失敗しても solve は失敗させない（呼び出し側が応答に失敗を載せる）。
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "platform.h"

namespace petad {

inline std::string json_escape(const std::string& s) {
	std::string r;
	r.reserve(s.size() + 8);
	for (const char ch : s) {
		const unsigned char c = (unsigned char)ch;
		if (c == '"' || c == '\\') { r += '\\'; r += ch; }
		else if (c == '\n') r += "\\n";
		else if (c == '\r') r += "\\r";
		else if (c == '\t') r += "\\t";
		else if (c < 0x20) { char buf[8]; std::snprintf(buf, sizeof(buf), "\\u%04x", unsigned(c)); r += buf; }
		else r += ch;
	}
	return r;
}

inline std::string json_string(const std::string& s) { return "\"" + json_escape(s) + "\""; }

// text の中から "key":数値 を探す（start 以降で最初のもの）。見つからなければ false。
inline bool json_find_u64(const std::string& text, const std::string& key, uint64_t& value, size_t start = 0) {
	const std::string needle = "\"" + key + "\":";
	const size_t at = text.find(needle, start);
	if (at == std::string::npos) return false;
	const char* p = text.c_str() + at + needle.size();
	if (*p < '0' || *p > '9') return false;
	char* end = nullptr;
	value = std::strtoull(p, &end, 10);
	return end != p;
}

namespace ledger {

struct Counters {
	uint64_t generations = 0;             // 記録した solve の回数（checked 方式）
	uint64_t verified_generations = 0;    // 突き合わせを最後まで行えた世代
	uint64_t identical_generations = 0;   // そのうち完全に一致した世代
	uint64_t consecutive_identical = 0;   // 直近で連続して一致している世代数（一致以外が1つでも入ると 0）
	uint64_t verified_positions = 0;      // 突き合わせた局面数の累計
	uint64_t verified_edges = 0;          // 突き合わせた世代のグラフの手数の累計
	uint64_t mismatch = 0, fast_error = 0, crash = 0, timeout = 0, out_of_memory = 0, setup_failed = 0, skipped = 0, ref_failed = 0;

	// status は fastcheck::status_name の文字列か、"skipped" / "ref_failed"。
	void record(const std::string& status, uint64_t positions, uint64_t edges) {
		++generations;
		const bool identical = status == "identical", verified = identical || status == "mismatch";
		if (verified) { ++verified_generations; verified_positions += positions; verified_edges += edges; }
		if (identical) { ++identical_generations; ++consecutive_identical; } else consecutive_identical = 0;
		if (status == "mismatch") ++mismatch;
		else if (status == "fast_error") ++fast_error;
		else if (status == "crash") ++crash;
		else if (status == "timeout") ++timeout;
		else if (status == "out_of_memory") ++out_of_memory;
		else if (status == "setup_failed") ++setup_failed;
		else if (status == "skipped") ++skipped;
		else if (status == "ref_failed") ++ref_failed;
	}

	std::string json() const {
		return "{\"generations\":" + std::to_string(generations) + ",\"verified_generations\":" + std::to_string(verified_generations)
			+ ",\"identical_generations\":" + std::to_string(identical_generations) + ",\"consecutive_identical\":" + std::to_string(consecutive_identical)
			+ ",\"verified_positions\":" + std::to_string(verified_positions) + ",\"verified_edges\":" + std::to_string(verified_edges)
			+ ",\"mismatch\":" + std::to_string(mismatch) + ",\"fast_error\":" + std::to_string(fast_error) + ",\"crash\":" + std::to_string(crash)
			+ ",\"timeout\":" + std::to_string(timeout) + ",\"out_of_memory\":" + std::to_string(out_of_memory) + ",\"setup_failed\":" + std::to_string(setup_failed)
			+ ",\"skipped\":" + std::to_string(skipped) + ",\"ref_failed\":" + std::to_string(ref_failed) + "}";
	}

	// この件数（前の記録から引き継いだもの）の後に、later（その後で数えたもの）を続ける。
	void append(const Counters& later) {
		// later が全部一致なら連続一致はつながる。一致以外が1つでもあれば、later の末尾の連続だけが残る。
		consecutive_identical = later.identical_generations == later.generations ? consecutive_identical + later.consecutive_identical : later.consecutive_identical;
		generations += later.generations; verified_generations += later.verified_generations; identical_generations += later.identical_generations;
		verified_positions += later.verified_positions; verified_edges += later.verified_edges;
		mismatch += later.mismatch; fast_error += later.fast_error; crash += later.crash; timeout += later.timeout;
		out_of_memory += later.out_of_memory; setup_failed += later.setup_failed; skipped += later.skipped; ref_failed += later.ref_failed;
	}

	// json() の形を読み戻す。1項目でも欠けていれば false。
	bool parse(const std::string& text, size_t start) {
		Counters c;
		const bool ok = json_find_u64(text, "generations", c.generations, start) && json_find_u64(text, "verified_generations", c.verified_generations, start)
			&& json_find_u64(text, "identical_generations", c.identical_generations, start) && json_find_u64(text, "consecutive_identical", c.consecutive_identical, start)
			&& json_find_u64(text, "verified_positions", c.verified_positions, start) && json_find_u64(text, "verified_edges", c.verified_edges, start)
			&& json_find_u64(text, "mismatch", c.mismatch, start) && json_find_u64(text, "fast_error", c.fast_error, start) && json_find_u64(text, "crash", c.crash, start)
			&& json_find_u64(text, "timeout", c.timeout, start) && json_find_u64(text, "out_of_memory", c.out_of_memory, start)
			&& json_find_u64(text, "setup_failed", c.setup_failed, start) && json_find_u64(text, "skipped", c.skipped, start) && json_find_u64(text, "ref_failed", c.ref_failed, start);
		if (ok) *this = c;
		return ok;
	}
};

constexpr uint64_t ROTATE_BYTES = uint64_t(64) << 20;
constexpr size_t KEEP_ROTATED = 4;
constexpr uint64_t RESUME_TAIL_BYTES = uint64_t(1) << 20;

inline std::string sanitize_label(const std::string& raw) {
	std::string s;
	for (const char c : raw)
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') s += c;
	if (s.size() > 32) s.resize(32);
	return s.empty() ? std::string("default") : s;
}

class Ledger {
	std::string dir_, label_ = "default", fast_id_ = "unknown";
	bool enabled_ = false, resume_tried_ = false;
	std::string resume_note_;

	static std::string join(const std::string& dir, const std::string& name) {
		return (std::filesystem::path(dir) / name).string();
	}

	// 末尾の行から、同じ fast_solver の累積を引き継ぐ。
	// 記録先を用意できないまま solve が先に進んでいた場合、cumulative にはこのプロセスで数えた分が既に入っている。
	// それを上書きせず、引き継いだ値の後に続ける（記録できなかった世代の食い違いや異常を、累積から落とさない）。
	void try_resume() {
		if (resume_tried_) return;
		resume_tried_ = true;
		const std::string p = path();
		FILE* f = os::open_file(p, "rb");
		if (!f) { resume_note_ = "no previous ledger; counting from zero"; return; }
		std::string tail;
		if (!os::seek64(f, 0, SEEK_END)) {
			const int64_t size = os::tell64(f);
			const int64_t from = size > int64_t(RESUME_TAIL_BYTES) ? size - int64_t(RESUME_TAIL_BYTES) : 0;
			if (size > 0 && !os::seek64(f, from, SEEK_SET)) {
				tail.resize(size_t(size - from));
				const size_t got = std::fread(&tail[0], 1, tail.size(), f);
				tail.resize(got);
			}
		}
		std::fclose(f);
		const std::string want = "\"fast_solver\":\"" + json_escape(fast_id_) + "\"";
		size_t end = tail.size();
		while (end > 0) {
			size_t begin = tail.rfind('\n', end - 1);
			begin = begin == std::string::npos ? 0 : begin + 1;
			const std::string line = tail.substr(begin, end - begin);
			end = begin ? begin - 1 : 0;
			if (line.empty() || line.back() != '}' || line.find(want) == std::string::npos) continue;
			const size_t at = line.find("\"cumulative\":{");
			Counters c;
			if (at != std::string::npos && c.parse(line, at)) {
				const bool pending = cumulative.generations != 0;
				c.append(cumulative);
				cumulative = c;
				resume_note_ = pending ? "resumed cumulative counters from the previous ledger line and added the generations counted before the ledger became available"
					: "resumed cumulative counters from the previous ledger line";
				return;
			}
		}
		resume_note_ = "no previous line for this fast solver; counting from zero";
	}

	void rotate_if_large() {
		std::error_code ec;
		const std::string p = path();
		const auto size = std::filesystem::file_size(std::filesystem::path(p), ec);
		if (ec || size < ROTATE_BYTES) return;
		std::string stamp = os::utc_now_iso();
		for (char& c : stamp) if (c == ':') c = '-';
		std::filesystem::rename(std::filesystem::path(p), std::filesystem::path(join(dir_, "ledger-" + label_ + "." + stamp + ".jsonl")), ec);
		if (ec) return;
		// 古い順に並べ、KEEP_ROTATED 個を超えるぶんを消す。
		std::vector<std::string> old;
		const std::string prefix = "ledger-" + label_ + ".";
		for (std::filesystem::directory_iterator it(std::filesystem::path(dir_), ec), last; !ec && it != last; it.increment(ec)) {
			const std::string name = it->path().filename().string();
			if (name.size() > prefix.size() + 6 && name.compare(0, prefix.size(), prefix) == 0 && name != "ledger-" + label_ + ".jsonl"
				&& name.compare(name.size() - 6, 6, ".jsonl") == 0)
				old.push_back(name);
		}
		std::sort(old.begin(), old.end());
		for (size_t i = 0; i + KEEP_ROTATED < old.size(); ++i) std::filesystem::remove(std::filesystem::path(join(dir_, old[i])), ec);
	}

public:
	Counters cumulative;   // 同じ fast_solver についての累積（再起動をまたぐ）
	Counters session;      // このプロセスを起動してからの件数

	void configure(const std::string& dir, const std::string& label, const std::string& fast_id) {
		dir_ = dir; label_ = sanitize_label(label); fast_id_ = fast_id;
		enabled_ = !dir.empty() && dir != "off" && dir != "none";
		resume_tried_ = false; resume_note_.clear();
	}
	bool enabled() const { return enabled_; }
	const std::string& dir() const { return dir_; }
	const std::string& label() const { return label_; }
	const std::string& fast_id() const { return fast_id_; }
	const std::string& resume_note() const { return resume_note_; }
	std::string path() const { return join(dir_, "ledger-" + label_ + ".jsonl"); }
	std::string file_in_dir(const std::string& name) const { return join(dir_, name); }

	// フォルダを作り、累積を引き継ぐ。記録を始める前に1回呼ぶ（何度呼んでもよい）。
	bool prepare(std::string& error) {
		if (!enabled_) { error = "ledger is disabled"; return false; }
		std::error_code ec;
		std::filesystem::create_directories(std::filesystem::path(dir_), ec);
		if (ec && !std::filesystem::is_directory(std::filesystem::path(dir_), ec)) { error = "cannot create ledger directory " + dir_; return false; }
		try_resume();
		return true;
	}

	// 1行を追記する（末尾に改行を足す）。
	bool append(const std::string& line, std::string& error) {
		if (!prepare(error)) return false;
		try { rotate_if_large(); } catch (...) {}
		// 前回の追記が途中で終わっていたら（末尾が改行でない）、改行を足してから書く。壊れた行に新しい行がつながらないようにする。
		bool broken_tail = false;
		if (FILE* r = os::open_file(path(), "rb")) {
			char last = '\n';
			if (!os::seek64(r, 0, SEEK_END) && os::tell64(r) > 0 && !os::seek64(r, -1, SEEK_END) && std::fread(&last, 1, 1, r) == 1) broken_tail = last != '\n';
			std::fclose(r);
		}
		const std::string out = (broken_tail ? "\n" : "") + line + "\n";
		std::string detail;
		if (!os::append_to_file(path(), out, detail)) { error = "cannot write ledger: " + detail; return false; }
		return true;
	}

	// dir の中で、名前が prefix で始まり suffix で終わるファイルの数。
	size_t count_files(const std::string& prefix, const std::string& suffix) const {
		size_t n = 0;
		std::error_code ec;
		for (std::filesystem::directory_iterator it(std::filesystem::path(dir_), ec), last; !ec && it != last; it.increment(ec)) {
			const std::string name = it->path().filename().string();
			if (name.size() >= prefix.size() + suffix.size() && name.compare(0, prefix.size(), prefix) == 0
				&& name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)
				++n;
		}
		return n;
	}
};

} // namespace ledger
} // namespace petad
