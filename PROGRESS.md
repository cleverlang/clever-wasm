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
