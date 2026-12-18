#!/usr/bin/env bash
# Assemble a self-contained copy of this adapter: ready to drop into wasm.fyi as adapters/clever-wasm/.
#
#   CLEVER_BIN=/path/to/clever adapters/wasm-fyi/vendor.sh <out-dir>
#
# vendor/gen holds the C that CleverLang emits for both CPUs (always regenerated here, every entry
# point with --require-noabort), vendor/jit the host runtime. Building needs only a C compiler.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=$(cd "$here/../.." && pwd)
out=${1:?usage: vendor.sh <out-dir>}
: "${CLEVER_BIN:?set CLEVER_BIN to a CleverLang 0.3.2 compiler}"
[[ ! -e $out/vendor ]] || { echo "vendor.sh: $out/vendor exists" >&2; exit 2; }
mkdir -p "$out/vendor/gen" "$out/vendor/jit"
out=$(cd "$out" && pwd)
cd "$root"
for u in cw_interp:api cw_jit:jit_api cw_jit_x86_64:jit_x86_64_api; do
  CLEVER_TV=strict "$CLEVER_BIN" c "src/${u#*:}.clvr" --require-noabort -o "$out/vendor/gen/${u%%:*}.c"
  "$CLEVER_BIN" header "src/${u#*:}.clvr" -o "$out/vendor/gen/${u%%:*}.h"
done
cp jit/{arm64_jit,x86_64_jit,jit_host_fast_call,jit_host_imports,jit_host_types,jit_w3_gc_host,wasi_p1}.h jit/{jit_host,jit_cache,jit_host_x86_64,jit_cache_x86_64,wasi_p1}.c "$out/vendor/jit/"
cp LICENSE "$out/vendor/LICENSE"
git rev-parse HEAD > "$out/vendor/COMMIT"
cp "$here"/{adapter.c,adapter.json,build.sh,README.md} "$out/"
echo "vendor.sh: wrote $out ($(git rev-parse --short HEAD)$([[ -z $(git status --porcelain -- src jit adapters) ]] || echo ', uncommitted changes'))" >&2
