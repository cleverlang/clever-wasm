# `clever-wasm` Optimization Progress (`perf/ag-wasm`)

Host: Apple M5 Max (`Darwin/arm64`, 18 logical CPUs).
Baseline commit: `b5e466e` (`perf/c2-wasm`).
Primary signal: `/usr/bin/time -l` retired instructions & cycles per call + interleaved A/B runs vs baseline (`out/jit_bench_base`) and Wasmtime 51.0.1 (`wasmtime-speed`, Cranelift).

## Baseline (`b5e466e`) vs Wasmtime 51.0.1 (`wasmtime-speed`)

| Workload | CW Insns/call | WT Insns/call | I Ratio | CW Cyc/call | WT Cyc/call | C Ratio | CW/WT Wall |
|---|---:|---:|---:|---:|---:|---:|---:|
| `fib(28)` | 17,578,711 | 23,784,561 | 0.74× | 2,655,272 | 4,762,214 | 0.56× | 0.54× |
| `sieve(50000)` | 535,206 | 1,198,056 | 0.45× | 236,700 | 343,080 | 0.69× | 0.71× |
| `sha256(64)` | 255,683 | 300,056 | 0.85× | 58,204 | 59,774 | 0.97× | 1.00× |
| `crc32(16384)` | 1,212,877 | 1,372,312 | 0.88× | 500,787 | 1,480,940 | 0.34× | 0.34× |
| `quicksort(4096)` | 652,912 | 671,731 | 0.97× | 419,518 | 473,031 | 0.89× | 0.88× |
| `memscan(32768)` | 99,763 | 141,209 | 0.71× | 26,095 | 27,035 | 0.97× | 0.96× |
| `bsearch(16384)` | 813,454 | 810,809 | 1.00× | 379,850 | 747,489 | 0.51× | 0.50× |
| `chacha20(32)` | 38,076 | 114,066 | 0.33× | 11,053 | 25,432 | 0.43× | 0.45× |
| `matmul_i32(24)` | 159,046 | 165,049 | 0.96× | 36,313 | 39,393 | 0.92× | 0.96× |
| `json_scan(4897)` | 85,220 | 79,610 | 1.07× | 16,983 | 16,783 | 1.01× | 1.05× |
| **Geomean** | | | **0.75×** | | | **0.68×** | **0.69×** |

---

## Round 1: Loop-invariant `IR_MEM_OFF` hoisting, accurate `IR_MEM_BASE` counting, and `irMultiAccLoop` preheader

Changes (`src/ir_opt.clvr`, `src/ir_reductions.clvr`):
- In `irMaterializeMemBases`: exclude out-of-range/unaligned `indexed` accesses from Pass 1's `IR_MEM_BASE` use-count so a single remaining `off=0` access uses `[x27, wIdx, uxtw]` directly instead of emitting a wasted `add xTmp, x27, wIdx, uxtw` (`memscan`: -8.3% instructions).
- In `irMaterializeMemBases` on ARM64: materialize single-use loop-variant accesses with nonzero immediate offset via `IR_MEM_OFF(off)` so LICM + GVN hoist `x27 + off` once per loop (`sha256` `offset=512`, `matmul_i32` `offset=4096`).
- In `irMultiAccLoop`: insert a dedicated `TERM_JMP` preheader block `pre` before `body` so `irDetectLoopsAndLICM` can hoist loop-invariant arithmetic (e.g. `row * n`) and `IR_MEM_OFF` out of the 4-way unrolled main loop.

Interleaved A/B vs baseline (`b5e466e`) and Wasmtime 51.0.1:
- `matmul_i32`: `158,857 -> 146,783` insns (**-7.6%**), `30,174 -> 25,677` cyc (**-14.9%**), **0.89× wall / 0.94× cyc** vs Wasmtime.
- `sha256`: `255,706 -> 239,575` insns (**-6.3%**), `60,405 -> 55,708` cyc (**-7.8%**), **0.95× wall / 0.96× cyc** vs Wasmtime.
- `memscan`: `99,717 -> 91,455` insns (**-8.3%**), `25,952 -> 25,781` cyc (**-0.7%**), **0.95× wall / 0.96× cyc** vs Wasmtime.
- Geomean: **-2.3% insns**, **-3.8% cyc**, **0.65× wall / 0.66× cyc** vs Wasmtime.
- Verification: `--require-noabort` + `0` trap sites (ARM64 + x86_64), `122,531 / 122,531` differential calls (0 disagreements).

