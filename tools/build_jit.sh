#!/usr/bin/env bash
# ARM64 JIT verification & benchmark gate. Writes out/jit-receipts.md.
#
#   tools/build_jit.sh               the full gate
#   tools/build_jit.sh --no-bench    skip the benchmarks (the receipts say so)
#   tools/build_jit.sh --fuzz N      random programs in the differential suite (default 1000)
#   tools/build_jit.sh --stress N    modules in the high-pressure stress suite (default 400)
#   tools/build_jit.sh --jobs N      processes of the stress suite (default: half the cores)
#
# Hard checks (exit 1 on any failure):
#   1. both CleverLang translation units compile with --require-noabort, and out/jit_test and
#      out/jit_bench are linked from exactly that C (byte-compared)
#   2. 0 trap sites (`clever checks`, and per source file through `clever trust`), 0 `unsafe` and
#      0 heap constructs in the runtime core, every export @noabort(strict), no trap / abort / exit /
#      allocator / fused multiply-add call in the generated C, for the ARM64 and x86_64 JITs, the
#      interpreter, the Component Model and the WebGPU core (tools/jit_gate.py safety)
#   3. 100% of src/jit_laws.clvr, src/laws.clvr and src/wasm3_mem64_laws.clvr proven from an empty certificate cache (every
#      SAT refutation, LRAT check and Lean proof redone), none failed, none vacuous
#   4. 0 disagreements between the JIT and the verified interpreter: the 64 conformance cases,
#      the adversarial trap cases, the operator matrix and the fuzz suite; then the high-pressure
#      stress suite (tests/conformance/run_jit_stress.py) in serial, parallel, lazy and adapter-path
#      modes; then repeated compilations with 1, 4 and 8 threads, which must all give the same code
#      (tests/conformance/run_jit_determinism.py); then the recorded regressions
#      (tests/conformance/run_regressions.py) through the wasm.fyi adapter
#   5. the 7 benchmark workloads return identical results in the JIT, the interpreter, AOT-C,
#      wasmtime and wasmi (timings are reported, never asserted: the machine may be loaded)
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
[[ $(uname -s)/$(uname -m) == Darwin/arm64 ]] || { echo "build_jit: Apple Silicon macOS is required" >&2; exit 2; }
# Use the installed 0.4 toolchain unless the caller selects a local build.
: "${CLEVER_BIN:=clever}"
CLEVER_BIN="$(command -v "$CLEVER_BIN" || printf '%s' "$CLEVER_BIN")"
: "${CLEVER_PROOF_AUDIT:=$(dirname "$CLEVER_BIN")/../../../tools/proof_audit.lean}"
export CLEVER_BIN CLEVER_PROOF_AUDIT CLEVER_TV=strict PATH="$HOME/.elan/bin:$PATH"
[[ -x $CLEVER_BIN ]] || { echo "build_jit: CLEVER_BIN=$CLEVER_BIN is not executable" >&2; exit 2; }

bench=1
fuzz=1000
stress=400
seed=21
jobs=()
while [[ $# -gt 0 ]]; do
  case $1 in
    --no-bench) bench=0 ;;
    --fuzz) fuzz=$2; shift ;;
    --stress) stress=$2; shift ;;
    --seed) seed=$2; shift ;;
    --jobs) jobs=(--jobs "$2"); shift ;;
    *) echo "usage: $0 [--no-bench] [--fuzz N] [--stress N] [--seed S] [--jobs N]" >&2; exit 2 ;;
  esac
  shift
done

G=out/gate
rm -rf "$G"
mkdir -p "$G"
t0=$(date +%s)
fail() { echo "build_jit: FAILED at $1 (see $2)" >&2; exit 1; }

echo "== 1/6 --require-noabort builds"
"$CLEVER_BIN" c src/jit_api.clvr --require-noabort -o "$G/cw_jit.c" >"$G/noabort.log" 2>&1 || fail "noabort (JIT TU)" "$G/noabort.log"
"$CLEVER_BIN" c src/api.clvr --require-noabort -o "$G/cw_interp.c" >>"$G/noabort.log" 2>&1 || fail "noabort (interpreter TU)" "$G/noabort.log"
JIT_REBUILD=1 tools/build_jit_bin.sh >"$G/build.log" 2>&1 || fail "build" "$G/build.log"
cmp -s "$G/cw_jit.c" out/jit/cw_jit.c || fail "linked JIT C differs from the --require-noabort output" "$G/build.log"
cmp -s "$G/cw_interp.c" out/jit/cw_interp.c || fail "linked interpreter C differs from the --require-noabort output" "$G/build.log"
echo "   src/jit_api.clvr and src/api.clvr: --require-noabort ok; out/jit_test, out/jit_bench linked from that C"

echo "== 2/6 trap sites, unsafe, heap, noabort exports"
python3 tools/jit_gate.py safety | tee "$G/safety.log" || fail "safety" "$G/safety.log"
[[ ${PIPESTATUS[0]} -eq 0 ]] || fail "safety" "$G/safety.log"

