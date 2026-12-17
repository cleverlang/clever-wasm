# Unified tier 2, phase 4 batch B: receipts

Base: `8d63c14` (batch A). Compiler: CleverLang 0.3.2 (`cleverlang-032-switch`), `--require-noabort`.

## Correctness

| Check | Result |
|---|---|
| ARM64 JIT vs verified interpreter, seeds 21 / 7 / 1234, 2,400 fuzz modules each | 280,083 / 280,083 calls agree (`arm64-jit-diff-seed*.log`) |
| x86_64 JIT vs interpreter on Zen 5, seeds 21 / 7 / 1234, 2,400 fuzz modules each | 312,861 / 312,861 calls agree (`x86_64-zen5-build-diff-seed21.log` + seeds 7, 1234) |
| New adversarial groups (both CPUs) | dispatch_data, simd_crypto, unswitch, multi_acc, host_iv, host_iv_bounded, dominating_access, flag_reuse |
| `src/ir_machine_laws.clvr` | 31 / 31 proven (bv 25, Lean 6), 0 failed, 0 vacuous, 0 guard-never-true |
| All 23 law files (`verify_all_proofs.log`) | 1,380 / 1,380 proven: the full run proved 1,379 and found that `af_summary_above_patch_area` (batch A grew the type area to 2,560 words) no longer held as written; restated against `JW_TYPES_END` / `JW_COLD`, its file proves 379 / 379 (`verify_fortress_1000_after_fix.log`). 0 vacuous |
| Trap sites, unsafe, heap, FMA (`safety.log`) | 0 / 0 / 0 / 0 in both JITs. The gate's only failures (source attribution of `ir_avx`, `ir_neon`, `jit_stack`, `jit_wide_arith`, ...) are identical at `8d63c14` |
| `unkernel.wasm` cold boot, 1 and 2 vCPUs | exit 0, 15,849 / 15,849 functions native, ARM64 JIT 2.14-2.19 s, engine ready 2.25-2.33 s (batch A: 2.09-2.12 s / 2.20-2.24 s) |

## Performance (steady state, ratio to batch A, lower is better)

Paired, alternating-order launches of the adapter protocol over all 152 workloads of each suite.

| Machine | Public | Balanced | Compile |
|---|---|---|---|
| Apple M5 Max (6 rounds, load 3.4-4.0) | 1.0026 | 0.9979 | +2.3% / +1.5% |
| AMD Zen 5 (6 rounds, pinned cores, idle) | 0.9979 | 0.9992 | +1.1% / +0.6% |

Both geomeans are within the run-to-run noise of these suites: several workloads are bimodal
per process (`zig-csv-columnar` alternates between ~430 and ~555 us in both builds). Consistent
per-workload effects: `aho-corasick-scanner` -11 to -18% on M5 (the batch A regression),
`wasm-to-host` -11% and `zig-uri-parse` -7 to -9% on Zen 5.

`bench_latest` (10 kernels, min of 15 alternating launches, M5): batch B / batch A = 0.982.
Against other engines on M5 (152 + 152 workloads, 3 paired rounds): V8 is 1.91x / 1.98x and
JavaScriptCore 1.46x / 1.51x the steady-state time of clever-wasm (Public / Balanced).

`irScheduleMemory` is ARM64 only: on Zen 5 it moved `tinyexpr-formula-eval` +19% and
`regex-lite-log-extract` +11% with no geomean gain.
