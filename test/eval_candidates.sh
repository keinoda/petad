#!/bin/bash
# 高速版の候補ヘッダーを順に、突き合わせ試験（複数 seed）と合成ベンチにかける。
#   test/eval_candidates.sh [HEADER...]   既定は src/petad_fast_solver.h
# 結果は build/eval/<名前>.log。最後に一覧を出す。
#   CASES（既定 100000）  SEEDS（既定 "11 12 13"）  BENCH_N（既定 3000000）
# 既定は開発機の MSVC（test/build_msvc.cmd。MSYS2 か Git Bash から）でビルドする。
# CXX を設定すると、そのコンパイラでビルドする（stress_candidate.sh と同じ）。
# 終了コード: 0 = すべて identical / 1 = ビルド失敗・食い違い・ベンチ失敗が1つでもある。
set -u
cd "$(dirname "$0")/.."
CASES=${CASES:-100000}
SEEDS=${SEEDS:-"11 12 13"}
BENCH_N=${BENCH_N:-3000000}
mkdir -p build/eval
headers=("$@")
[ ${#headers[@]} -eq 0 ] && headers=(src/petad_fast_solver.h)
summary=()
fail=0
for h in "${headers[@]}"; do
  name=$(basename "$h" .h)
  log=build/eval/$name.log
  win=$(cygpath -m "$(realpath "$h")" 2>/dev/null || realpath "$h")
  : > "$log"
  echo "== $name ($win)" | tee -a "$log"
  if [ -n "${CXX:-}" ]; then
    case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) libs=-lpsapi ;; *) libs= ;; esac
    for target in solver_diff solver_bench; do
      rm -f "build/${target}_$name.exe"
      if ! $CXX ${CXXFLAGS:--std=c++17 -fpermissive -O3 -ffast-math -DNDEBUG -Wno-unused-parameter -mbmi -mbmi2 -mavx2 -march=corei7-avx} \
          -Isolver/upstream -Isrc "-DPETAD_FAST_SOLVER=\"$win\"" test/$target/$target.cpp $libs \
          -o "build/${target}_$name.exe" > "build/eval/$name.$target.build.txt" 2>&1; then
        echo "BUILD FAILED ($target)" | tee -a "$log"; grep -m5 "error" "build/eval/$name.$target.build.txt" | tee -a "$log"
        summary+=("$name: build failed ($target)"); fail=1; continue 2
      fi
    done
  else
    sel=build/fast_$name; mkdir -p "$sel"; printf '#include "%s"\n' "$win" > "$sel/petad_fast_selected.h"; sel=$(cygpath -m "$(realpath "$sel")")
    for target in solver_diff solver_bench; do
      rm -f "build/${target}_$name.exe"
      # / で始まる引数を MSYS がパスに変えないようにする（MSYS2 は MSYS2_ARG_CONV_EXCL、Git Bash は MSYS_NO_PATHCONV）。
      MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*' cmd /c "test\build_msvc.cmd $target ${target}_$name /DPETAD_HAVE_FAST /I$sel" > "build/eval/$name.$target.build.txt" 2>&1; rc=$?
      if [ $rc -ne 0 ] || [ ! -f "build/${target}_$name.exe" ] || grep -q " error " "build/eval/$name.$target.build.txt"; then
        echo "BUILD FAILED ($target, exit $rc)" | tee -a "$log"; iconv -f cp932 -t utf-8 "build/eval/$name.$target.build.txt" | grep -m5 "error" | tee -a "$log"
        summary+=("$name: build failed ($target)"); fail=1; continue 2
      fi
    done
  fi
  verdict=identical
  for s in $SEEDS; do
    for maxp in 12 40 200; do
      out=$("./build/solver_diff_$name.exe" $CASES $s $maxp 2>&1); rc=$?
      echo "seed $s max $maxp: $out" | tee -a "$log"
      [ $rc -ne 0 ] && { verdict="MISMATCH (seed $s max $maxp)"; fail=1; break 2; }
    done
  done
  bench=$("./build/solver_bench_$name.exe" $BENCH_N ref safe fast 2>&1) || { verdict="$verdict / BENCH FAILED"; fail=1; }
  echo "$bench" | tee -a "$log"
  t_ref=$(echo "$bench" | awk '/^ref /{print $3}'); t_fast=$(echo "$bench" | awk '/^fast /{print $3}')
  summary+=("$name: $verdict / bench ref $t_ref fast $t_fast")
done
echo; echo "== summary"; printf '%s\n' "${summary[@]}"
exit $fail