echo "== 3/6 proofs (src/jit_laws.clvr, src/laws.clvr, src/wasm3*_laws.clvr, src/jit_eh*_laws.clvr, src/jit_w3*_laws.clvr)"
PROVE_CACHE="$G/prove-cache" tools/prove_jit_laws.sh | tee "$G/proofs.log"
[[ ${PIPESTATUS[0]} -eq 0 ]] || fail "proofs" "$G/proofs.log"
if grep -l 'sorryAx' out/proofs/*.prove.log >/dev/null 2>&1; then fail "a Lean proof depends on sorryAx" "out/proofs"; fi

echo "== 4/6 differential conformance (fuzz $fuzz, seed $seed)"
# One compiler thread, as in the wasm.fyi adapter; the stress suite below also runs the parallel compiler.
CW_JIT_THREADS=1 python3 tests/conformance/run_jit_diff.py --fuzz "$fuzz" --seed "$seed" --json "$G/jit-diff.json" | tee "$G/jit-diff.log"
[[ ${PIPESTATUS[0]} -eq 0 ]] || fail "differential" "$G/jit-diff.log"
python3 - "$G/jit-diff.json" <<'PY' || fail "differential coverage" "$G/jit-diff.json"
import json, sys
d = json.load(open(sys.argv[1]))
s = d["suites"]
ok = (d["total"] == d["agree"] and s["conformance"]["calls"] == 64 and s["conformance"]["agree"] == 64
      and s["adversarial"]["calls"] > 0 and s["adversarial"]["agree"] == s["adversarial"]["calls"])
print(f"   conformance {s['conformance']['agree']}/{s['conformance']['calls']}, adversarial "
      f"{s['adversarial']['agree']}/{s['adversarial']['calls']}, all {d['agree']}/{d['total']}")
sys.exit(0 if ok else 1)
PY
if [[ $stress -gt 0 ]]; then
  python3 tests/conformance/run_jit_stress.py --count "$stress" --seed "gate-$seed" ${jobs[@]+"${jobs[@]}"} --json "$G/jit-stress.json" \
    --keep "$G/stress-findings" >"$G/jit-stress.log" 2>&1 || fail "stress suite" "$G/jit-stress.log"
  tail -1 "$G/jit-stress.log" | sed 's/^/   /'
fi

python3 tests/conformance/run_jit_determinism.py --reps 3 >"$G/determinism.log" 2>&1 || fail "determinism" "$G/determinism.log"
sed 's/^/   /' "$G/determinism.log"

adapters/wasm-fyi/build.sh >"$G/adapter.log" 2>&1 || fail "wasm.fyi adapter build" "$G/adapter.log"
python3 tests/conformance/run_regressions.py >"$G/regressions.log" 2>&1 || fail "regressions" "$G/regressions.log"
tail -1 "$G/regressions.log" | sed 's/^/   /'

echo "== 5/6 benchmarks"
if [[ $bench -eq 1 ]]; then
  python3 bench/bench_jit.py --json out/bench/jit_bench.json | tee "$G/bench.log"
  [[ ${PIPESTATUS[0]} -eq 0 ]] || fail "benchmarks" "$G/bench.log"
  touch "$G/bench.ok"
else
  echo "   skipped (--no-bench)"
fi

echo "== 6/6 receipts"
t1=$(date +%s)
python3 - "$G/meta.json" "$fuzz" "$seed" "$((t1 - t0))" <<'PY'
import json, os, subprocess, sys, time
def sh(*c):
    r = subprocess.run(list(c), capture_output=True, text=True)
    return (r.stdout or r.stderr).strip()
cb = os.environ["CLEVER_BIN"]
p = int(sh("sysctl", "-n", "hw.perflevel0.logicalcpu") or 0)
e = int(sh("sysctl", "-n", "hw.perflevel1.logicalcpu") or 0)
json.dump({
    "date": time.strftime("%Y-%m-%d %H:%M:%S %Z"),
    "commit": sh("git", "rev-parse", "--short=12", "HEAD"),
    "dirty": bool(sh("git", "status", "--porcelain", "--untracked-files=no")),
    "branch": sh("git", "rev-parse", "--abbrev-ref", "HEAD"),
    "cpu": sh("sysctl", "-n", "machdep.cpu.brand_string"),
    "cores": f"{p} performance + {e} efficiency cores",
    "os": f"macOS {sh('sw_vers', '-productVersion')} ({sh('uname', '-r')})",
    "clever_bin": cb,
    "clever_sha256": sh("shasum", "-a", "256", cb).split()[0],
    "cc": sh("clang", "--version").splitlines()[0],
    "lean": (sh("lean", "--version").splitlines() or ["?"])[0],
    "fuzz": int(sys.argv[2]), "seed": int(sys.argv[3]), "gate_seconds": int(sys.argv[4]),
}, open(sys.argv[1], "w"), indent=1)
PY
python3 tools/jit_gate.py receipts
echo "build_jit: ok ($((t1 - t0)) s)"
