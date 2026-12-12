#!/bin/bash
# build_dev.sh と test/linux/build_linux.sh から source して使う。ビルドの識別情報を -D の並びにする。
#   petad_build_defines REPO FAST_HEADER COMPILER "FLAGS"   → 配列 PETAD_DEFINES に入れる
# 版の識別に使うもの:
#   PETAD_GIT_COMMIT / PETAD_GIT_DIRTY : 環境変数で渡されればそれを使う。なければ git、それも無ければ .git を直接読む。
#   PETAD_SOURCE_SHA256                : src/ と solver/upstream/ の各ファイルの SHA-256 を並べたものの SHA-256
#   PETAD_FAST_SOLVER_ID               : 高速版ヘッダー・solve_pipeline.h・output_compare.h・コンパイラの版・フラグから作る16桁
#                                        （これが同じ間だけ、checked 方式の累積の実績を引き継ぐ）
petad_build_defines() {
  local repo=$1 fast=$2 compiler=$3 flags=$4
  local commit=${PETAD_GIT_COMMIT:-} state=${PETAD_GIT_DIRTY:-}
  if [ -z "$commit" ]; then
    if command -v git >/dev/null 2>&1 && git -c safe.directory='*' -C "$repo" rev-parse HEAD >/dev/null 2>&1; then
      commit=$(git -c safe.directory='*' -C "$repo" rev-parse HEAD)
      if [ -z "$state" ]; then
        if [ -z "$(git -c safe.directory='*' -C "$repo" status --porcelain --untracked-files=no 2>/dev/null)" ]; then state=clean; else state=dirty; fi
      fi
    elif [ -f "$repo/.git/HEAD" ]; then
      local head ref
      head=$(tr -d '\r' < "$repo/.git/HEAD")
      case "$head" in
        ref:*) ref=${head#ref: }
               if [ -f "$repo/.git/$ref" ]; then commit=$(tr -d '\r' < "$repo/.git/$ref"); else commit=$(grep " $ref\$" "$repo/.git/packed-refs" 2>/dev/null | cut -d' ' -f1); fi ;;
        *) commit=$head ;;
      esac
    fi
  fi
  [ -n "$commit" ] || commit=unknown
  [ -n "$state" ] || state=unknown
  local source_sha fast_sha fast_id upstream
  source_sha=$(cd "$repo" && ls src/*.h src/*.cpp solver/upstream/*.h | LC_ALL=C sort | xargs sha256sum | sha256sum | cut -c1-64)
  fast_sha=$(sha256sum "$fast" | cut -c1-64)
  fast_id=$( { cat "$fast" "$repo/src/solve_pipeline.h" "$repo/src/output_compare.h"; "$compiler" --version 2>/dev/null | head -1; echo "$flags"; } | sha256sum | cut -c1-16)
  upstream=$(grep -o '"commit": "[0-9a-f]*"' "$repo/upstream.lock" | head -1 | grep -o '[0-9a-f]\{40\}')
  PETAD_DEFINES=(
    "-DPETAD_GIT_COMMIT=\"$commit\""
    "-DPETAD_GIT_DIRTY=\"$state\""
    "-DPETAD_SOURCE_SHA256=\"$source_sha\""
    "-DPETAD_FAST_SOLVER_SHA256=\"$fast_sha\""
    "-DPETAD_FAST_SOLVER_ID=\"$fast_id\""
    "-DPETAD_UPSTREAM_COMMIT=\"${upstream:-unknown}\""
  )
}
