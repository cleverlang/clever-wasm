#!/usr/bin/env bash
# Build the standalone `clever-wasm` runner (WASI Preview 1 modules, WASI Preview 2 components).
#
#   tools/build_cli.sh            native build for this host -> out/clever-wasm
#                                  (Apple Silicon macOS, Linux / Android AArch64: ARM64 JIT;
#                                  Linux x86_64: x86_64 JIT)
#   tools/build_cli.sh --pure     Darwin ARM64, CleverLang 0.4 with guarded Jit -> out/clever-wasm-pure
#   tools/build_cli.sh --asan     additionally out/clever-wasm-asan (host C under
#                                  -fsanitize=address,undefined; verified generated C linked as is)
#   tools/build_cli.sh --emit-x86 (macOS) regenerate out/jit_x86_64/{cw_jit_x86_64,cw_interp,cw_component}.{c,h}
#                                  with CleverLang --require-noabort for a later Linux x86_64 build
#
# All host C (jit/wasi_p1.c, jit/wasi_p2.c, jit/component_host.c, jit/clever_wasm_cli.c and the JIT
# host runtime) is compiled with -Wall -Wextra -Werror. The CleverLang translation units are
# regenerated with --require-noabort. CLEVER_BIN is only needed where the generated C is missing or
# stale, so a Linux / Android box can build from C emitted on a Mac. JIT_OUT (default out) keeps one
# output root per host OS on AArch64; CC and CPU_FLAGS as in tools/build_jit_bin.sh.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
# Use the installed 0.4 toolchain unless the caller selects a local build.
: "${CLEVER_BIN:=clever}"
CLEVER_BIN="$(command -v "$CLEVER_BIN" || printf '%s' "$CLEVER_BIN")"
if [[ $# == 1 && $1 == --pure ]]; then
  mkdir -p out
  exec "$CLEVER_BIN" c cli/src/cli_main.clvr --exe --llvm --cleverlibc --platform darwin-arm64 --release -o out/clever-wasm-pure
fi
export CLEVER_BIN CLEVER_TV=strict
CC=${CC:-clang}
asan=0
emit_x86=0
for a in "$@"; do
  case $a in
    --asan) asan=1 ;;
    --emit-x86) emit_x86=1 ;;
    *) echo "usage: $0 [--asan] [--emit-x86] | --pure" >&2; exit 2 ;;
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
  Darwin/arm64|Linux/aarch64|Linux/arm64)
    R=${JIT_OUT:-out}
    GEN=$R/jit
    JIT_TU=cw_jit
    INTERP_OPT=-O3
    mkdir -p "$GEN"
    for e in cw_interp:api cw_jit:jit_api cw_component:component_model; do
      g=$GEN/${e%%:*}
      if [[ -x $CLEVER_BIN && ( ! -s $g.c || ! -s $g.h || -n $(find src -name '*.clvr' -newer "$g.c" 2>/dev/null | head -1) ) ]]; then
        "$CLEVER_BIN" c "src/${e#*:}.clvr" --require-noabort -o "$g.c"
        "$CLEVER_BIN" header "src/${e#*:}.clvr" -o "$g.h"
      fi
      [[ -s $g.c && -s $g.h ]] || { echo "build_cli: $g.c missing; set CLEVER_BIN" >&2; exit 2; }
    done
    read -r -a cpu <<< "${CPU_FLAGS:--mcpu=native}"
    HOST_SRCS=(jit/jit_host.c jit/jit_cache.c)
    O=$R/cli
    BIN=$R/clever-wasm
    ;;
  Linux/x86_64)
    OUT=out/jit_x86_64
    [[ -s $OUT/cw_jit_x86_64.c && -s $OUT/cw_interp.c && -s $OUT/cw_jit_x86_64.h && -s $OUT/cw_interp.h &&
       -s $OUT/cw_component.c && -s $OUT/cw_component.h ]] ||
      { echo "build_cli: run 'tools/build_cli.sh --emit-x86' on the CleverLang host first" >&2; exit 2; }
    GEN=$OUT
    JIT_TU=cw_jit_x86_64
    INTERP_OPT=-O2
    read -r -a cpu <<< "${CPU_FLAGS:--march=native}"
    HOST_SRCS=(jit/jit_host_x86_64.c jit/jit_cache_x86_64.c)
    O=out/cli_x86_64
    BIN=out/clever-wasm
    ;;
  *) echo "build_cli: unsupported host $(uname -s)/$(uname -m)" >&2; exit 2 ;;
