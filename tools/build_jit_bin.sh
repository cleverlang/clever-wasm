#!/usr/bin/env bash
# Build the ARM64 JIT C translation units and the native drivers (out/jit_test, out/jit_bench).
set -euo pipefail
cd "$(dirname "$0")/.."
[[ $(uname -s)/$(uname -m) == Darwin/arm64 ]] || { echo "build_jit_bin: Apple Silicon macOS is required" >&2; exit 2; }
: "${CLEVER_BIN:?set CLEVER_BIN to the CleverLang compiler}"
export CLEVER_TV=strict
cc=${CC:-clang}
mkdir -p out/jit
flags=(-std=c11 -O3 -mcpu=native -Iout/jit -Ijit)
gen=(-Wno-unused-function -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable)
# Verified interpreter TU and verified JIT TU (each its own CleverLang entry). Regenerated when
# any CleverLang source is newer than the generated C (or always with JIT_REBUILD=1).
newer() { [[ ${JIT_REBUILD:-0} == 1 || ! -s $1 || -n $(find src -name '*.clvr' -newer "$1" | head -1) ]]; }
if newer out/jit/cw_interp.o; then
  "$CLEVER_BIN" c src/api.clvr --require-noabort -o out/jit/cw_interp.c
  "$CLEVER_BIN" header src/api.clvr -o out/jit/cw_interp.h
  "$cc" "${flags[@]}" "${gen[@]}" -c out/jit/cw_interp.c -o out/jit/cw_interp.o
fi
if newer out/jit/cw_jit.o; then
  "$CLEVER_BIN" c src/jit_api.clvr --require-noabort -o out/jit/cw_jit.c
  "$CLEVER_BIN" header src/jit_api.clvr -o out/jit/cw_jit.h
  "$cc" "${flags[@]}" "${gen[@]}" -c out/jit/cw_jit.c -o out/jit/cw_jit.o
fi
for source in jit_host jit_cache; do
  "$cc" "${flags[@]}" -Wall -Wextra -Werror -c "jit/$source.c" -o "out/jit/$source.o"
done
objects=(out/jit/cw_interp.o out/jit/cw_jit.o out/jit/jit_host.o out/jit/jit_cache.o)
"$cc" "${flags[@]}" -Wall -Wextra -Werror jit/jit_test.c "${objects[@]}" -o out/jit_test
"$cc" "${flags[@]}" -Wall -Wextra -Werror jit/jit_bench.c "${objects[@]}" -o out/jit_bench
echo "build_jit_bin: ok"
