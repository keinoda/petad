// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 478 (shuhei-kc)
//
// 版とビルドの識別情報。値はビルドのスクリプト（scripts/build_defines.sh）が -D で渡す（渡されなければ "unknown"）。
// ビルド時刻は入れない（同じソース・同じコンパイラなら同じ exe になるようにする）。
#pragma once

#include <string>

// petad 本体の版。応答の形や checked 方式の動作を変えたら上げる。
#define PETAD_VERSION "2026.12.13-checked3"

#ifndef PETAD_GIT_COMMIT
#define PETAD_GIT_COMMIT "unknown"
#endif
#ifndef PETAD_GIT_DIRTY
#define PETAD_GIT_DIRTY "unknown"          // "clean" / "dirty" / "unknown"
#endif
#ifndef PETAD_SOURCE_SHA256
#define PETAD_SOURCE_SHA256 "unknown"      // src/ と solver/upstream/ のソース全体の SHA-256
#endif
#ifndef PETAD_FAST_SOLVER_ID
#define PETAD_FAST_SOLVER_ID "unknown"     // 高速版 solver の識別子（高速版ヘッダー・solve_pipeline.h・output_compare.h・コンパイラ・フラグから作る）
#endif
#ifndef PETAD_FAST_SOLVER_SHA256
#define PETAD_FAST_SOLVER_SHA256 "unknown" // 高速版ヘッダーそのものの SHA-256
#endif
#ifndef PETAD_UPSTREAM_COMMIT
#define PETAD_UPSTREAM_COMMIT "unknown"    // やねうら王の commit（upstream.lock）
#endif

namespace petad {

inline std::string compiler_string() {
#if defined(__clang__)
	return std::string("clang ") + __clang_version__;
#elif defined(__GNUC__)
	return std::string("gcc ") + __VERSION__;
#elif defined(_MSC_VER)
	return "msvc " + std::to_string(_MSC_VER);
#else
	return "unknown";
#endif
}

inline const char* platform_string() {
#ifdef _WIN32
	return "windows";
#else
	return "posix";
#endif
}

} // namespace petad
