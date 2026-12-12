// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 478 (shuhei-kc)
//
// xxh64 は xxHash (https://github.com/Cyan4973/xxHash、Copyright (c) 2012-2021 Yann Collet、BSD 2-Clause License) の
// XXH64 のアルゴリズムを書き直したもの。ライセンスの全文は THIRD_PARTY_NOTICES.md。
//
// 大きな配列の同一性を確かめるための 64bit の指紋（XXH64）。暗号学的な強度はない。
// 用途: snapshot・グラフ・solve 結果の識別、solve から write までの間に結果やグラフが変わっていないことの確認。
// 標準ライブラリだけに依存する。
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace petad {

namespace xxh_detail {
constexpr uint64_t P1 = 11400714785074694791ull, P2 = 14029467366897019727ull, P3 = 1609587929392839161ull,
                   P4 = 9650029242287828579ull, P5 = 2870177450012600261ull;
inline uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
inline uint64_t read64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
inline uint32_t read32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline uint64_t round(uint64_t acc, uint64_t input) { acc += input * P2; acc = rotl(acc, 31); return acc * P1; }
inline uint64_t merge(uint64_t acc, uint64_t val) { acc ^= round(0, val); return acc * P1 + P4; }
}

// XXH64（リトルエンディアン前提。x86-64 専用）。
inline uint64_t xxh64(const void* data, size_t len, uint64_t seed = 0) {
	using namespace xxh_detail;
	const uint8_t* p = static_cast<const uint8_t*>(data);
	const uint8_t* const end = p + len;
	uint64_t h;
	if (len >= 32) {
		const uint8_t* const limit = end - 32;
		uint64_t v1 = seed + P1 + P2, v2 = seed + P2, v3 = seed, v4 = seed - P1;
		do {
			v1 = round(v1, read64(p)); v2 = round(v2, read64(p + 8)); v3 = round(v3, read64(p + 16)); v4 = round(v4, read64(p + 24));
			p += 32;
		} while (p <= limit);
		h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
		h = merge(h, v1); h = merge(h, v2); h = merge(h, v3); h = merge(h, v4);
	} else {
		h = seed + P5;
	}
	h += uint64_t(len);
	while (p + 8 <= end) { h ^= round(0, read64(p)); h = rotl(h, 27) * P1 + P4; p += 8; }
	if (p + 4 <= end) { h ^= uint64_t(read32(p)) * P1; h = rotl(h, 23) * P2 + P3; p += 4; }
	while (p < end) { h ^= uint64_t(*p) * P5; h = rotl(h, 11) * P1; ++p; }
	h ^= h >> 33; h *= P2; h ^= h >> 29; h *= P3; h ^= h >> 32;
	return h;
}

constexpr uint64_t FINGERPRINT_CHUNK = uint64_t(16) << 20;

// 16MiB ごとの XXH64（seed は塊の番号）を並べ、末尾に全体の長さを足したものの XXH64。
// parallel(count, fn) は fn(begin, end) を [0,count) の全体について（並列でもよい）呼ぶ。
template<class Parallel>
uint64_t chunked_fingerprint(const void* data, uint64_t len, Parallel&& parallel) {
	const uint64_t chunks = (len + FINGERPRINT_CHUNK - 1) / FINGERPRINT_CHUNK;
	std::vector<uint64_t> digests(size_t(chunks) + 1, 0);
	const uint8_t* const base = static_cast<const uint8_t*>(data);
	parallel(size_t(chunks), [&](size_t b, size_t e) {
		for (size_t i = b; i < e; ++i) {
			const uint64_t off = uint64_t(i) * FINGERPRINT_CHUNK;
			const uint64_t size = len - off < FINGERPRINT_CHUNK ? len - off : FINGERPRINT_CHUNK;
			digests[i] = xxh64(base + off, size_t(size), uint64_t(i));
		}
	});
	digests[size_t(chunks)] = len;
	return xxh64(digests.data(), digests.size() * sizeof(uint64_t), 0);
}

struct SerialRun {
	template<class F> void operator()(size_t count, F&& fn) const { if (count) fn(size_t(0), count); }
};

inline uint64_t chunked_fingerprint(const void* data, uint64_t len) { return chunked_fingerprint(data, len, SerialRun()); }

// いくつかの 64bit 値を順序つきで1つにまとめる。
inline uint64_t combine_fingerprints(const std::vector<uint64_t>& parts) {
	return xxh64(parts.data(), parts.size() * sizeof(uint64_t), uint64_t(parts.size()));
}

inline std::string hex64(uint64_t v) {
	char buf[20];
	std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)v);
	return buf;
}

} // namespace petad
