#!/bin/bash
# scripts/validate_full.py の手順を Linux で試すための、候補 exe のビルド（build_dev.sh の代わり）。
#   PETAD_LINUX_WORK=WORK [DEFAULT_SOLVER=Ref|Fast|Checked] build_candidate.sh OUT [FAST_HEADER]
# WORK は test/linux/build_linux.sh WORK release を済ませた作業フォルダ（upstream の obj を使う）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${PETAD_LINUX_WORK:?set PETAD_LINUX_WORK to the build_linux.sh work directory}
OUT=${1:?usage: build_candidate.sh OUT [FAST_HEADER]}
FAST=${2:-}
SRC=$WORK/upstream/source
FLAGS='-std=c++17 -fpermissive -DHASH_KEY_BITS=128 -DNDEBUG -Wno-unused-parameter -DUNICODE -DMATERIAL_LEVEL=1 -DTARGET_CPU="AVX2" -DUSE_AVX2 -DUSE_BMI2 -mbmi -mbmi2 -mavx2 -march=corei7-avx -DYANEURAOU_ENGINE_MATERIAL -D_LINUX -O3 -ffast-math -flto'
EXTRA=("-DPETAD_DEFAULT_SOLVER=${DEFAULT_SOLVER:-Ref}")
FAST_FILE=$HERE/src/petad_fast_solver.h
if [ -n "$FAST" ]; then EXTRA+=("-DPETAD_FAST_SOLVER=\"$FAST\""); FAST_FILE=$FAST; fi
. "$HERE/scripts/build_defines.sh"
petad_build_defines "$HERE" "$FAST_FILE" clang++ "$FLAGS"
mkdir -p "$(dirname "$OUT")"
clang++ $FLAGS "${EXTRA[@]}" "${PETAD_DEFINES[@]}" -I"$SRC" -I"$HERE/src" -c "$HERE/src/petad.cpp" -o "$OUT.o"
mapfile -t OBJS < <(find "$WORK/obj-release" -name '*.o' ! -path "$WORK/obj-release/main.o" | sort)
clang++ -o "$OUT" "$OUT.o" "${OBJS[@]}" $FLAGS -fuse-ld=lld -lpthread
rm -f "$OUT.o"
echo "built $OUT"
