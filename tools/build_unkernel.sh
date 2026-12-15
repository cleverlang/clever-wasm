#!/usr/bin/env bash
# Build the native cleverWASM Linux (unkernel.wasm) runner: out/unkernel_host
set -euo pipefail
cd "$(dirname "$0")/.."
[[ $(uname -s)/$(uname -m) == Darwin/arm64 ]] || { echo "build_unkernel: Apple Silicon macOS is required" >&2; exit 2; }
: "${CLEVER_BIN:?set CLEVER_BIN to the CleverLang compiler}"
bash tools/build_jit_bin.sh
cc=${CC:-clang}
flags=(-std=c11 -O3 -mcpu=native -Iout/jit -Ijit)
"$cc" "${flags[@]}" -c jit/fiber_arm64.S -o out/jit/fiber_arm64.o
"$cc" "${flags[@]}" -Wall -Wextra -Werror -c jit/unkernel_host.c -o out/jit/unkernel_host.o
"$cc" "${flags[@]}" -Wall -Wextra -Werror -c jit/unkernel_kwemu_jit.c -o out/jit/unkernel_kwemu_jit.o
objects=(out/jit/unkernel_kwemu_jit.o out/jit/cw_interp.o out/jit/cw_jit.o out/jit/jit_host.o out/jit/jit_cache.o out/jit/fiber_arm64.o out/jit/unkernel_host.o)
"$cc" "${flags[@]}" "${objects[@]}" -o out/unkernel_host
echo "build_unkernel: ok -> out/unkernel_host"
