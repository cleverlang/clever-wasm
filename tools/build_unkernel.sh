#!/usr/bin/env bash
# Build the native cleverWASM Linux (unkernel.wasm) runner: $JIT_OUT/unkernel_host
#
# Hosts (auto-detected):
#   Darwin/arm64   verified ARM64 JIT + fiber_arm64.S + kwemu host-JIT bridge
#   Linux/aarch64  verified ARM64 JIT + fiber_arm64.S (kwemu bridge: caps=0)
#   Linux/x86_64   verified x86_64 JIT + fiber_x86_64.S (kwemu bridge: caps=0), e.g. AMD Zen 5
# Environment:
#   CLEVER_BIN  CleverLang compiler; optional when the generated C already exists
#               (ARM64: $JIT_OUT/jit/cw_{interp,jit}.{c,h}; x86_64: $JIT_OUT/jit_x86_64/cw_{interp,jit_x86_64}.{c,h}).
#   X86_SRC     CleverLang source root for the x86_64 JIT (default: src).
#   JIT_OUT     output root (default: out). CC (default clang), CPU_FLAGS (default native).
set -euo pipefail
cd "$(dirname "$0")/.."
host=$(uname -s)/$(uname -m)
cc=${CC:-clang}
o=${JIT_OUT:-out}
# The runner caches compiled kernels on disk. This digest of everything that shapes them keeps
# one build from running another's code.
build_id() { # build_id <generated C...>
  local sum=(shasum -a 256)
  command -v shasum >/dev/null || sum=(sha256sum)
  { cat "$@" jit/*.c jit/*.h jit/*.S; echo "$host $cc ${flags[*]}"; "$cc" --version; } | "${sum[@]}" | cut -d' ' -f1
}
case $host in
  Darwin/arm64)
    JIT_OUT=$o bash tools/build_jit_bin.sh
    read -r -a cpu <<< "${CPU_FLAGS:--mcpu=native}"
    flags=(-std=c11 -O3 "${cpu[@]}" "-I$o/jit" -Ijit)
    "$cc" "${flags[@]}" -c jit/fiber_arm64.S -o "$o/jit/fiber_arm64.o"
    id=$(build_id "$o/jit/cw_interp.c" "$o/jit/cw_jit.c")
    echo "$id" >"$o/jit/unkernel.id" # build_cleverbox.sh: the app shares the cache
    "$cc" "${flags[@]}" -Wall -Wextra -Werror "-DCW_UNK_BUILD_ID=\"$id\"" -c jit/unkernel_host.c -o "$o/jit/unkernel_host.o"
    "$cc" "${flags[@]}" -Wall -Wextra -Werror -c jit/unkernel_smp.c -o "$o/jit/unkernel_smp.o"
    "$cc" "${flags[@]}" -Wall -Wextra -Werror -c jit/unkernel_net.c -o "$o/jit/unkernel_net.o"
    "$cc" "${flags[@]}" -Wall -Wextra -Werror -c jit/unkernel_kwemu_jit.c -o "$o/jit/unkernel_kwemu_jit.o"
    "$cc" "${flags[@]}" -Wall -Wextra -Werror -c desktop/wasmdroid_virgl.c -o "$o/jit/wasmdroid_virgl.o"
    objects=("$o/jit/unkernel_kwemu_jit.o" "$o/jit/cw_interp.o" "$o/jit/cw_jit.o" "$o/jit/jit_host.o"
             "$o/jit/jit_cache.o" "$o/jit/fiber_arm64.o" "$o/jit/unkernel_smp.o" "$o/jit/unkernel_net.o" "$o/jit/unkernel_host.o"
             "$o/jit/wasmdroid_virgl.o")
    "$cc" "${flags[@]}" "${objects[@]}" -framework IOSurface -framework CoreFoundation -o "$o/unkernel_host"
    ;;
  Linux/aarch64|Linux/arm64)
    JIT_OUT=$o bash tools/build_jit_bin.sh
    read -r -a cpu <<< "${CPU_FLAGS:--mcpu=native}"
    flags=(-std=c11 -O3 "${cpu[@]}" -D_GNU_SOURCE "-I$o/jit" -Ijit)
    "$cc" "${flags[@]}" -c jit/fiber_arm64.S -o "$o/jit/fiber_arm64.o"
    id=$(build_id "$o/jit/cw_interp.c" "$o/jit/cw_jit.c")
    "$cc" "${flags[@]}" -Wall -Wextra -Werror "-DCW_UNK_BUILD_ID=\"$id\"" -c jit/unkernel_host.c -o "$o/jit/unkernel_host.o"
    "$cc" "${flags[@]}" -Wall -Wextra -Werror -c jit/unkernel_smp.c -o "$o/jit/unkernel_smp.o"
    "$cc" "${flags[@]}" -Wall -Wextra -Werror -c jit/unkernel_net.c -o "$o/jit/unkernel_net.o"
    objects=("$o/jit/cw_interp.o" "$o/jit/cw_jit.o" "$o/jit/jit_host.o" "$o/jit/jit_cache.o"
             "$o/jit/fiber_arm64.o" "$o/jit/unkernel_smp.o" "$o/jit/unkernel_net.o" "$o/jit/unkernel_host.o")
    "$cc" "${flags[@]}" "${objects[@]}" -lm -pthread -Wl,-z,noexecstack -o "$o/unkernel_host"
    ;;
  Linux/x86_64)
    g=$o/jit_x86_64
    src=${X86_SRC:-src}
    mkdir -p "$g"
    export CLEVER_TV=strict
    emit() { # emit <name> <clvr entry>
      if [[ -n ${CLEVER_BIN:-} ]] && [[ ${JIT_REBUILD:-0} == 1 || ! -s $g/$1.c ||
            -n $(find "$src" -name '*.clvr' -newer "$g/$1.c" | head -1) ]]; then
        "$CLEVER_BIN" c "$2" --require-noabort -o "$g/$1.c"
        "$CLEVER_BIN" header "$2" -o "$g/$1.h"
      fi
      [[ -s $g/$1.c && -s $g/$1.h ]] || { echo "build_unkernel: $g/$1.c missing; set CLEVER_BIN" >&2; exit 2; }
    }
    emit cw_interp "$src/api.clvr"
    emit cw_jit_x86_64 "$src/jit_x86_64_api.clvr"
    read -r -a cpu <<< "${CPU_FLAGS:--march=native}"
    flags=(-std=c11 -O3 "${cpu[@]}" "-I$g" -Ijit) # each TU sets its own feature macros
    gen=(-Wno-unused-function -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable)
    for tu in cw_interp cw_jit_x86_64; do
      [[ -s $g/$tu.o && ! $g/$tu.c -nt $g/$tu.o ]] || "$cc" "${flags[@]}" "${gen[@]}" -c "$g/$tu.c" -o "$g/$tu.o"
    done
    id=$(build_id "$g/cw_interp.c" "$g/cw_jit_x86_64.c")
    for tu in jit_host_x86_64 jit_cache_x86_64 unkernel_smp unkernel_net unkernel_host; do
      "$cc" "${flags[@]}" "-DCW_UNK_BUILD_ID=\"$id\"" -Wall -Wextra -Werror -c "jit/$tu.c" -o "$g/$tu.o"
    done
    "$cc" "${flags[@]}" -c jit/fiber_x86_64.S -o "$g/fiber_x86_64.o"
    objects=("$g/cw_interp.o" "$g/cw_jit_x86_64.o" "$g/jit_host_x86_64.o" "$g/jit_cache_x86_64.o"
             "$g/fiber_x86_64.o" "$g/unkernel_smp.o" "$g/unkernel_net.o" "$g/unkernel_host.o")
    "$cc" "${flags[@]}" "${objects[@]}" -lm -pthread -Wl,-z,noexecstack -o "$o/unkernel_host"
    ;;
  *) echo "build_unkernel: unsupported host $host (need Darwin/arm64, Linux/aarch64 or Linux/x86_64)" >&2; exit 2 ;;
esac
echo "build_unkernel: ok ($host) -> $o/unkernel_host"
