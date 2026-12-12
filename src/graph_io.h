// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 478 (shuhei-kc)
//
// solve に渡すグラフと solve の結果の指紋、およびグラフの書き出し・読み込み（食い違いの再現用）。
// 標準ライブラリと、solve_pipeline.h（GMove・GraphData・OutputArrays）・fingerprint.h・platform.h だけに依存する。
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "solve_pipeline.h"
#include "fingerprint.h"
#include "platform.h"

namespace petad {

static_assert(sizeof(GMove) == 8, "GMove must be 8 bytes (shared with the fast worker and graph dumps)");

template<class Parallel>
uint64_t graph_fingerprint(const GraphData& d, Parallel&& parallel) {
	const uint64_t edges = d.n ? d.g_off[d.n] : 0;
	return combine_fingerprints({d.n, edges,
		chunked_fingerprint(d.g_off, (d.n + 1) * sizeof(uint64_t), parallel),
		chunked_fingerprint(d.g, edges * sizeof(GMove), parallel),
		chunked_fingerprint(d.checked, d.n, parallel)});
}

template<class Parallel>
uint64_t output_fingerprint(const OutputArrays& a, Parallel&& parallel) {
	return combine_fingerprints({a.sizes[0], a.sizes[1], a.sizes[2], a.sizes[3],
		chunked_fingerprint(a.selected, a.sizes[FIELD_SELECTED] * sizeof(uint32_t), parallel),
		chunked_fingerprint(a.keep_ties, a.sizes[FIELD_KEEP_TIES], parallel),
		chunked_fingerprint(a.vd_value, a.sizes[FIELD_VD_VALUE] * sizeof(int16_t), parallel),
		chunked_fingerprint(a.vd_depth, a.sizes[FIELD_VD_DEPTH] * sizeof(uint16_t), parallel)});
}

// ---- グラフの書き出し（食い違いを後から再現するため）。形式: header, g_off[n+1], g[edges], checked[n]
struct GraphDumpHeader {
	char magic[8];           // "PTDGRAF1"
	uint32_t version;        // 1
	uint32_t header_bytes;   // sizeof(GraphDumpHeader)
	uint64_t n, edges, fingerprint, reserved;
};
constexpr char GRAPH_DUMP_MAGIC[8] = {'P','T','D','G','R','A','F','1'};

inline uint64_t graph_dump_bytes(const GraphData& d) {
	const uint64_t edges = d.n ? d.g_off[d.n] : 0;
	return sizeof(GraphDumpHeader) + (d.n + 1) * sizeof(uint64_t) + edges * sizeof(GMove) + d.n;
}

// path へ書く（途中までは path + ".tmp"。path が既にあれば失敗）。失敗したら例外。
// deadline が 0 より大きければ、os::monotonic_seconds() がその時刻を過ぎた時点で書くのをやめて失敗にする（作りかけは消す）。
// 診断用のファイルなので、ディスクへの同期（数 GB で長く掛かることがある）は待たない。
inline void write_graph_dump(const std::string& path, const GraphData& d, uint64_t fingerprint, double deadline = 0) {
	const std::string tmp = path + ".tmp";
	FILE* f = os::open_file(tmp, "wb");
	if (!f) throw std::runtime_error("cannot create " + tmp);
	const uint64_t edges = d.n ? d.g_off[d.n] : 0;
	GraphDumpHeader h{};
	std::memcpy(h.magic, GRAPH_DUMP_MAGIC, 8);
	h.version = 1; h.header_bytes = sizeof(h); h.n = d.n; h.edges = edges; h.fingerprint = fingerprint;
	bool out_of_time = false;
	auto put = [&](const void* p, uint64_t bytes) {
		const uint8_t* q = static_cast<const uint8_t*>(p);
		while (bytes) {
			if (deadline > 0 && os::monotonic_seconds() > deadline) { out_of_time = true; return false; }
			const size_t step = size_t(bytes < (uint64_t(8) << 20) ? bytes : (uint64_t(8) << 20));
			if (std::fwrite(q, 1, step, f) != step) return false;
			q += step; bytes -= step;
		}
		return true;
	};
	const bool ok = put(&h, sizeof(h)) && put(d.g_off, (d.n + 1) * sizeof(uint64_t)) && put(d.g, edges * sizeof(GMove)) && put(d.checked, d.n)
		&& std::fflush(f) == 0;
	const bool closed = std::fclose(f) == 0;
	std::string error;
	if (!ok || !closed || !os::rename_noreplace(tmp, path, error)) {
		// 作りかけを消す。開いたときと同じ経路の名前で消す（Windows では std::remove(char*) だと、ANSI で表せない名前を消せない）。
		std::error_code ec;
		std::filesystem::remove(std::filesystem::path(tmp), ec);
		throw std::runtime_error(out_of_time ? std::string("graph dump stopped: no time left in the solve budget")
			: "graph dump failed: " + (error.empty() ? std::string("write error") : error));
	}
}

struct LoadedGraph {
	std::vector<uint64_t> g_off;
	std::vector<GMove> g;
	std::vector<uint8_t> checked;
	uint64_t fingerprint = 0;
	GraphData data() const { return GraphData{checked.size(), g_off.data(), g.data(), checked.data()}; }
};

// 書き出したグラフを読み、形が正しいこと（手の範囲・子の番号）を確かめる。
inline LoadedGraph read_graph_dump(const std::string& path) {
	FILE* f = os::open_file(path, "rb");
	if (!f) throw std::runtime_error("cannot open " + path);
	LoadedGraph out;
	auto get = [&](void* p, uint64_t bytes) {
		uint8_t* q = static_cast<uint8_t*>(p);
		while (bytes) {
			const size_t step = size_t(bytes < (uint64_t(64) << 20) ? bytes : (uint64_t(64) << 20));
			if (std::fread(q, 1, step, f) != step) return false;
			q += step; bytes -= step;
		}
		return true;
	};
	try {
		GraphDumpHeader h{};
		if (!get(&h, sizeof(h)) || std::memcmp(h.magic, GRAPH_DUMP_MAGIC, 8) || h.version != 1 || h.header_bytes != sizeof(h)) throw std::runtime_error("not a petad graph dump");
		if (os::seek64(f, 0, SEEK_END)) throw std::runtime_error("seek failed");
		const int64_t size = os::tell64(f);
		if (h.n >= (uint64_t(1) << 31) || h.edges > (uint64_t(1) << 40)
			|| size < 0 || uint64_t(size) != sizeof(h) + (h.n + 1) * sizeof(uint64_t) + h.edges * sizeof(GMove) + h.n)
			throw std::runtime_error("graph dump has an inconsistent size");
		if (os::seek64(f, int64_t(sizeof(h)), SEEK_SET)) throw std::runtime_error("seek failed");
		out.g_off.resize(size_t(h.n) + 1); out.g.resize(size_t(h.edges)); out.checked.resize(size_t(h.n));
		if (!get(out.g_off.data(), (h.n + 1) * sizeof(uint64_t)) || !get(out.g.data(), h.edges * sizeof(GMove)) || !get(out.checked.data(), h.n))
			throw std::runtime_error("graph dump is truncated");
		out.fingerprint = h.fingerprint;
		if (out.g_off[0] != 0 || out.g_off[size_t(h.n)] != h.edges) throw std::runtime_error("graph dump offsets are inconsistent");
		for (uint64_t p = 0; p < h.n; ++p) if (out.g_off[p] > out.g_off[p + 1]) throw std::runtime_error("graph dump offsets are not monotonic");
		for (const auto& m : out.g) if (!m.leaf && m.data >= h.n) throw std::runtime_error("graph dump has a child out of range");
	} catch (...) { std::fclose(f); throw; }
	std::fclose(f);
	return out;
}

} // namespace petad
