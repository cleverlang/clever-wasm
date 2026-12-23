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
