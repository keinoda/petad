#!/bin/bash
# petad_dev の petad を、oracle と同じ upstream の obj・同じ条件でビルドする。本番の runtime/petad は触らない。
#   [DEFAULT_SOLVER=Ref|Fast|Checked] build_dev.sh OUT.exe [FAST_HEADER]
# 高速版 solver は src/petad_fast_solver.h を組み込む。FAST_HEADER を渡すと、代わりにそのヘッダーを使う（候補の比較用）。
# DEFAULT_SOLVER は起動時の solve の方式（GUI は指定しないので、本番はこれで解く）。既定は Ref。
# SHOGI の MSYS2 で動かす。やねうら王の作業コピーが upstream.lock の commit であることを確かめてからビルドする。
set -euo pipefail
export PATH=/mingw64/bin:/usr/bin:$PATH
HERE=$(cd "$(dirname "$0")" && pwd)
YOSC=${YOSC:?set YOSC to the folder that holds upstream/YaneuraOu and runtime}
SRC=$YOSC/upstream/YaneuraOu/source
OBJ=$YOSC/upstream/YaneuraOu/obj-material128
LOCK=$(grep -o '"commit": "[0-9a-f]*"' "$HERE/upstream.lock" | head -1 | grep -o '[0-9a-f]\{40\}')
# git が無くても読めるように .git を直接読む。
GITDIR=$YOSC/upstream/YaneuraOu/.git
HEAD=$(cat "$GITDIR/HEAD")
case "$HEAD" in
  ref:*) REF=${HEAD#ref: }
         if [ -f "$GITDIR/$REF" ]; then HEAD=$(cat "$GITDIR/$REF"); else HEAD=$(grep " $REF\$" "$GITDIR/packed-refs" | cut -d' ' -f1); fi ;;
esac
[ "$LOCK" = "$HEAD" ] || { echo "upstream HEAD $HEAD != upstream.lock $LOCK" >&2; exit 1; }
cmp -s "$SRC/book/peta_shock_solver.h" "$HERE/solver/upstream/peta_shock_solver.h" || { echo "solver header differs from upstream" >&2; exit 1; }
FLAGS='-std=c++17 -fpermissive -DHASH_KEY_BITS=128 -O3 -ffast-math -DNDEBUG -Wno-unused-parameter -DUNICODE -DMATERIAL_LEVEL=1 -DTARGET_CPU="AVX2" -DUSE_AVX2 -DUSE_BMI2 -mbmi -mbmi2 -mavx2 -march=corei7-avx -DYANEURAOU_ENGINE_MATERIAL -flto'
OUT=$1
FAST=${2:-}
EXTRA=()
if [ -n "$FAST" ]; then EXTRA=("-DPETAD_FAST_SOLVER=\"$(cygpath -m "$FAST")\""); fi
DEFAULT_SOLVER=${DEFAULT_SOLVER:-Ref}
case "$DEFAULT_SOLVER" in Ref|Fast|Checked) ;; *) echo "DEFAULT_SOLVER must be Ref, Fast or Checked" >&2; exit 1 ;; esac
EXTRA+=("-DPETAD_DEFAULT_SOLVER=$DEFAULT_SOLVER")
mkdir -p "$(dirname "$OUT")"
clang++ $FLAGS ${EXTRA[@]+"${EXTRA[@]}"} -I"$SRC" -c "$HERE/src/petad.cpp" -o "$OUT.o"
OBJS=$(find "$OBJ" -name '*.o' ! -path "$OBJ/main.o" | sort)
clang++ -o "$OUT" "$OUT.o" $OBJS -fuse-ld=lld -static -Wl,--stack,25000000 -lpthread -lpsapi $FLAGS
rm -f "$OUT.o"
echo "built $OUT (default solver $DEFAULT_SOLVER)"
