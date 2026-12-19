#!/usr/bin/env bash
# Build the emulator benchmarks as TinyARM is built: wasm32-wasi, -O3, baseline + simd128.
#
#   tests/bench/emulators/build.sh OUT_DIR SOURCES_DIR     (zig, llvm-objcopy; git for missing sources)
#
# SOURCES_DIR holds (or receives) checkouts of cnlohr/mini-rv32ima, fernandotcl/TinyEMU and
# superzazu/z80. Each module prints one line that depends on every instruction the guest ran.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); mkdir -p "$1" "$2"; out=$(cd "$1" && pwd); src=$(cd "$2" && pwd)
objcopy=${OBJCOPY:-/opt/homebrew/opt/llvm/bin/llvm-objcopy}
for r in cnlohr/mini-rv32ima fernandotcl/TinyEMU superzazu/z80; do
  [[ -d $src/${r##*/}-src ]] || git clone -q --depth 1 "https://github.com/$r" "$src/${r##*/}-src"
done
guest() { # name, target, cpu
  zig cc -target "$2-freestanding-none" -mcpu="$3" -mcmodel=medany -O2 -DROUNDS="${ROUNDS:-60}" -ffreestanding -nostdlib -fno-pic \
    -fno-builtin -ffunction-sections -Wl,-T,"$here/guest.ld" -w "$here/guest.c" -o "$out/$1.elf"
  "$objcopy" -O binary "$out/$1.elf" "$out/$1.bin"
  bytes "$1" "$out/$1.bin"
}
bytes() { python3 -I - "$1" "$2" "$out/$1.h" <<'PY'
import sys
name, src, dst = sys.argv[1:]
data = open(src, "rb").read()
open(dst, "w").write(f"static const unsigned char {name}[{len(data)}] = {{{','.join(map(str, data))}}};\n")
PY
}
wasm() { # name, sources and flags
  local name=$1; shift
  zig cc -target wasm32-wasi -mcpu=baseline+simd128 "${OPT:--O3}" -DNDEBUG -w -Wl,--strip-all "-I$out" "$@" -o "$out/$name.wasm"
}
bytes zexdoc "$src/z80-src/roms/zexdoc.cim"
p=()
guest guest32 riscv32 generic_rv32+m & q=$!; guest guest64 riscv64 generic_rv64+m+a+c; wait $q
wasm rv32_giant "$here/rv32_giant.c" &
wasm rv32ima "-I$src/mini-rv32ima-src/mini-rv32ima" "$here/rv32ima_driver.c" &
wasm z80 "-I$src/z80-src" "$here/z80_driver.c" "$src/z80-src/z80.c" &
T=$src/TinyEMU-src
D=("-I$T" -D_GNU_SOURCE '-DCONFIG_VERSION="x"' -DCONFIG_RISCV_MAX_XLEN=64)
for x in 32 64; do
  zig cc -target wasm32-wasi -mcpu=baseline+simd128 "${OPT:--O3}" -DNDEBUG -w "${D[@]}" "-DMAX_XLEN=$x" -c "$T/riscv_cpu.c" -o "$out/riscv_cpu$x.o" & p+=($!)
done
for q in "${p[@]}"; do wait "$q"; done
wasm tinyemu "${D[@]}" "$here/tinyemu_driver.c" "$out/riscv_cpu32.o" "$out/riscv_cpu64.o" "$T/iomem.c" "$T/cutils.c" "$T/softfp.c" &
wait
ls -l "$out"/*.wasm
