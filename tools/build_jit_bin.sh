#!/usr/bin/env bash
# Build the ARM64 JIT C translation units and the native drivers ($JIT_OUT/jit_test, $JIT_OUT/jit_bench,
# $JIT_OUT/jit_determinism).
#
# Hosts: Darwin/arm64 (Apple Silicon macOS) and Linux/aarch64 (glibc, musl, Android/Termux).
#   CLEVER_BIN   CleverLang compiler. Optional when $JIT_OUT/jit/cw_{interp,jit}.{c,h} already exist
#                (e.g. generated on a Mac and copied to a Linux/aarch64 box that has no CleverLang).
#   JIT_OUT      output root (default: out). Use a separate root per host OS so objects never mix.
#   CC           C compiler (default: clang). CPU_FLAGS overrides -mcpu=native (cross builds).
set -euo pipefail
cd "$(dirname "$0")/.."
host=$(uname -s)/$(uname -m)
case $host in
  Darwin/arm64) os_flags=(); link_libs=() ;;
  Linux/aarch64|Linux/arm64) os_flags=(-D_GNU_SOURCE); link_libs=(-lm -pthread) ;;
  *) echo "build_jit_bin: unsupported host $host (need Darwin/arm64 or Linux/aarch64)" >&2; exit 2 ;;
esac
export CLEVER_TV=strict
cc=${CC:-clang}
o=${JIT_OUT:-out}
mkdir -p "$o/jit"
read -r -a cpu <<< "${CPU_FLAGS:--mcpu=native}"
flags=(-std=c11 -O3 "${cpu[@]}" ${os_flags[@]+"${os_flags[@]}"} "-I$o/jit" -Ijit)
gen=(-Wno-unused-function -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable)
# Verified interpreter TU and verified JIT TU (each its own CleverLang entry). Regenerated when
# any CleverLang source is newer than the generated C (or always with JIT_REBUILD=1); without
# CLEVER_BIN the existing generated C is compiled as-is.
newer() { [[ ${JIT_REBUILD:-0} == 1 || ! -s $1 || -n $(find src -name '*.clvr' -newer "$1" | head -1) ]]; }
stale() { [[ ! -s $1 || $2 -nt $1 ]]; }
build_tu() { # build_tu <name> <clvr entry> [C flags]
  local name=$1 entry=$2; shift 2
  if [[ -n ${CLEVER_BIN:-} ]] && newer "$o/jit/$name.c"; then
    "$CLEVER_BIN" c "$entry" --require-noabort -o "$o/jit/$name.c"
    "$CLEVER_BIN" header "$entry" -o "$o/jit/$name.h"
  fi
  [[ -s $o/jit/$name.c && -s $o/jit/$name.h ]] ||
    { echo "build_jit_bin: $o/jit/$name.c missing; set CLEVER_BIN" >&2; exit 2; }
  if stale "$o/jit/$name.o" "$o/jit/$name.c" || [[ tools/build_jit_bin.sh -nt $o/jit/$name.o ]]; then
    "$cc" "${flags[@]}" "$@" "${gen[@]}" -c "$o/jit/$name.c" -o "$o/jit/$name.o"
  fi
}
# The interpreter's speed must not depend on what the linker puts in front of it
# (docs/DETERMINISTIC_JIT.md): start its functions on a cache line.
build_tu cw_interp src/api.clvr -falign-functions=64
build_tu cw_jit src/jit_api.clvr
for source in jit_host jit_cache; do
  "$cc" "${flags[@]}" -Wall -Wextra -Werror -c "jit/$source.c" -o "$o/jit/$source.o"
done
objects=("$o/jit/cw_interp.o" "$o/jit/cw_jit.o" "$o/jit/jit_host.o" "$o/jit/jit_cache.o")
# Bionic (Android, Termux) marks strtok() deprecated; the test drivers use it single-threaded.
# Keep the diagnostic visible but non-fatal there; the host runtime above stays -Werror clean.
drv=(-Wall -Wextra -Werror)
if "$cc" -dM -E -x c /dev/null 2>/dev/null | grep -q '__ANDROID__'; then
  drv+=(-Wno-error=deprecated-declarations)
fi
"$cc" "${flags[@]}" "${drv[@]}" jit/jit_test.c "${objects[@]}" ${link_libs[@]+"${link_libs[@]}"} -o "$o/jit_test"
"$cc" "${flags[@]}" "${drv[@]}" jit/jit_bench.c "${objects[@]}" ${link_libs[@]+"${link_libs[@]}"} -o "$o/jit_bench"
"$cc" "${flags[@]}" "${drv[@]}" tests/conformance/jit_determinism.c "${objects[@]}" ${link_libs[@]+"${link_libs[@]}"} -o "$o/jit_determinism"
echo "build_jit_bin: ok ($host)"
