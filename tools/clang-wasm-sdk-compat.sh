#!/bin/bash
# Compatibility shim for Clever 0.3.0's --no-wasm-opt flag when using wasi-sdk 24.0.
args=()
for arg in "$@"; do
  [[ "$arg" == "--no-wasm-opt" ]] && continue
  args+=("$arg")
done
exec "${WASI_SDK_ROOT:?set WASI_SDK_ROOT}/bin/clang" "${args[@]}"