esac
mkdir -p "$O"
FLAGS=(-std=c11 -O2 "${cpu[@]}" "-I$GEN" -Ijit -ffunction-sections -fdata-sections)
if [[ $(uname -s) == Darwin ]]; then
  LIBS=(-Wl,-dead_strip)
else
  LIBS=(-Wl,--gc-sections -lm -pthread)
fi

# The verified C is large: rebuild a unit only when it or these flags changed. The JIT compiler unit is
# built for size: an eighth of the binary and 0.4 MiB of resident code for 1% of compile time.
gen_obj() { # $1 = unit, $2.. = its flags
  local unit=$1; shift
  [[ -s $O/$unit.o && $O/$unit.o -nt $GEN/$unit.c && $O/$unit.o -nt tools/build_cli.sh ]] ||
    "$CC" "${FLAGS[@]}" "$@" "${GEN_WARN[@]}" -c "$GEN/$unit.c" -o "$O/$unit.o"
}
# The interpreter's speed must not depend on what the linker puts in front of it (up to 20% on Zen 5,
# 10% on Apple M5: docs/DETERMINISTIC_JIT.md). Start its functions on a cache line and, on x86_64, the
# blocks that are only jumped to (the opcode handlers) on 32 bytes.
INTERP_ALIGN=(-falign-functions=64)
if [[ $(uname -m) == x86_64 ]]; then
  if "$CC" -dM -E -x c /dev/null | grep -q __clang__; then INTERP_ALIGN+=(-mllvm -align-all-nofallthru-blocks=5)
  else INTERP_ALIGN+=(-falign-jumps=32); fi
fi
gen_obj cw_interp "$INTERP_OPT" "${INTERP_ALIGN[@]}"
gen_obj "$JIT_TU" -Os
gen_obj cw_component -O2
GEN_OBJS=("$O/cw_interp.o" "$O/$JIT_TU.o" "$O/cw_component.o")

# Dynamic linking is a third of a cold start on Linux, and nothing here needs it (no dlopen, no name
# service): link a static PIE where the C library offers one. CW_STATIC=0 opts out.
STATIC=()
if [[ $(uname -s) == Linux && ${CW_STATIC:-1} == 1 ]] && ! "$CC" -dM -E -x c /dev/null | grep -q __ANDROID__ &&
   echo 'int main(void){return 0;}' | "$CC" -static-pie -x c - -x none -lm -pthread -o "$O/static-probe" 2>/dev/null &&
   "$O/static-probe"; then
  STATIC=(-static-pie)
fi

build() { # $1 = output binary, $2.. = extra flags
  local bin=$1; shift
  local tag; tag=$(basename "$bin")
  local objs=()
  for s in "${HOST_SRCS[@]}" jit/wasi_p1.c jit/wasi_p2.c jit/component_host.c jit/clever_wasm_cli.c; do
    local o="$O/$tag.$(basename "${s%.c}").o"
    "$CC" "${FLAGS[@]}" "$@" "${WARN[@]}" -c "$s" -o "$o"
    objs+=("$o")
  done
  "$CC" "${FLAGS[@]}" "$@" "${objs[@]}" "${GEN_OBJS[@]}" ${STATIC[@]+"${STATIC[@]}"} "${LIBS[@]}" -o "$bin"
  echo "build_cli: ok -> $bin"
}

build "$BIN"
if [[ $asan == 1 ]]; then
  STATIC=()
  build "$BIN-asan" -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=undefined
fi