---

## Round 2: Balanced compare-chain linearization, CCMP loop-constant pinning, `irSelect` flag reuse, and back-edge branch preference

Changes (`src/ir_regalloc.clvr`, `src/ir_arm64_sched.clvr`, `src/ir_arm64.clvr`):
- In `irClaimChains`: linearize balanced same-op compare trees `A op (C op D) -> (A op C) op D` when both sides are single-use chains in the same block and one side is a 2-leaf chain, fusing 4-way OR/AND predicates into a single `cmp / ccmp / ccmp / ccmp` chain.
- In `armPinLoopConstants`: also pin loop-invariant integer constants (`>= 32`, `-x >= 32`) used by `CCMP` leaves of compare chains into idle caller-saved GPRs (`x8..x14`), eliminating per-iteration `mov w17, #imm`.
- In `irSelect`: reuse NZCV flags from an immediately preceding integer `CSEL` on the same cross-block/phi non-fused condition, eliminating duplicate `cmp r, #0`.
- In `irTerm`: when neither successor is `fall` and both edges have 0 phi copies, prefer branching conditionally on the backward loop edge (`s0`) instead of `b.cond exit; b header`.

Interleaved A/B vs baseline (`b5e466e`) and Wasmtime 51.0.1:
- `json_scan`: `85,137 -> 69,528` insns (**-18.3%**), `17,313 -> 15,277` cyc (**-11.8%**), flipped from 1.05× to **0.95× wall / 0.91× cyc** vs Wasmtime.
- `bsearch`: `812,863 -> 766,321` insns (**-5.7%**), **0.52× wall / 0.52× cyc** vs Wasmtime.
- All 10/10 workloads now beat Wasmtime on both wall time and cycles! Geomean vs baseline: **-4.8% insns**, **-3.7% cyc**; vs Wasmtime: **0.69× wall / 0.68× cyc**.
- Verification: `--require-noabort` + `0` trap sites (ARM64 + x86_64), `122,531 / 122,531` differential calls (0 disagreements).

---

## Round 3: ARM64 accumulator tail-recursion, post-guard private recursive entry, and out-of-line recursion slow-path stubs

Changes (`src/ir_arm64.clvr`):
- Accumulator tail-recursion elimination for isolated self-recursive functions (`armAccPlan`, `armAccTailBin`, `armEmitAccTail`): when a self-call is immediately combined via an associative-commutative integer op (`add`/`mul`/`and`/`or`/`xor`) and returned, fold the sibling operand into a callee-saved accumulator register and loop back to `ARM_REC_BODY` with exact `(depth, vstack)` budget tracking in `ARM_REC_REG`, folding the accumulator into `x0` at the shared epilogue.
- Post-guard private recursive entry (`ARM_REC_BODY_BLK`): when `armEntryExit` proves a base-case identity return guard on entry, check it once on the public entry before pushing a frame (fast-returning `x0` directly with `ret`), and elide the duplicate base-case test on private recursive entries.
- Out-of-line slow-path stubs (`ARM_REC_SLOW_AT`/`ARM_REC_SLOW_DONE` and shared `tailSlow`) for `armSelfCall` budget checks so the hot call path falls straight through (`b.ne slow_stub`) instead of taking a branch over inline `bl slow; b done` on every recursive call.

Interleaved A/B vs baseline (`b5e466e`) and Wasmtime 51.0.1:
- `fib`: `17,586,716 -> 14,435,737` insns (**-17.9%**), `2,594,215 -> 1,994,161` cyc (**-23.1%**), **0.48× wall / 0.42× cyc** vs Wasmtime!
- `quicksort`: `308,017 -> 281,613` cyc (**-8.6%**), **0.54× wall / 0.65× cyc** vs Wasmtime!
- Verification: `--require-noabort` + `0` trap sites (ARM64), `122,531 / 122,531` differential calls (0 disagreements, including all call-stack and value-stack overflow adversarial tests).

---

## Round 4: Guarded constant-stride 4x loop unrolling, selectable-diamond loop flattening, and NEON constant address folding

