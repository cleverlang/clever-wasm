#!/usr/bin/env bash
# Build the verified @noabort(strict) x86_64 JIT (clever-wasm, AMD Zen 5 target).
#
# Modes:
#   ./tools/build_jit_x86_64.sh emit   # Emit C via CleverLang 0.3.0 + verify 0 trap sites
#   ./tools/build_jit_x86_64.sh cc     # Compile out/jit_test_x86_64 & out/jit_bench_x86_64 (Linux x86_64)
#   ./tools/build_jit_x86_64.sh all    # Run emit + cc (default)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CLVR="${CLVR:-/Users/betterclever/projects/clever/worktrees/release-030/.lake/build/bin/clever}"
CC="${CC:-clang}"
OUT="$ROOT/out/jit_x86_64"
MODE="${1:-all}"

emit_c() {
  mkdir -p "$OUT"
  echo "[1/3] Checking zero trap sites (src/jit_x86_64_api.clvr)..."
  "$CLVR" checks "$ROOT/src/jit_x86_64_api.clvr"
  echo "[2/3] Emitting C (--require-noabort) -> out/jit_x86_64/cw_jit_x86_64.c..."
  "$CLVR" c "$ROOT/src/jit_x86_64_api.clvr" --require-noabort -o "$OUT/cw_jit_x86_64.c"
  echo "[3/3] Emitting interpreter C (--require-noabort) -> out/jit_x86_64/cw_interp.c..."
  "$CLVR" c "$ROOT/src/api.clvr" --require-noabort -o "$OUT/cw_interp.c"
  "$CLVR" header "$ROOT/src/jit_x86_64_api.clvr" -o "$OUT/cw_jit_x86_64.h"
  "$CLVR" header "$ROOT/src/api.clvr" -o "$OUT/cw_interp.h"
}

build_cc() {
  mkdir -p "$ROOT/out"
  CFLAGS=(-std=c11 -O3 -march=native -Wall -Wextra -Werror "-I$ROOT/jit" "-I$OUT")
  echo "[cc] Building out/jit_test_x86_64..."
  "$CC" "${CFLAGS[@]}" \
    "$ROOT/jit/jit_host_x86_64.c" "$ROOT/jit/jit_cache_x86_64.c" "$ROOT/jit/jit_test_x86_64.c" \
    "$OUT/cw_jit_x86_64.c" "$OUT/cw_interp.c" -lm -o "$ROOT/out/jit_test_x86_64"
  echo "[cc] Building out/jit_bench_x86_64..."
  "$CC" "${CFLAGS[@]}" \
    "$ROOT/jit/jit_host_x86_64.c" "$ROOT/jit/jit_cache_x86_64.c" "$ROOT/jit/jit_bench_x86_64.c" \
    "$OUT/cw_jit_x86_64.c" "$OUT/cw_interp.c" -lm -o "$ROOT/out/jit_bench_x86_64"
}

case "$MODE" in
  emit) emit_c ;;
  cc)   build_cc ;;
  all)  emit_c; build_cc ;;
  *)    echo "Usage: $0 [emit|cc|all]" >&2; exit 2 ;;
esac
