#!/usr/bin/env bash
# Prove every law file of cleverWASM and check that no law is vacuous.
#
#   tools/verify_all_proofs.sh                 all law files (src/*laws.clvr)
#   tools/verify_all_proofs.sh src/formal_fortress_laws.clvr ...   only the named files
#
# For each file: `clever prove` (bv laws: CaDiCaL refutation + LRAT re-checked by the Clever
# kernel; lean laws: Lean 4) writes out/proofs/<file>.proofs.json, then `clever laws --vacuity`
# checks that every guard can be false. Set PROVE_CACHE to reuse certificates between runs
# (default: no cache, everything is re-proven).
#
# A bv law that the SAT solver cannot refute within 60 s fails, so run this on an otherwise idle
# machine. The last line separates bv laws from laws proven by Lean.
#
# Exit status: 0 iff every law of every file is proven, none failed, none vacuous.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

: "${CLEVER_BIN:=/Users/betterclever/projects/clever/worktrees/cleverlang-031-flow-switch/.lake/build/bin/clever}"
export PATH="$HOME/.elan/bin:$PATH"

OUT="$ROOT/out/proofs"
mkdir -p "$OUT"

if [[ $# -gt 0 ]]; then
  files=("$@")
else
  files=(src/*laws.clvr)
fi

cache_args=()
if [[ -n "${PROVE_CACHE:-}" ]]; then mkdir -p "$PROVE_CACHE"; cache_args=(--cache "$PROVE_CACHE"); fi

echo "clever: $("$CLEVER_BIN" --version 2>&1 | head -1)"
status=0
total_declared=0
total_proven=0
total_bv=0
total_failed=0
total_vacuous=0
total_never_true=0
for f in "${files[@]}"; do
  base="$(basename "$f" .clvr)"
  declared=$(grep -c '^law ' "$f")
  json="$OUT/$base.proofs.json"
  t0=$(date +%s)
  set +e
  "$CLEVER_BIN" prove "$f" -o "$json" ${cache_args[@]+"${cache_args[@]}"} >"$OUT/$base.prove.log" 2>&1
  prc=$?
  "$CLEVER_BIN" laws "$f" --vacuity >"$OUT/$base.vacuity.log" 2>&1
  vrc=$?
  set -e
  t1=$(date +%s)
  read -r proven failed bv lean < <(python3 - "$json" <<'PY'
import json, sys
try:
    laws = json.load(open(sys.argv[1]))["laws"]
except Exception:
    print(0, -1, 0, 0); sys.exit()
laws = [l for l in laws if l.get("kind") == "law"]
proven = [l for l in laws if l["status"].startswith("proven")]
bv = sum(1 for l in proven if l.get("message") == "bv")
print(len(proven), len(laws) - len(proven), bv, len(proven) - bv)
PY
)
  vacuous=$(grep -c 'VACUOUS' "$OUT/$base.vacuity.log" || true)
  never_true=$(grep -c 'never true' "$OUT/$base.vacuity.log" || true)
  printf '%-32s %3d/%-3d proven (bv %d, other %d), %d failed, %d vacuous, %d guard-never-true  [prove rc=%d, vacuity rc=%d, %ds]\n' \
    "$f" "$proven" "$declared" "$bv" "$lean" "$failed" "$vacuous" "$never_true" "$prc" "$vrc" "$((t1 - t0))"
  total_declared=$((total_declared + declared))
  total_proven=$((total_proven + proven))
  total_bv=$((total_bv + bv))
  total_failed=$((total_failed + declared - proven))
  total_vacuous=$((total_vacuous + vacuous))
  total_never_true=$((total_never_true + never_true))
  if [[ $prc -ne 0 || $vrc -ne 0 || $proven -ne $declared || $failed -ne 0 || $vacuous -ne 0 || $never_true -ne 0 ]]; then
    status=1
  fi
done
echo "TOTAL: $total_proven/$total_declared laws proven in ${#files[@]} files (bv $total_bv, other $((total_proven - total_bv))), $total_failed failed, $total_vacuous vacuous, $total_never_true guard-never-true"
exit $status