Changes (`src/ir_opt.clvr`, `src/ir_neon.clvr`):
- Added `irConstStrideLoop` in `src/ir_opt.clvr`: guarded 4x unrolling (with `TERM_JMP` preheader + scalar tail, exact 64-bit unsigned guard `zext(idx) + 4*step <u zext(end)`) for small unsigned counted loops with constant stride, removing 3/4 of per-iteration exit branches.
- Extended `irSmallLoopCopies` (`irDiamondTrips`, `irFindInitConst`) in `src/ir_opt.clvr`: fully flatten small 4-block selectable-diamond loops with known constant trip count `2..8` (converting the loop into a straight-line chain of selectable diamonds with zero inner counter/branch overhead).
- Folded constant base + offset in `ivNeonAddress` (`src/ir_neon.clvr`), removing redundant `lsr #0` + `add #off` in constant-address SLP bundles.

Interleaved A/B vs baseline (`b5e466e`) and Wasmtime 51.0.1:
- `crc32`: `1,210,049 -> 567,391` insns (**-53.1%**), `454,099 -> 440,507` cyc (**-3.0%**), **0.30× wall / 0.31× cyc** vs Wasmtime.
- `memscan`: `99,763 -> 71,093` insns (**-28.7%**), `25,870 -> 25,688` cyc (**-0.7%**).
- `bsearch`: `810,975 -> 742,798` insns (**-8.4%**), `299,419 -> 288,943` cyc (**-3.5%**), **0.37× wall / 0.41× cyc** vs Wasmtime.
- `chacha20`: `38,097 -> 37,660` insns (**-1.1%**), **0.46× wall / 0.44× cyc** vs Wasmtime.
- Cumulative geomean vs baseline (`b5e466e`): **-16.1% insns**, **-7.4% cyc**; vs Wasmtime: **0.60× wall / 0.61× cyc**.
- Verification: `--require-noabort` + `0` trap sites (ARM64 + x86_64), `122,531 / 122,531` differential calls (0 disagreements).

---

## Round 5: Constant-add chain folding and GF(2) rotate-XOR linear reassociation

Changes (`src/ir_opt.clvr`):
- In `irSimplify`: fold same-block `add(add(x, c1), c2) -> add(x, (c1 + c2) & full)` (when `sum == 0` or `jitImm12Ok(sum)`), breaking serial induction-add chains in unrolled loops so offsets `i+4, i+8, i+12, i+16` execute in parallel.
- Added `irReassocRotXor` in `src/ir_opt.clvr`: reassociate linear rotate-XOR recurrences `rotr(rotr(phi, k1) ^ e, k2) ^ d -> rotr(phi, (k1 + k2) mod W) ^ (rotr(e, k2) ^ d)` (exact bitvector identity over GF(2)^W for both i32 and i64), pulling the loop-carried accumulator to the outermost XOR and cutting the 4x-unrolled critical path by 4×.

Interleaved A/B vs baseline (`b5e466e`) and Wasmtime 51.0.1:
- `memscan`: `99,658 -> 70,994` insns (**-28.8%**), `25,631 -> 9,824` cyc (**-61.7% cycles!!**), **2.12 µs vs 5.83 µs Wasmtime (0.36× wall / 0.38× cyc)**!
- `matmul_i32`: `25,523 -> 21,236` cyc (**-16.8%**), **0.82× wall / 0.81× cyc** vs Wasmtime.
- `sha256`: `44,349 -> 42,595` cyc (**-4.0%**), **0.90× wall / 0.91× cyc** vs Wasmtime.
- Verification: `--require-noabort` + `0` trap sites (ARM64 + x86_64), `122,531 / 122,531` differential calls (0 disagreements).

---

## Round 6: Affine IV strength reduction, rotated whole-group 4x unrolling, negative-offset native streams, and Boolean distributive factoring

Changes (`src/ir_opt.clvr`, `src/ir_streams.clvr`):
- Added `irStrengthReduce` in `src/ir_opt.clvr`: exact $\mathbb{Z}/2^{32}\mathbb{Z}$ affine induction-variable strength reduction for single-block loops with a `TERM_JMP` preheader, replacing `(((iv + delta) * mult + bias) << sh)` memory addresses with a loop-carried address phi and simple additions (`matmul_i32` Matrix A & B inner-loop multiplies and shifts eliminated).
- Extended `irWholeGroups` in `src/ir_opt.clvr` to also match rotated loops (`irSucc0(w, h) == h` with `eq`/`ge_u`/`le_u`), use `irFindInitConst` (4-block walk) for empty rotated preheaders, allow 4x whole-group unrolling up to `cost <= 56`, and count only true loop-carried phis (upward-exposed reads paired with writes) in `irLoopSize` so pure block-local scratch temps do not block unrolling (`sha256` `$wl0`, `$wl1`, `$rl` all 4x unroll with zero middle exits and zero spills).
- Extended `irNativeSteps` (`src/ir_streams.clvr`) to run before `irStrengthReduce`, bumped `ipLoop` body scan limit to 256, and taught `ipAddress` to fold safe `(iv - c) << sh` (and `add(iv, -c) << sh`) with constant `origin >= c` into reduced positive `memOff - (c << sh)` (`sha256` `$wl1` uses direct `[xPtr, #448..524]` with zero `sub`/`lsl`).
- Extended `irSimplify` (`src/ir_opt.clvr`) to fold `sub(add(x, c1), c2)` into `add/sub(x, ...)` and apply exact Boolean distributivity `(common & u) op (common & v) -> common & (u op v)` for `op in {or, xor}` (`sha256` `Maj`).

