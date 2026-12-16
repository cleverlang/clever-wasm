#!/usr/bin/env bash
# Build the standalone `clever-wasm` runner (WASI Preview 1 modules, WASI Preview 2 components).
#
#   tools/build_cli.sh            native build for this host -> out/clever-wasm
#                                  (Apple Silicon macOS: ARM64 JIT; Linux x86_64: x86_64 JIT)
#   tools/build_cli.sh --asan     additionally out/clever-wasm-asan (host C under
#                                  -fsanitize=address,undefined; verified generated C linked as is)
#   tools/build_cli.sh --emit-x86 (macOS) regenerate out/jit_x86_64/{cw_jit_x86_64,cw_interp,cw_component}.{c,h}
#                                  with CleverLang --require-noabort for a later Linux x86_64 build
#
# All host C (jit/wasi_p1.c, jit/wasi_p2.c, jit/component_host.c, jit/clever_wasm_cli.c and the JIT
# host runtime) is compiled with -Wall -Wextra -Werror. The CleverLang translation units are
# regenerated with --require-noabort.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
: "${CLEVER_BIN:=/Users/betterclever/projects/clever/worktrees/cleverlang-031-flow-switch/.lake/build/bin/clever}"
export CLEVER_BIN CLEVER_TV=strict
CC=${CC:-clang}
asan=0
emit_x86=0
for a in "$@"; do
  case $a in
    --asan) asan=1 ;;
    --emit-x86) emit_x86=1 ;;
    *) echo "usage: $0 [--asan] [--emit-x86]" >&2; exit 2 ;;
  esac
done
WARN=(-Wall -Wextra -Werror)
GEN_WARN=(-Wno-unused-function -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable)

emit_x86_c() {
  local OUT=out/jit_x86_64
  mkdir -p "$OUT"
  [[ -x $CLEVER_BIN ]] || { echo "build_cli: CLEVER_BIN=$CLEVER_BIN is not executable" >&2; exit 2; }
  "$CLEVER_BIN" c src/jit_x86_64_api.clvr --require-noabort -o "$OUT/cw_jit_x86_64.c"
  "$CLEVER_BIN" header src/jit_x86_64_api.clvr -o "$OUT/cw_jit_x86_64.h"
  "$CLEVER_BIN" c src/api.clvr --require-noabort -o "$OUT/cw_interp.c"
  "$CLEVER_BIN" header src/api.clvr -o "$OUT/cw_interp.h"
  "$CLEVER_BIN" c src/component_model.clvr --require-noabort -o "$OUT/cw_component.c"
  "$CLEVER_BIN" header src/component_model.clvr -o "$OUT/cw_component.h"
  echo "build_cli: emitted $OUT/{cw_jit_x86_64,cw_interp,cw_component}.{c,h} (--require-noabort)"
}

if [[ $emit_x86 == 1 ]]; then emit_x86_c; exit 0; fi

case "$(uname -s)/$(uname -m)" in
  Darwin/arm64)
    bash tools/build_jit_bin.sh >/dev/null
    FLAGS=(-std=c11 -O2 -mcpu=native -Iout/jit -Ijit)
    # Component Model decoder and Canonical ABI: its own verified translation unit
    g=out/jit/cw_component
    if [[ ! -s $g.c || ! -s $g.h || -n $(find src -name '*.clvr' -newer $g.c | head -1) ]]; then
      "$CLEVER_BIN" c src/component_model.clvr --require-noabort -o $g.c
      "$CLEVER_BIN" header src/component_model.clvr -o $g.h
    fi
    [[ -s $g.o && $g.o -nt $g.c ]] || "$CC" "${FLAGS[@]}" "${GEN_WARN[@]}" -c $g.c -o $g.o
    GEN_OBJS=(out/jit/cw_interp.o out/jit/cw_jit.o $g.o)
    HOST_SRCS=(jit/jit_host.c jit/jit_cache.c)
    LIBS=()
    O=out/cli
    ;;
  Linux/x86_64)
    OUT=out/jit_x86_64
    [[ -s $OUT/cw_jit_x86_64.c && -s $OUT/cw_interp.c && -s $OUT/cw_jit_x86_64.h && -s $OUT/cw_interp.h &&
       -s $OUT/cw_component.c && -s $OUT/cw_component.h ]] ||
      { echo "build_cli: run 'tools/build_cli.sh --emit-x86' on the CleverLang host first" >&2; exit 2; }
    FLAGS=(-std=c11 -O2 -march=native "-I$OUT" -Ijit)
    O=out/cli_x86_64
    mkdir -p "$O"
    for g in cw_interp cw_jit_x86_64 cw_component; do  # the verified C is large: rebuild only when it changed
      [[ -s $O/$g.o && $O/$g.o -nt $OUT/$g.c ]] || "$CC" "${FLAGS[@]}" "${GEN_WARN[@]}" -c "$OUT/$g.c" -o "$O/$g.o"
    done
    GEN_OBJS=("$O/cw_interp.o" "$O/cw_jit_x86_64.o" "$O/cw_component.o")
    HOST_SRCS=(jit/jit_host_x86_64.c jit/jit_cache_x86_64.c)
    LIBS=(-lm -lpthread)
    ;;
  *) echo "build_cli: unsupported host $(uname -s)/$(uname -m)" >&2; exit 2 ;;
esac
mkdir -p "$O"

build() { # $1 = output binary, $2.. = extra flags
  local bin=$1; shift
  local tag; tag=$(basename "$bin")
  local objs=()
  for s in "${HOST_SRCS[@]}" jit/wasi_p1.c jit/wasi_p2.c jit/component_host.c jit/clever_wasm_cli.c; do
    local o="$O/$tag.$(basename "${s%.c}").o"
    "$CC" "${FLAGS[@]}" "$@" "${WARN[@]}" -c "$s" -o "$o"
    objs+=("$o")
  done
  "$CC" "${FLAGS[@]}" "$@" "${objs[@]}" "${GEN_OBJS[@]}" ${LIBS[@]+"${LIBS[@]}"} -o "$bin"
  echo "build_cli: ok -> $bin"
}

build out/clever-wasm
if [[ $asan == 1 ]]; then
  build out/clever-wasm-asan -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined
fi
