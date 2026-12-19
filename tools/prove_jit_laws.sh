#!/usr/bin/env bash
# Prove the ARM64 JIT laws (src/jit_laws.clvr), the interpreter laws (src/laws.clvr), every Wasm 3.0
# law file (src/wasm3*_laws.clvr), the native exception laws (src/jit_eh*_laws.clvr) and the native Wasm
# 3.0 laws (src/jit_w3*_laws.clvr: calls and tables, memories and atomics) and the region laws (src/ir_region_laws.clvr), and check
# that none is vacuous.
#
#   tools/prove_jit_laws.sh            prove every file (certificates cached in $PROVE_CACHE,
#                                      default out/prove-cache; tools/build_jit.sh starts empty)
#   tools/prove_jit_laws.sh --jit-only only src/jit_laws.clvr
#
# Every `proof by bv` law is bit-blasted, refuted by CaDiCaL and its LRAT certificate re-checked
# by the Clever kernel; every `proof by lean:` law is checked by Lean 4 (with the proof audit when
# CLEVER_PROOF_AUDIT is set). `clever laws --vacuity` evaluates each guard on the edge grid and on
# random inputs AND asks the solver for an input making the guard false; a law is vacuous if
# either half finds its guard can never be false.
#
# Exit status: 0 iff every law of each file is proven, none failed, none is vacuous.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

: "${CLEVER_BIN:=/Users/betterclever/projects/clever/worktrees/evm-fastest/out/ecrecover-world-record/compiler/clever-05ebaffe}"
: "${CLEVER_TV:=strict}"
: "${CLEVER_PROOF_AUDIT:=/Users/betterclever/projects/clever/cleverlang/tools/proof_audit.lean}"
export CLEVER_BIN CLEVER_TV CLEVER_PROOF_AUDIT
export PATH="$HOME/.elan/bin:$PATH"

OUT="$ROOT/out/proofs"
CACHE="${PROVE_CACHE:-$ROOT/out/prove-cache}"
mkdir -p "$OUT" "$CACHE"

files=(src/jit_laws.clvr src/laws.clvr src/wasm3*_laws.clvr src/jit_eh*_laws.clvr src/jit_w3*_laws.clvr src/ir_region_laws.clvr)
if [[ "${1:-}" == "--jit-only" ]]; then files=(src/jit_laws.clvr); fi

status=0
summary=""
for f in "${files[@]}"; do
  base="$(basename "$f" .clvr)"
  declared=$(grep -c '^law ' "$f")
  plog="$OUT/$base.prove.log"
  vlog="$OUT/$base.vacuity.log"
  t0=$(date +%s)
  set +e
  "$CLEVER_BIN" prove "$f" -o "$OUT/$base.proofs.json" --cache "$CACHE" >"$plog" 2>&1
  prc=$?
  "$CLEVER_BIN" laws "$f" --vacuity >"$vlog" 2>&1
  vrc=$?
  set -e
  t1=$(date +%s)
  proven=$(grep -c '^proven' "$plog" || true)
  proven_bv=$(grep -c '^proven (clever kernel)  .*; bv\]' "$plog" || true)
  proven_lean=$(grep -c '^proven  *[a-z_0-9]*  \[sha256' "$plog" || true)
  proven_mixed=$(grep -c '^proven (clever kernel + lean)' "$plog" || true)
  failed=$(grep -c '^FAILED' "$plog" || true)
  unproven=$(grep -c '^unproven' "$plog" || true)
  vacuous=$(grep -c 'VACUOUS' "$vlog" || true)
  never_true=$(grep -c 'never true' "$vlog" || true)
  line="$f: $proven/$declared proven (bv $proven_bv, lean $proven_lean, bv+lean $proven_mixed), $failed failed, $unproven unproven, $vacuous vacuous, $never_true guard-never-true (prove rc=$prc, vacuity rc=$vrc, $((t1 - t0)) s)"
  echo "$line"
  summary+="$line"$'\n'
  if [[ $prc -ne 0 || $vrc -ne 0 || $proven -ne $declared || $failed -ne 0 || $unproven -ne 0 || $vacuous -ne 0 || $never_true -ne 0 ]]; then
    status=1
    grep '^FAILED\|^unproven' "$plog" | cut -c1-300 || true
    grep 'VACUOUS\|never true' "$vlog" | cut -c1-300 || true
  fi
done

printf '%s' "$summary" >"$OUT/summary.txt"
if [[ $status -eq 0 ]]; then
  echo "prove_jit_laws: ok"
else
  echo "prove_jit_laws: FAILED"
fi
exit $status
