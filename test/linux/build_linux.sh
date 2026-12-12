#!/bin/bash
# Linux 上で petad・oracle・試験用の道具をビルドする（本番とは別の、試験のための環境）。
#   test/linux/build_linux.sh WORK [VARIANT...]
#     WORK     作業フォルダ（やねうら王のソースの写し・obj・実行ファイルを置く。リポジトリの外にすること）
#     VARIANT  release（既定） asan tsan mingw
#   YANEURAOU=<やねうら王の作業コピー>（必須）。upstream.lock の commit であること。
#
# 作るもの（WORK/bin/）:
#   oracle                 upstream の makebook peta_shock（本番の oracle と同じソース・同じフラグ。OS とコンパイラの版は違う）
#   petad_<variant>        起動時 checked の petad
#   petad_ref_<variant>    起動時 ref の petad（release のみ）
#   ybb_gen                合成 snapshot の生成器（release のみ）
#   fast_check_test solver_diff graph_replay   やねうら王なしの試験（release / asan）
#   scale_check            本番規模の合成グラフで「ref → 高速版を別プロセスで検査」の時間とメモリを測る（release / mingw）
#   petad_mingw.exe fast_check_test.exe scale_check.exe   Windows 用（mingw。wine で動かす）
# upstream の作業コピーには書き込まない（ソースを WORK へ写してからビルドする）。
set -euo pipefail
HERE=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${1:?usage: build_linux.sh WORK [release|asan|tsan|mingw ...]}
shift || true
VARIANTS=("$@")
[ ${#VARIANTS[@]} -gt 0 ] || VARIANTS=(release)
YANEURAOU=${YANEURAOU:?set YANEURAOU to a clean YaneuraOu checkout at the upstream.lock commit}
JOBS=${JOBS:-$(nproc)}
mkdir -p "$WORK/bin"
WORK=$(cd "$WORK" && pwd)

LOCK=$(grep -o '"commit": "[0-9a-f]*"' "$HERE/upstream.lock" | head -1 | grep -o '[0-9a-f]\{40\}')
HEAD=$(git -C "$YANEURAOU" rev-parse HEAD)
[ "$LOCK" = "$HEAD" ] || { echo "upstream HEAD $HEAD != upstream.lock $LOCK" >&2; exit 1; }
[ -z "$(git -C "$YANEURAOU" status --porcelain)" ] || { echo "upstream working copy is modified" >&2; exit 1; }
# リポジトリ内の写しが upstream と同じであること（改行の違いは無視して比べる）。
diff -q <(tr -d '\r' < "$HERE/solver/upstream/peta_shock_solver.h") <(tr -d '\r' < "$YANEURAOU/source/book/peta_shock_solver.h") >/dev/null \
  || { echo "solver header differs from upstream" >&2; exit 1; }
if [ ! -d "$WORK/upstream/source" ]; then mkdir -p "$WORK/upstream"; cp -r "$YANEURAOU/source" "$WORK/upstream/source"; fi
SRC=$WORK/upstream/source

# 本番（build.sh / build_dev.sh）と同じフラグ。Linux では -D_LINUX が要る。
BASE='-std=c++17 -fpermissive -DHASH_KEY_BITS=128 -DNDEBUG -Wno-unused-parameter -DUNICODE -DMATERIAL_LEVEL=1 -DTARGET_CPU="AVX2" -DUSE_AVX2 -DUSE_BMI2 -mbmi -mbmi2 -mavx2 -march=corei7-avx -DYANEURAOU_ENGINE_MATERIAL'
. "$HERE/scripts/build_defines.sh"

upstream_make() { # objdir target extra_cpp extra_ld
  ( cd "$SRC" && make -j"$JOBS" normal YANEURAOU_EDITION=YANEURAOU_ENGINE_MATERIAL MATERIAL_LEVEL=1 TARGET_CPU=AVX2 COMPILER=clang++ \
      OBJDIR="$1" TARGET="$2" EXTRA_CPPFLAGS="-DHASH_KEY_BITS=128 $3" EXTRA_LDFLAGS="$4" > "$1.log" 2>&1 ) || { tail -20 "$1.log" >&2; exit 1; }
}

build_petad() { # compiler "flags" objdir out default_solver [link extras...]
  local cxx=$1 flags=$2 objdir=$3 out=$4 solver=$5; shift 5
  petad_build_defines "$HERE" "$HERE/src/petad_fast_solver.h" "$cxx" "$flags"
  $cxx $flags "${PETAD_DEFINES[@]}" -DPETAD_DEFAULT_SOLVER="$solver" -I"$SRC" -I"$HERE/src" -c "$HERE/src/petad.cpp" -o "$out.o"
  local objs
  mapfile -t objs < <(find "$objdir" -name '*.o' ! -path "$objdir/main.o" | sort)
  $cxx -o "$out" "$out.o" "${objs[@]}" $flags "$@"
  rm -f "$out.o"
  echo "built $out"
}

for v in "${VARIANTS[@]}"; do
  case "$v" in
  release)
    FLAGS="$BASE -D_LINUX -O3 -ffast-math -flto"
    [ -x "$WORK/bin/oracle" ] || upstream_make "$WORK/obj-release" "$WORK/bin/oracle" "" ""
    build_petad clang++ "$FLAGS" "$WORK/obj-release" "$WORK/bin/petad_release" Checked -fuse-ld=lld -lpthread
    build_petad clang++ "$FLAGS" "$WORK/obj-release" "$WORK/bin/petad_ref_release" Ref -fuse-ld=lld -lpthread
    mapfile -t OBJS < <(find "$WORK/obj-release" -name '*.o' ! -path "$WORK/obj-release/main.o" | sort)
    clang++ $FLAGS -I"$SRC" "$HERE/test/tools/ybb_gen.cpp" "${OBJS[@]}" -o "$WORK/bin/ybb_gen" -fuse-ld=lld -lpthread
    for t in fast_check_test solver_diff graph_replay scale_check; do
      g++ -std=c++17 -O2 -Wall -Wextra -I"$HERE/solver/upstream" -I"$HERE/src" "$HERE/test/$t/$t.cpp" -o "$WORK/bin/$t" -lpthread
    done
    ;;
  asan)
    # AddressSanitizer + UndefinedBehaviorSanitizer。upstream の obj も同じ検査つきで作る。
    SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
    FLAGS="$BASE -D_LINUX -O1 $SAN"
    [ -x "$WORK/bin/oracle_asan" ] || upstream_make "$WORK/obj-asan" "$WORK/bin/oracle_asan" "$SAN" "$SAN"
    build_petad clang++ "$FLAGS" "$WORK/obj-asan" "$WORK/bin/petad_asan" Checked -fuse-ld=lld -lpthread
    for t in fast_check_test solver_diff; do
      clang++ -std=c++17 -O1 $SAN -Wall -Wextra -I"$HERE/solver/upstream" -I"$HERE/src" "$HERE/test/$t/$t.cpp" -o "$WORK/bin/${t}_asan" -lpthread
    done
    ;;
  tsan)
    SAN="-fsanitize=thread -fno-omit-frame-pointer -g"
    FLAGS="$BASE -D_LINUX -O1 $SAN"
    [ -x "$WORK/bin/oracle_tsan" ] || upstream_make "$WORK/obj-tsan" "$WORK/bin/oracle_tsan" "$SAN" "$SAN"
    build_petad clang++ "$FLAGS" "$WORK/obj-tsan" "$WORK/bin/petad_tsan" Checked -fuse-ld=lld -lpthread
    ;;
  mingw)
    # Windows 用の経路（_wfopen・MoveFileEx・共有メモリ・CreateProcess・Job）の確認用。本番の clang ではなく mingw の g++。
    CXX=x86_64-w64-mingw32-g++-posix
    FLAGS="$BASE -O2"
    mkdir -p "$WORK/obj-mingw"
    SOURCES=$(cd "$SRC" && make -pn YANEURAOU_EDITION=YANEURAOU_ENGINE_MATERIAL 2>/dev/null | sed -n 's/^SOURCES *:\{0,1\}= *//p' | head -1)
    compile_one() { # 1ファイルをコンパイルする（xargs から並列に呼ぶ）
      local o="$WORK/obj-mingw/${1%.cpp}.o"
      mkdir -p "$(dirname "$o")"
      [ -f "$o" ] || $CXX $FLAGS -fno-exceptions -fno-rtti -DNO_EXCEPTIONS -c "$1" -o "$o"
    }
    export -f compile_one; export CXX FLAGS WORK
    ( cd "$SRC" && for s in $SOURCES; do [ "$s" = main.cpp ] || echo "$s"; done | xargs -P "$JOBS" -n 1 bash -c 'compile_one "$0"' ) > "$WORK/obj-mingw.log" 2>&1 \
      || { tail -20 "$WORK/obj-mingw.log" >&2; exit 1; }
    build_petad $CXX "$FLAGS" "$WORK/obj-mingw" "$WORK/bin/petad_mingw.exe" Checked -static -Wl,--stack,25000000 -lpthread -lpsapi
    $CXX -std=c++17 -O2 -Wall -Wextra -I"$HERE/solver/upstream" -I"$HERE/src" "$HERE/test/fast_check_test/fast_check_test.cpp" -o "$WORK/bin/fast_check_test.exe" -static -lpsapi
    $CXX -std=c++17 -O2 -Wall -Wextra -I"$HERE/solver/upstream" -I"$HERE/src" "$HERE/test/scale_check/scale_check.cpp" -o "$WORK/bin/scale_check.exe" -static -lpsapi
    ;;
  *) echo "unknown variant $v" >&2; exit 1 ;;
  esac
done
ls -la "$WORK/bin"