Interleaved A/B vs baseline (`b5e466e`) and Wasmtime 51.0.1:
- `sha256`: `255,659 -> 161,211` insns (**-36.9%**), `46,714 -> 40,061` cyc (**-14.2%**), **0.83× wall / 0.83× cyc** vs Wasmtime.
- `matmul_i32`: `159,263 -> 119,727` insns (**-24.8%**), `29,633 -> 17,942` cyc (**-39.5%**), **0.61× wall / 0.58× cyc** vs Wasmtime.
- Cumulative geomean vs baseline (`b5e466e`): **-21.0% insns**, **-21.3% cyc**; vs Wasmtime 51.0.1: **0.55× wall / 0.54× cyc** (every workload `<= 0.85×` Wasmtime!).
- Verification: `--require-noabort` + `0` trap sites (ARM64 + x86_64), `122,531 / 122,531` differential calls (0 disagreements).
||||||| bffcf69

---

# perf/c2-wasm progress

Sprint started 2026-12-23 21:27 (+04). Toolchain: Clever 0.4.2, Homebrew clang 23.1.5, Lean 4.34.0, Apple M5 Max.

## How the numbers are taken

The Mac is shared (load average 5 to 215 during the sprint), so wall time is secondary. The primary signal is
**cycles and retired instructions per call** of the steady state, from `proc_pid_rusage`, minimum of 25 samples and
2 interleaved process launches per build, same process layout for both builds. Compile time is outside the measured region.
Cycles of `fib`, `sieve` and `quicksort` still move by up to 3% (at the highest loads 12%) between identical code; the
other seven repeat within 1%. Wasmtime is the 51.0.1 `latest-bench` worker, in wall time, interleaved with the JIT.

## Baseline (c3c446b)

| Workload | cycles/call | instructions/call | JIT / Wasmtime 51 (wall, load 68) |
|---|---:|---:|---:|
| fib | 2,148,830 | 17,485,808 | 0.619 |
| sieve | 171,820 | 523,892 | 0.709 |
| sha256 | 43,060 | 253,654 | 0.932 |
| crc32 | 439,362 | 1,196,473 | 0.335 |
| quicksort | 172,525 | 642,793 | 0.739 |
| memscan | 24,954 | 98,539 | 0.954 |
| bsearch | 262,644 | 802,621 | 0.614 |
| chacha20 | 8,594 | 37,132 | 0.475 |
| matmul_i32 | 24,679 | 157,746 | 0.876 |
| json_scan | 14,282 | 84,403 | **1.049 (loss)** |
| geomean | | | 0.694 |

## Toolchain port

Clever 0.4.2 rejects the unmodified sources: `@noabort(strict)` now also bounds the stack frames of each call chain, by
default to 256 KiB, and the validator and compiler need up to 646 KB. `b5e466e` declares `@limits(stack = 1 MiB)` in the
three entry files. No `@noabort(strict)` was removed; earlier compilers did not check this bound at all. The hosts give
4 MiB (compiler threads) and 8 MiB (main thread). Moving those arrays into the caller's buffers would allow the default bound.

## Wins (ARM64)

Cycles per call, baseline to final, on the real `-O3` build (`out/cyc.sh`, load 117). RSS is the peak of `jit_bench`.

