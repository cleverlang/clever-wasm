#!/usr/bin/env bash
# Fast mutation-testing verifier executed inside each isolated mutant copy by `clever-mutate`.
set -euo pipefail
CLEVER="${CLEVER:-$(command -v clever || echo "$HOME/cleverlang/.lake/build/bin/clever")}"
"$CLEVER" c src/api.clvr --freestanding --require-noabort -o dist/clever_wasm.c
"$CLEVER" header src/api.clvr -o dist/clever_wasm.h
clang -std=c11 -O1 tests/conformance/cw_cli.c dist/clever_wasm.c -o out_mut_cli
python3 tests/conformance/run_conformance.py --cli ./out_mut_cli
