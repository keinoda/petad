#!/bin/bash
# Linux で、Windows 用の petad（mingw 向け exe）を wine で動かして e2e 試験（test/e2e/run.py）にかける準備をする。
# 本番機の MSYS2 が無いところで、Windows 用の経路を確かめるためのもの。
# Linux で e2e を動かすだけなら wine もこのスクリプトも要らない: test/linux/build_linux.sh WORK release で作った
# Linux 用の petad と oracle をそのまま渡す。
#   python3 test/e2e/run.py --petad WORK/bin/petad_release --oracle WORK/bin/oracle
#   [DEFAULT_SOLVER=Ref|Fast|Checked] [FAST_HEADER=候補.h] [FLAGS_EXTRA=-flto] test/e2e/setup_linux.sh [作業フォルダー]
# 作業フォルダーの既定は build/linux（.gitignore 済み）。その中に次を作る。2回目からは petad などの作り直しだけで済む。
#   YaneuraOu/      upstream.lock の commit のやねうら王
#   YO-MATERIAL     oracle（Linux 用。makebook peta_shock を動かす）
#   gen_fixture     fixture の生成と検査（gen_fixture.cpp）
#   petad.exe       petad（mingw 向け。wine で動かす）。DEFAULT_SOLVER と FAST_HEADER の意味は build_dev.sh と同じ
#   wine-run        exe を wine で起動するスクリプト（run.py の --wine に渡す）。実行のたびに作り直す
# 要るもの（Ubuntu 24.04 の例）: apt-get install clang lld g++-mingw-w64-x86-64 wine64 git python3
# 環境変数（どれも省略できる）:
#   CXX        Linux 用のコンパイラ（既定 clang++）
#   CROSS_CXX  Windows 用のコンパイラ（既定 "clang++ --target=x86_64-w64-mingw32"）
#   WINE       wine の実行ファイル（既定は PATH の wine64、無ければ wine、無ければ /usr/lib/wine/wine64）
#
# フラグは build_dev.sh と同じだが、-flto は既定では付けない（ビルドが数倍遅くなる）。付けるときは FLAGS_EXTRA=-flto とし、
# obj が混ざらないように作業フォルダーを分ける（例: FLAGS_EXTRA=-flto test/e2e/setup_linux.sh build/linux-lto）。
# コンパイラは本番機の MSYS2 の clang とは別の版になる。
# ここで通っても、本番用の exe は本番機でビルドして scripts/validate_full.py で確かめること。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
WORK=${1:-$REPO/build/linux}
mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)
NATIVE=${CXX:-clang++}
CROSS=${CROSS_CXX:-clang++ --target=x86_64-w64-mingw32}
WINE=${WINE:-$(command -v wine64 || command -v wine || echo /usr/lib/wine/wine64)}

# 1. やねうら王を upstream.lock の commit にする。
LOCK=$(grep -o '"commit": "[0-9a-f]*"' "$REPO/upstream.lock" | head -1 | grep -o '[0-9a-f]\{40\}')
URL=$(grep -o '"url": "[^"]*"' "$REPO/upstream.lock" | head -1 | cut -d'"' -f4)
YO=$WORK/YaneuraOu
[ -d "$YO/.git" ] || git clone "$URL" "$YO"
if [ "$(git -C "$YO" rev-parse HEAD)" != "$LOCK" ]; then
  git -C "$YO" cat-file -e "$LOCK^{commit}" 2>/dev/null || git -C "$YO" fetch origin
  git -C "$YO" checkout --detach "$LOCK"
fi
SRC=$YO/source
# 写しの solver ヘッダーは upstream と同じはず（改行の違いは無視して比べる）。
cmp -s <(tr -d '\r' < "$REPO/solver/upstream/peta_shock_solver.h") <(tr -d '\r' < "$SRC/book/peta_shock_solver.h") \
  || { echo "solver header differs from upstream" >&2; exit 1; }

