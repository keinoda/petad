#!/bin/bash
# 高速版の候補ヘッダーを順に、突き合わせ試験（複数 seed）と合成ベンチにかける。
#   test/eval_candidates.sh [HEADER...]   既定は solver/fast/candidates/*.h
# 結果は build/eval/<名前>.log。最後に一覧を出す。
set -u
cd "$(dirname "$0")/.."
CASES=${CASES:-100000}
SEEDS=${SEEDS:-"11 12 13"}
BENCH_N=${BENCH_N:-3000000}
mkdir -p build/eval
headers=("$@")
[ ${#headers[@]} -eq 0 ] && headers=(solver/fast/candidates/*.h)
summary=()
for h in "${headers[@]}"; do
  name=$(basename "$h" .h)
  log=build/eval/$name.log
  win=$(cygpath -m "$(realpath "$h")" 2>/dev/null || realpath "$h")
  : > "$log"
  sel=build/fast_$name; mkdir -p "$sel"; printf '#include "%s"
' "$win" > "$sel/petad_fast_selected.h"; sel=$(cygpath -m "$(realpath "$sel")")
  echo "== $name ($win)" | tee -a "$log"
  for target in solver_diff solver_bench; do
    MSYS_NO_PATHCONV=1 cmd /c "test\build_msvc.cmd $target ${target}_$name /DPETAD_HAVE_FAST /I$sel" > build/eval/$name.$target.build.txt 2>&1
    if [ ! -f build/${target}_$name.exe ] || grep -q " error " build/eval/$name.$target.build.txt; then
      echo "BUILD FAILED ($target)" | tee -a "$log"; iconv -f cp932 -t utf-8 build/eval/$name.$target.build.txt | grep -m5 "error" | tee -a "$log"
      summary+=("$name: build failed ($target)"); continue 2
    fi
  done
  verdict=identical
  for s in $SEEDS; do
    for maxp in 12 40 200; do
      out=$(./build/solver_diff_$name.exe $CASES $s $maxp 2>&1); rc=$?
      echo "seed $s max $maxp: $out" | tee -a "$log"
      [ $rc -ne 0 ] && { verdict="MISMATCH (seed $s max $maxp)"; break 2; }
    done
  done
  bench=$(./build/solver_bench_$name.exe $BENCH_N ref safe fast 2>&1); echo "$bench" | tee -a "$log"
  t_ref=$(echo "$bench" | awk '/^ref /{print $3}'); t_fast=$(echo "$bench" | awk '/^fast /{print $3}')
  summary+=("$name: $verdict / bench ref $t_ref fast $t_fast")
done
echo; echo "== summary"; printf '%s\n' "${summary[@]}"
