#!/usr/bin/env bash
# Build bin/wasmfyi-clever-wasm for this host (AArch64 macOS / Linux / Android, x86_64 Linux).
#
# Sources, first match wins:
#   ./vendor                 written by vendor.sh: verified C and host runtime, needs only a C compiler
#   $CLEVER_WASM_DIR         a clever-wasm checkout
#   ../..                    this directory inside a clever-wasm checkout
# In a checkout, missing or stale generated C is regenerated when CLEVER_BIN names a CleverLang
# compiler (0.3.2; every entry point with --require-noabort).
#
#   CC (clang, else cc)      CPU_FLAGS (-mcpu=native / -march=native)
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
CC=${CC:-$(command -v clang || echo cc)}

case $(uname -s)/$(uname -m) in
  Darwin/arm64|Linux/aarch64|Linux/arm64)
    jit=cw_jit entry=jit_api suffix= gen=out/jit cpu=-mcpu=native ;;
  Linux/x86_64)
    jit=cw_jit_x86_64 entry=jit_x86_64_api suffix=_x86_64 gen=out/jit_x86_64 cpu=-march=native ;;
  *) echo "clever-wasm: no JIT for $(uname -s)/$(uname -m)" >&2; exit 2 ;;
esac

if [[ -d $here/vendor ]]; then
  root=$here/vendor gen=gen
else
  root=${CLEVER_WASM_DIR:-$here/../..}
  [[ -f $root/jit/jit_host$suffix.c ]] || { echo "clever-wasm: run vendor.sh or set CLEVER_WASM_DIR to a clever-wasm checkout" >&2; exit 2; }
  if [[ -n ${CLEVER_BIN:-} ]]; then
    mkdir -p "$root/$gen"
    (cd "$root"
     for u in cw_interp:api "$jit:$entry"; do
       c=$gen/${u%%:*} src=src/${u#*:}.clvr
       [[ -s $c.c && -s $c.h && -z $(find src -name '*.clvr' -newer "$c.c" | head -1) ]] && continue
       CLEVER_TV=strict "$CLEVER_BIN" c "$src" --require-noabort -o "$c.c"
       "$CLEVER_BIN" header "$src" -o "$c.h"
     done)
  fi
fi
for f in cw_interp "$jit"; do
  [[ -s $root/$gen/$f.c && -s $root/$gen/$f.h ]] || { echo "clever-wasm: $root/$gen/$f.c is missing; set CLEVER_BIN" >&2; exit 2; }
done

read -r -a cpu <<< "${CPU_FLAGS:-$cpu}"
flags=(-std=c11 -O2 "${cpu[@]}" "-I$root/jit" "-I$root/$gen" -ffunction-sections -fdata-sections)
gen_warn=(-Wno-unused-function -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable)
obj=$here/bin/obj
mkdir -p "$obj"
pids=()
for f in cw_interp "$jit"; do # about a minute of C compiler time each
  "$CC" "${flags[@]}" "${gen_warn[@]}" -c "$root/$gen/$f.c" -o "$obj/$f.o" & pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done
objs=("$obj/cw_interp.o" "$obj/$jit.o")
for s in "$root/jit/jit_host$suffix.c" "$root/jit/jit_cache$suffix.c" "$root/jit/wasi_p1.c" "$here/adapter.c"; do
  o=$obj/$(basename "${s%.c}").o
  "$CC" "${flags[@]}" -Wall -Wextra -Werror -c "$s" -o "$o"
  objs+=("$o")
done
if [[ $(uname -s) == Darwin ]]; then link=(-Wl,-dead_strip); else link=(-Wl,--gc-sections -lm -pthread); fi
"$CC" "${flags[@]}" "${objs[@]}" "${link[@]}" -o "$here/bin/wasmfyi-clever-wasm"
echo "clever-wasm: built $here/bin/wasmfyi-clever-wasm" >&2
