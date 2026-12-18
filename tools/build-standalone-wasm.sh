#!/bin/bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
: "${CLEVER_BIN:?set CLEVER_BIN to the pinned CleverLang 0.3.0 compiler}"
: "${WASI_SDK_ROOT:?set WASI_SDK_ROOT to wasi-sdk 24.0}"
cd "$ROOT"
compiler_version=$("$CLEVER_BIN" --version)
[[ "$compiler_version" == clever\ 0.3.0\ * ]] || { echo "expected Clever 0.3.0, got: $compiler_version" >&2; exit 2; }
clang_version=$("$WASI_SDK_ROOT/bin/clang" --version)
[[ "$clang_version" == *"clang version 18.1.2-wasi-sdk"* ]] || { echo "expected wasi-sdk Clang 18.1.2, got: ${clang_version%%$'\n'*}" >&2; exit 2; }
mkdir -p dist
CLEVER_CC="$ROOT/tools/clang-wasm-sdk-compat.sh" "$CLEVER_BIN" wasm src/api.clvr -o dist/clever_wasm.wasm
chmod 644 dist/clever_wasm.wasm
node tests/wasm/standalone-host.mjs dist/clever_wasm.wasm
sha256sum dist/clever_wasm.wasm
