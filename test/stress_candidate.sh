#!/bin/bash
# 1本の候補ヘッダーを、長い突き合わせ試験（random を大きめまで・edge・chain）にかける。
#   test/stress_candidate.sh HEADER [LABEL] [コンパイラの追加引数...]
# 例: test/stress_candidate.sh src/petad_fast_solver.h fast-paranoid /DPETAD_FAST_PARANOID
# 結果は build/stress/<LABEL>.log。食い違いがあれば、その入力が build/stress/<LABEL>/ に書き出される。
#   RANDOM_CASES（既定 100000）  SEEDS（既定 "21 22 23"）  EDGE_CASES（既定 100000）  CHAIN_CASES（既定 300）
# 既定は開発機の MSVC（test/build_msvc.cmd。MSYS2 か Git Bash から）でビルドする。CXX を設定すると、そのコンパイラでビルドする
# （Linux や、本番機の MSYS2 の clang++）。フラグの既定は build_dev.sh（本番）の最適化フラグで、CXXFLAGS で替えられる。
# 例: CXX=clang++ test/stress_candidate.sh src/petad_fast_solver.h clang-paranoid -DPETAD_FAST_PARANOID
# 乱数の分布は標準ライブラリごとに違うので、同じ seed でも MSVC と libstdc++ では別の入力になる。
# 終了コード: 0 = すべて identical / 1 = ビルド失敗・食い違い。
set -u
cd "$(dirname "$0")/.."
h=${1:?usage: stress_candidate.sh HEADER [LABEL] [extra compiler args...]}; label=${2:-$(basename "$1" .h)}; shift; [ $# -gt 0 ] && shift
extra="$*"
RANDOM_CASES=${RANDOM_CASES:-100000}
SEEDS=${SEEDS:-"21 22 23"}
EDGE_CASES=${EDGE_CASES:-100000}
CHAIN_CASES=${CHAIN_CASES:-300}
mkdir -p "build/stress/$label"
log=build/stress/$label.log
: > "$log"
built=1
if [ -n "${CXX:-}" ]; then
  abs=$(cygpath -m "$(realpath "$h")" 2>/dev/null || realpath "$h")
  rm -f "build/solver_diff_stress_$label.exe"
  $CXX ${CXXFLAGS:--std=c++17 -fpermissive -O3 -ffast-math -DNDEBUG -Wno-unused-parameter -mbmi -mbmi2 -mavx2 -march=corei7-avx} \
    -Isolver/upstream -Isrc "-DPETAD_FAST_SOLVER=\"$abs\"" $extra test/solver_diff/solver_diff.cpp \
    -o "build/solver_diff_stress_$label.exe" > "build/stress/$label.build.txt" 2>&1 || built=0
else
  win=$(cygpath -m "$(realpath "$h")")
  sel=build/fast_$label; mkdir -p "$sel"; printf '#include "%s"\n' "$win" > "$sel/petad_fast_selected.h"; sel=$(cygpath -m "$(realpath "$sel")")
  rm -f "build/solver_diff_stress_$label.exe"
  # / で始まる引数を MSYS がパスに変えないようにする（MSYS2 は MSYS2_ARG_CONV_EXCL、Git Bash は MSYS_NO_PATHCONV）。
  MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*' cmd /c "test\build_msvc.cmd solver_diff solver_diff_stress_$label /DPETAD_HAVE_FAST /I$sel $extra" > "build/stress/$label.build.txt" 2>&1 || built=0
  grep -q " error " "build/stress/$label.build.txt" && built=0
fi
if [ $built -eq 0 ] || [ ! -f "build/solver_diff_stress_$label.exe" ]; then
  echo "$label: BUILD FAILED (build/stress/$label.build.txt)" | tee -a "$log"; exit 1
fi
exe=$(realpath "build/solver_diff_stress_$label.exe")
cd "build/stress/$label"
fail=0
step() { # cases seed max shape
  out=$("$exe" "$@" 2>&1); rc=$?
  echo "$4 seed $2 max $3: $out" >> "../$label.log"
  [ $rc -ne 0 ] && { echo "$label: MISMATCH ($4 seed $2 max $3)" >> "../$label.log"; fail=1; }
}
for s in $SEEDS; do
  for maxp in 12 40 200; do step $RANDOM_CASES $s $maxp random; [ $fail -ne 0 ] && break 2; done
  step $((RANDOM_CASES / 5)) $s 2000 random; [ $fail -ne 0 ] && break
  for maxp in 12 40 200; do step $EDGE_CASES $s $maxp edge; [ $fail -ne 0 ] && break 2; done
done
[ $fail -eq 0 ] && step $CHAIN_CASES 41 0 chain
[ $fail -eq 0 ] && echo "$label: all identical" >> "../$label.log"
tail -1 "../$label.log"
exit $fail
