#!/usr/bin/env bash
set -euo pipefail

# Linux/POSIX build for self-hosted Evox. Usage: ./build.sh [release|debug|tests]
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUT="$ROOT/build"
BOOTSTRAP_C="$ROOT/bootstrap/evox_bootstrap.c"
MODE=${1:-release}
CC=${CC:-cc}
CXX=${CXX:-c++}

CFLAGS=(-std=c11 -D_GNU_SOURCE -DSTATIC_PLUGINS -I"$ROOT" -I"$ROOT/../../src")
CXXFLAGS=(-std=c++20 -DSTATIC_PLUGINS -I"$ROOT" -I"$ROOT/../../src")
if [[ "$MODE" == debug ]]; then
    CFLAGS+=(-O0 -g)
    CXXFLAGS+=(-O0 -g)
else
    CFLAGS+=(-O2 -DNDEBUG)
    CXXFLAGS+=(-O2 -DNDEBUG)
fi
if [[ "$MODE" == tests ]]; then
    CFLAGS+=(-DEX_TESTS -DEX_SELF_HOSTED)
    CXXFLAGS+=(-DEX_TESTS -DEX_SELF_HOSTED)
fi

mkdir -p "$OUT"
rm -f "$OUT"/*.o

"$CC" "${CFLAGS[@]}" -w -c "$BOOTSTRAP_C" -o "$OUT/evox_bootstrap.o"

if [[ "$MODE" == tests ]]; then
    "$CXX" "${CXXFLAGS[@]}" -c "$ROOT/tests/main.cpp" -o "$OUT/tests_main.o"
    "$CXX" "$OUT/tests_main.o" "$OUT/evox_bootstrap.o" -lm -o "$OUT/tests"
    echo "Built: $OUT/tests"
else
    "$CC" "${CFLAGS[@]}" -c "$ROOT/tools/evoxc.c" -o "$OUT/evoxc.o"
    "$CC" "$OUT/evoxc.o" "$OUT/evox_bootstrap.o" -lm -o "$OUT/evoxc"
    echo "Built: $OUT/evoxc"
fi