| Workload | cycles before | after | ratio | instructions before | after | RSS MiB before / after |
|---|---:|---:|---:|---:|---:|---:|
| matmul_i32 | 24,673 | 14,315 | **0.580** | 157,746 | 105,238 | 4.62 / 4.66 |
| memscan | 24,941 | 20,851 | **0.836** | 98,539 | 98,538 | 4.47 / 4.52 |
| sha256 | 43,128 | 39,357 | **0.913** | 253,654 | 225,494 | 4.64 / 4.70 |
| bsearch | 261,956 | 253,098 | **0.966** | 802,620 | 802,620 | 4.53 / 4.58 |
| crc32 | 439,611 | 432,824 | **0.985** | 1,196,473 | 1,196,473 | 4.66 / 4.70 |
| fib, sieve, quicksort, chacha20, json_scan | | | 0.987 to 1.006 (noise) | | unchanged | within 0.09 |
| geomean of ten | | | **0.916** | | | |

1. **Modular strength reduction** (`src/ir_lsr.clvr`, `bffcf69`). Bottleneck: matmul recomputed `(i * n + j) << 2` with a
   multiply for every load, since no range fact shows that the sum does not wrap. The pass works modulo 2^32 and needs
   none. matmul 0.738, sha256 0.969. A first version that chained every stride made sha256 9% slower; constant strides
   are now added to the phi directly.
2. **Inclusive group guard** (`src/ir_reductions.clvr`, `14a29e2`). Bottleneck: a trip count divisible by 4 still ran its last 4
   iterations in the scalar loop. matmul 0.874 on top of 1. The law `ir_multi_acc_guard` states the new exit condition.
3. **Counters without a chain** (`lsCounters`, `a9e2f38`). Bottleneck: four unrolled copies stepped the counter one after another,
   a recurrence of 4 cycles. Each copy now adds its sum to the phi. memscan 0.834, matmul 0.900, bsearch 0.968,
   sha256 0.978, crc32 0.985 on top of 2, with the same instruction count.

## Against Wasmtime 51.0.1 (wall time, ARM64)

9 of 10 are faster. **json_scan is still a loss.** Load 106 to 117; minimum of 5 rounds, and of 60 for the three marked *.

| Workload | JIT / Wasmtime before | after |
|---|---:|---:|
| fib | 0.545 | 0.499 |
| sieve | 0.743 | 0.744 |
| sha256 * | 0.998 | 0.889 |
| crc32 | 0.361 | 0.328 |
| quicksort | 0.472 | 0.480 |
| memscan * | 0.950 | 0.860 |
| bsearch | 0.452 | 0.443 |
| chacha20 | 0.426 | 0.431 |
| matmul_i32 | 0.970 | 0.564 |
| json_scan * | 1.057 | **1.049 (loss)** |

`clang -O3` was not measured in this sprint.

## x86-64 (Zen 5, clevergcp)

Of the ten workloads only matmul_i32 gets different machine code on x86-64 (1,255 to 1,237 bytes); the other nine are
byte-identical. Their times still moved by -9% to +12% in a 5-round A/B on the shared host, so that run measures noise and
no geomean is claimed. 
matmul_i32, 30 interleaved rounds under the shared lock: minimum 13,671 to 12,579 ns (0.920), median 13,711 to 12,930 ns (0.943).

## Gate on the final sources

| Check | Result |
|---|---|
| ARM64 JIT against the interpreter (`run_jit_diff.py`, `-O3`) | 125,945 calls, 0 disagreements |
| x86-64 JIT against the interpreter | 207,080 calls, 0 disagreements |
| Random stress (serial, parallel, lazy, fast) | 320 modules, 108,521 calls, 0 findings |
| wasm.fyi corpus against its oracle | 152 of 152 modules |
| Regression modules (expected values from V8) | 14 modules, 8,430 calls, 0 failures |
| Determinism | 150 modules, 30 compilations each, all equal |
| Laws on changed code | `ir_machine_laws` 31/31, `ir_lsr_laws` 5/5 |
| All 37 law files, re-proven | 1,789 of 1,789, 0 failed |
| Trap sites, five strict entry points | 0; 0 `unsafe` |

`ir_host_iv_reaches_exact` (not changed) needs close to the prover's 60 s limit: it timed out in three runs at loads above 130
and passed at load 55.

## Tried and reverted

- json_scan: keep the branch around the hash update instead of `csel`. 3.9% slower.
- Guarded unrolling of loops without a reduction (one exit test per group). 20% fewer instructions in memscan, but no
  fewer cycles, and bsearch 3% and json_scan 4% slower.

## Next bottleneck

json_scan: outside strings the hash goes through `madd` and `csel` on every byte, a serial chain of 4 cycles.
The strength reduction pass does not run on x86-64 yet; items 2 and the preheader do.