# 2. やねうら王（MATERIAL 版、128bit key）の obj を、Linux 用と mingw 用に作る。
#    ソースの一覧は、この commit の source/Makefile で YANEURAOU_EDITION = YANEURAOU_ENGINE_MATERIAL のときのもの。
FLAGS='-std=c++17 -fpermissive -DHASH_KEY_BITS=128 -O3 -ffast-math -DNDEBUG -Wno-unused-parameter -DUNICODE -DMATERIAL_LEVEL=1 -DTARGET_CPU="AVX2" -DUSE_AVX2 -DUSE_BMI2 -mbmi -mbmi2 -mavx2 -march=corei7-avx -DYANEURAOU_ENGINE_MATERIAL'
FLAGS="$FLAGS ${FLAGS_EXTRA:-}"
SOURCES="main.cpp types.cpp bitboard.cpp misc.cpp movegen.cpp position.cpp usi.cpp usioption.cpp thread.cpp tt.cpp movepick.cpp timeman.cpp memory.cpp engine.cpp search.cpp score.cpp benchmark.cpp tune.cpp book/book.cpp book/apery_book.cpp book/policybook.cpp extra/bitop.cpp extra/long_effect.cpp extra/sfen_packer.cpp mate/mate.cpp mate/mate1ply_without_effect.cpp mate/mate1ply_with_effect.cpp mate/mate_solver.cpp eval/evaluate_bona_piece.cpp eval/evaluate.cpp eval/evaluate_io.cpp eval/evaluate_mir_inv_tools.cpp eval/material/evaluate_material.cpp testcmd/unit_test.cpp testcmd/mate_test_cmd.cpp testcmd/normal_test_cmd.cpp book/makebook.cpp book/makebook2025.cpp engine/yaneuraou-engine/yaneuraou-search.cpp"
build_one() {
  local o=$OBJ/${1%.cpp}.o
  [ -f "$o" ] && return 0
  mkdir -p "$(dirname "$o")"
  $COMPILER $FLAGS -I"$SRC" -c "$SRC/$1" -o "$o.tmp" 2> "$o.log" && mv "$o.tmp" "$o" || { echo "FAILED $1" >&2; tail -20 "$o.log" >&2; return 255; }
}
export -f build_one
build_objects() {
  echo "やねうら王の obj を作る: $2"
  COMPILER=$1 OBJ=$2 SRC=$SRC FLAGS=$FLAGS xargs -P "$(nproc)" -I{} bash -c 'build_one {}' < <(printf '%s\n' $SOURCES)
}
build_objects "$NATIVE" "$WORK/obj-linux"
build_objects "$CROSS" "$WORK/obj-mingw"
objects() { mapfile -t OBJS < <(find "$1" -name '*.o' "${@:2}" | sort); }  # 結果は配列 OBJS

# 3. oracle と gen_fixture（Linux 用）。
objects "$WORK/obj-linux"
$NATIVE -o "$WORK/YO-MATERIAL" "${OBJS[@]}" -fuse-ld=lld -lpthread $FLAGS
objects "$WORK/obj-linux" ! -path "$WORK/obj-linux/main.o"
$NATIVE $FLAGS -I"$SRC" "$HERE/gen_fixture.cpp" "${OBJS[@]}" -fuse-ld=lld -lpthread -o "$WORK/gen_fixture"

# 4. petad（mingw 用）。build_dev.sh と同じ組み立て（版の識別情報も同じく埋め込む）。
DEFAULT_SOLVER=${DEFAULT_SOLVER:-Ref}
case "$DEFAULT_SOLVER" in Ref|Fast|Checked) ;; *) echo "DEFAULT_SOLVER must be Ref, Fast or Checked" >&2; exit 1 ;; esac
EXTRA=("-DPETAD_DEFAULT_SOLVER=$DEFAULT_SOLVER")
FAST_FILE=$REPO/src/petad_fast_solver.h
if [ -n "${FAST_HEADER:-}" ]; then
  FAST_FILE=$(cd "$(dirname "$FAST_HEADER")" && pwd)/$(basename "$FAST_HEADER")
  EXTRA+=("-DPETAD_FAST_SOLVER=\"$FAST_FILE\"")
fi
. "$REPO/scripts/build_defines.sh"
petad_build_defines "$REPO" "$FAST_FILE" "${CROSS%% *}" "$CROSS $FLAGS"
$CROSS $FLAGS "${EXTRA[@]}" "${PETAD_DEFINES[@]}" -I"$SRC" -c "$REPO/src/petad.cpp" -o "$WORK/petad.o"
objects "$WORK/obj-mingw" ! -path "$WORK/obj-mingw/main.o"
$CROSS -o "$WORK/petad.exe" "$WORK/petad.o" "${OBJS[@]}" -fuse-ld=lld -static -Wl,--stack,25000000 -lpthread -lpsapi $FLAGS
rm -f "$WORK/petad.o"

# 5. wine の起動スクリプト。環境変数を最小にする（元の環境のままだと wine が起動時に落ちることがあった）。
cat > "$WORK/wine-run" <<EOF
#!/bin/bash
exec env -i HOME="\${HOME:-/root}" USER="\${USER:-root}" PATH=/usr/bin:/bin WINEPREFIX="$WORK/wineprefix" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml=" "$WINE" "\$@"
EOF
chmod +x "$WORK/wine-run"

echo "できた（petad の起動時の方式は $DEFAULT_SOLVER）。試験は:"
echo "  python3 \"$HERE/run.py\" --petad \"$WORK/petad.exe\" --wine \"$WORK/wine-run\" --oracle \"$WORK/YO-MATERIAL\""
echo "注意: wine は Job のメモリ上限を保持しないので、petad は高速版の子プロセスを動かさない（仕様どおり setup_failed）。"
echo "  このため wine では「checked で fast が ref と一致」の項目が失敗する。試験に限って上限の確認を省くには、"
echo "  $WORK/wine-run の env の並びに PETAD_ENABLE_TEST_HOOKS=1 PETAD_TEST_TRUST_JOB=1 を足す"
echo "  （wine-run はこのスクリプトを実行するたびに作り直されるので、そのつど足し直す）。"
