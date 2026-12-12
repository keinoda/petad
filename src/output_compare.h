// solve の出力4配列（selected / keep_ties / vd_value / vd_depth）を、大きさと全要素について突き合わせる。
// 標準ライブラリだけに依存する。petad 本体・高速版の検査・試験で同じものを使う。
//
// 食い違いは件数だけを数え、代表例は決まった数までしか持たない（全部食い違っても使うメモリは増えない）。
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace petad {

enum OutputField : int { FIELD_SELECTED = 0, FIELD_KEEP_TIES = 1, FIELD_VD_VALUE = 2, FIELD_VD_DEPTH = 3, FIELD_COUNT = 4 };

inline const char* output_field_name(int f) {
	static const char* const names[FIELD_COUNT] = {"selected", "keep_ties", "vd_value", "vd_depth"};
	return f >= 0 && f < FIELD_COUNT ? names[f] : "?";
}

// 4配列への読み取り専用の参照。sizes は要素数（配列ごと）。
struct OutputArrays {
	const uint32_t* selected = nullptr;
	const uint8_t* keep_ties = nullptr;
	const int16_t* vd_value = nullptr;
	const uint16_t* vd_depth = nullptr;
	uint64_t sizes[FIELD_COUNT] = {0, 0, 0, 0};
};

struct OutputValues {
	uint32_t selected = 0; uint8_t keep_ties = 0; int16_t vd_value = 0; uint16_t vd_depth = 0;
};

struct OutputDiff {
	static constexpr uint64_t NO_POSITION = ~uint64_t(0);
	uint64_t expected_positions = 0;               // 比べるべき局面数（呼び出し側が渡した n）
	uint64_t compared_positions = 0;               // 4項目すべてを比べられた局面数
	uint64_t sizes_a[FIELD_COUNT] = {0, 0, 0, 0};  // 基準側の要素数
	uint64_t sizes_b[FIELD_COUNT] = {0, 0, 0, 0};  // 比較側の要素数
	bool size_mismatch = false;                    // どれかの配列の要素数が expected_positions と違う
	uint64_t mismatched_positions = 0;             // 1項目でも違った局面の数
	uint64_t field_mismatches[FIELD_COUNT] = {0, 0, 0, 0};
	uint64_t first_mismatch = NO_POSITION;         // 最初に違った局面
	uint64_t first_by_field[FIELD_COUNT] = {NO_POSITION, NO_POSITION, NO_POSITION, NO_POSITION};
	struct Example {
		uint64_t position = 0;
		uint32_t fields = 0;                       // 違った項目のビット（1 << OutputField）
		OutputValues a, b;
	};
	std::vector<Example> examples;                 // 番号の小さい順。上限つき
	// 大きさが全部合っていて、全局面を比べ、1件も違わなかったときだけ true。
	bool identical() const {
		return !size_mismatch && compared_positions == expected_positions && mismatched_positions == 0;
	}
};

// a（基準）と b を n 局面ぶん突き合わせる。配列の要素数が n と違えばそれも食い違いとして記録し、
// 両方にある範囲だけ要素を比べる（範囲外は読まない）。
// 代表例は、最初の max_examples 局面と、項目ごとの最初の1局面（重複は除く）。
inline OutputDiff compare_output_arrays(uint64_t n, const OutputArrays& a, const OutputArrays& b, size_t max_examples = 16) {
	OutputDiff d;
	d.expected_positions = n;
	uint64_t common = n;
	for (int f = 0; f < FIELD_COUNT; ++f) {
		d.sizes_a[f] = a.sizes[f];
		d.sizes_b[f] = b.sizes[f];
		if (a.sizes[f] != n || b.sizes[f] != n) d.size_mismatch = true;
		common = std::min(common, std::min(a.sizes[f], b.sizes[f]));
	}
	if (common && (!a.selected || !a.keep_ties || !a.vd_value || !a.vd_depth || !b.selected || !b.keep_ties || !b.vd_value || !b.vd_depth)) {
		d.size_mismatch = true;
		common = 0;
	}
	auto values_at = [](const OutputArrays& x, uint64_t p) {
		OutputValues v;
		v.selected = x.selected[p]; v.keep_ties = x.keep_ties[p]; v.vd_value = x.vd_value[p]; v.vd_depth = x.vd_depth[p];
		return v;
	};
	bool field_example_taken[FIELD_COUNT] = {false, false, false, false};
	for (uint64_t p = 0; p < common; ++p) {
		uint32_t mask = 0;
		if (a.selected[p] != b.selected[p]) mask |= 1u << FIELD_SELECTED;
		if (a.keep_ties[p] != b.keep_ties[p]) mask |= 1u << FIELD_KEEP_TIES;
		if (a.vd_value[p] != b.vd_value[p]) mask |= 1u << FIELD_VD_VALUE;
		if (a.vd_depth[p] != b.vd_depth[p]) mask |= 1u << FIELD_VD_DEPTH;
		if (!mask) continue;
		++d.mismatched_positions;
		if (d.first_mismatch == OutputDiff::NO_POSITION) d.first_mismatch = p;
		bool wanted = d.mismatched_positions <= max_examples;
		for (int f = 0; f < FIELD_COUNT; ++f) {
			if (!(mask & (1u << f))) continue;
			++d.field_mismatches[f];
			if (d.first_by_field[f] == OutputDiff::NO_POSITION) d.first_by_field[f] = p;
			if (!field_example_taken[f]) { field_example_taken[f] = true; wanted = true; }
		}
		if (wanted) {
			OutputDiff::Example e;
			e.position = p; e.fields = mask; e.a = values_at(a, p); e.b = values_at(b, p);
			d.examples.push_back(e);
		}
	}
	d.compared_positions = common;
	return d;
}

// 食い違いの要約（1行）。同じなら空文字列。a_name / b_name は表示用。
inline std::string describe_output_diff(const OutputDiff& d, const char* a_name = "ref", const char* b_name = "other") {
	if (d.identical()) return std::string();
	std::string s;
	if (d.size_mismatch) {
		s += "size differs (expected " + std::to_string(d.expected_positions) + ";";
		for (int f = 0; f < FIELD_COUNT; ++f)
			s += std::string(" ") + output_field_name(f) + " " + a_name + " " + std::to_string(d.sizes_a[f]) + " / " + b_name + " " + std::to_string(d.sizes_b[f]) + (f + 1 < FIELD_COUNT ? "," : "");
		s += ")";
	}
	if (d.mismatched_positions) {
		if (!s.empty()) s += "; ";
		// 最初の食い違いは、従来の報告と同じ項目順（selected, keep_ties, vd_value, vd_depth）で1項目を示す。
		for (const auto& e : d.examples) {
			if (e.position != d.first_mismatch) continue;
			for (int f = 0; f < FIELD_COUNT; ++f) {
				if (!(e.fields & (1u << f))) continue;
				long long va = f == FIELD_SELECTED ? (long long)e.a.selected : f == FIELD_KEEP_TIES ? (long long)e.a.keep_ties : f == FIELD_VD_VALUE ? (long long)e.a.vd_value : (long long)e.a.vd_depth;
				long long vb = f == FIELD_SELECTED ? (long long)e.b.selected : f == FIELD_KEEP_TIES ? (long long)e.b.keep_ties : f == FIELD_VD_VALUE ? (long long)e.b.vd_value : (long long)e.b.vd_depth;
				s += std::string(output_field_name(f)) + " differs at " + std::to_string(e.position) + " (" + a_name + " " + std::to_string(va) + ", " + b_name + " " + std::to_string(vb) + "); ";
				break;
			}
			break;
		}
		s += "mismatched positions " + std::to_string(d.mismatched_positions) + " of " + std::to_string(d.compared_positions) + " compared (";
		for (int f = 0; f < FIELD_COUNT; ++f)
			s += std::string(output_field_name(f)) + " " + std::to_string(d.field_mismatches[f]) + (f + 1 < FIELD_COUNT ? ", " : ")");
	} else if (!d.size_mismatch) {
		s = "only " + std::to_string(d.compared_positions) + " of " + std::to_string(d.expected_positions) + " positions were compared";
	}
	return s;
}

} // namespace petad
