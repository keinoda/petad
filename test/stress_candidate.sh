#!/bin/bash
# 1本の候補ヘッダーを、長い突き合わせ試験（random を大きめまで・edge・chain）にかける。
#   test/stress_candidate.sh HEADER [LABEL] [cl の追加引数...]
# 例: test/stress_candidate.sh solver/fast/candidates/r3-bold-2.h bold-2-paranoid /DPETAD_FAST_PARANOID
# 結果は build/stress/<LABEL>.log。食い違いがあれば、その入力が build/stress/<LABEL>/ に書き出される。
#   RANDOM_CASES（既定 100000）  SEEDS（既定 "21 22 23"）  EDGE_CASES（既定 100000）  CHAIN_CASES（既定 300）
set -u
cd "$(dirname "$0")/.."
h=$1; label=${2:-$(basename "$1" .h)}; shift; [ $# -gt 0 ] && shift
extra="$*"
RANDOM_CASES=${RANDOM_CASES:-100000}
SEEDS=${SEEDS:-"21 22 23"}
EDGE_CASES=${EDGE_CASES:-100000}
CHAIN_CASES=${CHAIN_CASES:-300}
mkdir -p build/stress/$label
log=build/stress/$label.log
: > "$log"
win=$(cygpath -m "$(realpath "$h")")
sel=build/fast_$label; mkdir -p "$sel"; printf '#include "%s"\n' "$win" > "$sel/petad_fast_selected.h"; sel=$(cygpath -m "$(realpath "$sel")")
MSYS_NO_PATHCONV=1 cmd /c "test\build_msvc.cmd solver_diff solver_diff_stress_$label /DPETAD_HAVE_FAST /I$sel $extra" > build/stress/$label.build.txt 2>&1
if [ ! -f build/solver_diff_stress_$label.exe ] || grep -q " error " build/stress/$label.build.txt; then
  echo "$label: BUILD FAILED" | tee -a "$log"; exit 1
fi
exe=$(realpath build/solver_diff_stress_$label.exe)
cd build/stress/$label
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
