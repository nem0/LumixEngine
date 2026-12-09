#!/usr/bin/env bash
set -euo pipefail

# Linux build for Evox. Usage: ./build.sh [release|debug|tests]
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUT="$ROOT/build"
MODE=${1:-debug}
CC=${CC:-cc}
CXX=${CXX:-c++}

CFLAGS=(-std=c11 -D_GNU_SOURCE -I"$ROOT" -I"$ROOT/../../src")
CXXFLAGS=(-std=c++20 -I"$ROOT" -I"$ROOT/../../src")
if [[ "$MODE" == release ]]; then
    CFLAGS+=(-O2 -DNDEBUG)
    CXXFLAGS+=(-O2 -DNDEBUG)
else
    CFLAGS+=(-O0 -g)
    CXXFLAGS+=(-O0 -g)
fi
if [[ "$MODE" == tests ]]; then
    CFLAGS+=(-DEX_TESTS)
    CXXFLAGS+=(-DEX_TESTS)
fi

mkdir -p "$OUT"
rm -f "$OUT"/*.o

compile_c()   { "$CC" "${CFLAGS[@]}" -c "$1" -o "$2"; }
compile_cpp() { "$CXX" "${CXXFLAGS[@]}" -c "$1" -o "$2"; }

compile_c "$ROOT/runtime.c" "$OUT/runtime.o"
compile_c "$ROOT/debugger.c" "$OUT/debugger.o"
compile_c "$ROOT/jit_x64.c" "$OUT/jit_x64.o"
compile_c "$ROOT/aot_coff.c" "$OUT/aot_coff.o"
compile_cpp "$ROOT/parser.cpp" "$OUT/parser.o"
compile_cpp "$ROOT/formatter.cpp" "$OUT/formatter.o"
compile_cpp "$ROOT/types.cpp" "$OUT/types.o"
compile_cpp "$ROOT/compiler.cpp" "$OUT/compiler.o"
compile_cpp "$ROOT/ir.cpp" "$OUT/ir.o"
compile_cpp "$ROOT/ssa_verify.cpp" "$OUT/ssa_verify.o"
compile_cpp "$ROOT/ssa_lower.cpp" "$OUT/ssa_lower.o"
compile_cpp "$ROOT/ssa_opt.cpp" "$OUT/ssa_opt.o"
compile_cpp "$ROOT/ssa_emit_bc.cpp" "$OUT/ssa_emit_bc.o"
compile_cpp "$ROOT/capi.cpp" "$OUT/capi.o"
compile_cpp "$ROOT/platform.cpp" "$OUT/platform.o"

if [[ "$MODE" == tests ]]; then
    compile_cpp "$ROOT/tests/main.cpp" "$OUT/tests_main.o"
    "$CXX" "$OUT/tests_main.o" "$OUT/parser.o" "$OUT/formatter.o" "$OUT/types.o" "$OUT/compiler.o" "$OUT/ir.o" \
        "$OUT/ssa_verify.o" "$OUT/ssa_lower.o" "$OUT/ssa_opt.o" "$OUT/ssa_emit_bc.o" \
        "$OUT/capi.o" "$OUT/platform.o" "$OUT/runtime.o" "$OUT/debugger.o" "$OUT/jit_x64.o" "$OUT/aot_coff.o" -lm -o "$OUT/tests"
else
    compile_c "$ROOT/evoxc.c" "$OUT/evoxc.o"
    "$CXX" "$OUT/evoxc.o" "$OUT/parser.o" "$OUT/formatter.o" "$OUT/types.o" "$OUT/compiler.o" "$OUT/ir.o" \
        "$OUT/ssa_verify.o" "$OUT/ssa_lower.o" "$OUT/ssa_opt.o" "$OUT/ssa_emit_bc.o" \
        "$OUT/capi.o" "$OUT/platform.o" "$OUT/runtime.o" "$OUT/debugger.o" "$OUT/jit_x64.o" "$OUT/aot_coff.o" -lm -o "$OUT/evoxc"
fi

if [[ "$MODE" == tests ]]; then
    echo "Built: $OUT/tests"
else
    echo "Built: $OUT/evoxc"
fi
