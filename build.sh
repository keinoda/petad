#!/bin/bash
# petad.exe をoracle(runtime/material128/YO-MATERIAL.exe)と同じ設定・同じobjでビルドする。
# 先に tools/build_upstream.ps1 で upstream/YaneuraOu/obj-material128 を作っておくこと。
set -euo pipefail
export PATH=/mingw64/bin:/usr/bin:$PATH
ROOT=${YOSC:?set YOSC to the folder that holds upstream/YaneuraOu and runtime}
SRC=$ROOT/upstream/YaneuraOu/source
OBJ=$ROOT/upstream/YaneuraOu/obj-material128
FLAGS='-std=c++17 -fpermissive -DHASH_KEY_BITS=128 -O3 -ffast-math -DNDEBUG -Wno-unused-parameter -DUNICODE -DMATERIAL_LEVEL=1 -DTARGET_CPU="AVX2" -DUSE_AVX2 -DUSE_BMI2 -mbmi -mbmi2 -mavx2 -march=corei7-avx -DYANEURAOU_ENGINE_MATERIAL -flto'
mkdir -p $ROOT/runtime/petad $ROOT/tools/petad/obj
clang++ $FLAGS -I$SRC -c $ROOT/tools/petad/petad.cpp -o $ROOT/tools/petad/obj/petad.o
OBJS=$(find $OBJ -name '*.o' ! -path "$OBJ/main.o" | sort)
clang++ -o $ROOT/runtime/petad/petad.exe $ROOT/tools/petad/obj/petad.o $OBJS -fuse-ld=lld -static -Wl,--stack,25000000 -lpthread -lpsapi $FLAGS
echo built $ROOT/runtime/petad/petad.exe
