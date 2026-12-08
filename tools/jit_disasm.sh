#!/usr/bin/env bash
# Disassemble the ARM64 JIT image of one module: tools/jit_disasm.sh <file.wasm> <export> [args...]
set -euo pipefail
cd "$(dirname "$0")/.."
LLVM_MC=${LLVM_MC:-/opt/homebrew/opt/llvm/bin/llvm-mc}
bin=$(mktemp -t cwjit)
out/jit_bench --no-interp --dump "$bin" "$1" "$2" 1 "${@:3}" | grep -v '^jit_ns'
python3 - "$bin" "$LLVM_MC" <<'PY'
import struct, subprocess, sys
data = open(sys.argv[1], 'rb').read()
words = struct.unpack('<%dI' % (len(data) // 4), data)
src = '\n'.join('0x%02x 0x%02x 0x%02x 0x%02x' % (w & 255, (w >> 8) & 255, (w >> 16) & 255, w >> 24) for w in words)
r = subprocess.run([sys.argv[2], '--disassemble', '-triple=aarch64', '-mattr=+v8.5a'], input=src, capture_output=True, text=True)
lines = [l for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith('.')]
for i, l in enumerate(lines):
    print('%5d  %s' % (i, l.strip()))
PY
rm -f "$bin"
