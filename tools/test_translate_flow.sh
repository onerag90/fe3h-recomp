#!/bin/sh
# Control-flow regression test for runtime/nvn/maxwell/translate.c (see tools/test_translate_flow.c): translates small
# branchy fragment shaders as MSL, GLSL (state machine), GLSL (structured), GLSL (structured with BRX) and GLSL (structured with copies), runs their bodies on the CPU and checks
# the results; for the BRX cases also how many case labels the state machine got.
# usage: tools/test_translate_flow.sh   (needs a C and a C++ compiler: clang or gcc)
set -e
cd "$(dirname "$0")/.."
OUT=build/test_translate_flow
mkdir -p "$OUT"
CC=${CC:-$(command -v clang || echo cc)}
CXX=${CXX:-$(command -v clang++ || echo c++)}
$CC -O1 -w tools/test_translate_flow.c runtime/nvn/maxwell/translate.c runtime/nvn/maxwell/scf_build.c \
  runtime/nvn/maxwell/scf_cfg.c runtime/nvn/maxwell/scf_dom.c runtime/nvn/maxwell/scf_sim.c -o "$OUT/gen" -lm -lpthread
for mode in msl glsl structured brx dup; do
    "$OUT/gen" "$mode" "$OUT/$mode.cpp"
    $CXX -std=c++17 -O1 -w "$OUT/$mode.cpp" -o "$OUT/$mode"
    "$OUT/$mode"
done
