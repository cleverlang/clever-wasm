# Tier A Track T1: bulk fill and copy loops, inline memory.copy / memory.fill

Branch `wt-t1-copy-bulk`, on `70537e6`. Measured 2026-12-17 on M5 Max and Zen 5.

Steady geomean moved by −4.6% (public) and −3.6% (balanced `ocorp`) on M5 Max, and by −3.9% and −3.7% on Zen 5. The gain sits in the workloads whose code changed (−5.2% to −5.9%); workloads with identical code moved −0.7% to +0.1%. brotli-web-roundtrip runs 3.6 to 4.4 times as fast as before, snap-snappy, lz4-flex and flate2-decompress 1.6 to 2.3 times. Compile time rose by 0.5–1.3%.

The new pass is `src/ir_memcopy.clvr`, its laws are `src/ir_memcopy_laws.clvr`. Other files only got hook calls.

## Where the time went

The gap to `wasm2c-clang` on brotli and lz4-flex was assumed to come from `memory.copy` helper calls or LZ match copies. Profiles of the JIT code (SIGPROF PC samples on M5) show something else: **memset and memmove written as byte loops**.

- Only one of the 150 public workload modules contains `memory.copy` or `memory.fill`. Rust modules built for `target-cpu=mvp` have them lowered by Binaryen to byte loops: memset as a descending `i32.store8` loop, memmove as a byte loop whose step (+1 or −1) is chosen at run time. 38 of the 150 modules carry these two functions.
- Byte-fill loops took 80% of the samples in brotli-web-roundtrip, 59% in flate2-decompress, 46% in base64-jwt, 41% in snappy and 29% in lz4-flex. lz4-hc spent 49% in word fills (a libc memset body: four `i32.store` per iteration).
- Clang recognises such loops as memset/memmove. The existing vector pass did not: it takes ascending single-store loops, and these loops descend, store several times per iteration, or have a run-time direction.

## What was built

**Loop prefix.** A single-block loop qualifies if it is a fill (one invariant value, stores that tile the stride exactly, step ±S) or a byte copy (both addresses move by +1, −1 or by the same run-time step). The preheader computes M, a number of iterations that all continue the loop. The prefix performs R ≤ M iterations at once, advances every induction slot by R steps, and the original loop runs the rest. The scalar loop therefore still decides every exit and raises every trap, after the same writes. If any byte of the prefix would lie outside memory, R is 0.

| Distance d = dst − src | Ascending | Descending |
|---|---|---|
| disjoint, \|d\| ≥ 64, or the copy runs away from the overlap | 64-byte blocks, then one piece per bit of the length | same, from the high end |
| 16 ≤ \|d\| < 64 | 16-byte chunks | 16-byte chunks |
| 1 ≤ \|d\| ≤ 15 | 16-byte pattern `src[k mod d]` (TBL / VPSHUFB), stored every `d * floor(16 / d)` bytes | scalar loop |

**memory.copy and memory.fill** no longer call the C helpers. One 64-bit compare (of `max(dst, src) + n` for copies) branches to the trap before any byte is written. Then a block copy in the memmove direction, or a DUP/VPBROADCAST fill, runs inline. ARM64 uses `LDP/STP Q`, x86_64 uses 256-bit `VMOVDQU`.

**Left to the existing pass.** Single ascending 4- and 8-byte stores stay with `irVectorLoop`. The first version claimed them too and made zig-sparse-cg 9% slower on Zen 5, because `irVectorLoop` fills them with 512-bit stores and a masked tail. With the exclusion the same workload is 6% faster than the base.

**Fill order.** Descending fills of up to 4095 bytes are written descending, larger ones ascending. Both orders store at the same rate, but the code that follows runs at different speeds: regex-lite-log-extract was 37% slower when its seven small clears ran ascending, snappy up to 42% slower when its large clears ran descending. The regex-lite effect did not reproduce in a microbenchmark and its mechanism is not understood. The limit was chosen on M5 from five public workloads.

## Results

Each launch is a fresh adapter process: 5 warm-up calls, 10 samples, the median. Launches are interleaved per workload in ABBA order, four rounds (8 launches per build). Every result is checked against the manifest. as-bignum-u128-div traps after 15 calls on M5 with both builds, so M5 has 151 rows.

| Machine, corpus | 70537e6 | T1 | Δ | W/L | Changed code | Same code | Compile |
|---|---:|---:|---:|---:|---:|---:|---:|
| M5 Max, public | 218.6 µs | 208.6 µs | **−4.57%** | 100/51 | −5.87% (112) | −0.72% (39) | +0.64% |
| M5 Max, balanced | 191.3 µs | 184.3 µs | **−3.63%** | 89/62 | −5.20% (105) | +0.07% (46) | +0.51% |
| Zen 5, public | 224.4 µs | 215.7 µs | **−3.92%** | 99/53 | −5.32% (112) | +0.12% (40) | +0.99% |
| Zen 5, balanced | 232.3 µs | 223.7 µs | **−3.69%** | 103/49 | −5.21% (105) | −0.20% (47) | +1.30% |

M5 ran at load 8–18 from other sessions, so its absolute times are inflated and should not be compared with the 169.23 / 174.22 µs of the idle baseline. Cycle counts are less sensitive to that load: over 113 workloads (those whose code any version of the pass changed and that run in the cycle driver), the geomean is −5.59% public and −5.20% balanced.

Largest changes:

| Workload | M5 public | M5 balanced | Zen 5 public | Zen 5 balanced |
|---|---:|---:|---:|---:|
| compression/brotli-web-roundtrip | −77.4% | −71.9% | −77.0% | −73.6% |
| compression/snap-snappy-codec | −55.5% | −55.6% | −55.2% | −54.5% |
| compression/lz4-flex-block-codec | −53.5% | −49.8% | −50.7% | −50.1% |
| compression/flate2-deflate-decompress | −54.5% | −40.2% | −49.0% | −38.5% |
| serialization/base64-jwt-codec | −45.4% | −46.6% | −32.0% | −32.4% |
| compression/flate2-deflate-compress | −26.6% | −26.4% | −24.7% | −24.5% |
| compression/lz4-hc-compress | −20.3% | −16.8% | −29.5% | −30.1% |
| graphics/png-encode-decode | −18.2% | −17.8% | −15.2% | −19.4% |

`wasm2c-clang` was not rerun for this report. The track brief gives 313.7 µs for brotli and 314.0 µs for lz4-flex on M5. The least loaded M5 run here, with the first version of the pass, measured 182 µs and 227 µs; the two versions are level on both in cycles.

### Losses

These losses repeated in a rerun on Zen 5:

- tinyexpr-formula-eval +6% and zig-ed25519-verify +5%, public only (balanced −0.2% and −0.5%). In each module one function has different instructions, the fill or copy body. All others are the same instructions at addresses moved by a non-multiple of 64. A higher entry threshold does not change the result, and the first version of the pass, which has the same prefixes, showed no loss. This points to code placement, but that was not proven.
- tinygo-url-parse +5% public, +2% balanced. tinygo-json-twitter-parse +3% balanced. json-as-twitter-parse +3% balanced, −4% public. Not explained.

On M5, aho-corasick-scanner stays bimodal, as in earlier reports (+4.6% public by time; +1.7% and +0.2% by cycles). rstar-spatial-knn showed +10.4% public by time and +0.8% by cycles.

### Microbenchmarks (M5)

A 5003-byte LZ match copy takes 42 ns for distances 1–15 (500 ns before), 125 ns for 16–63 (541 ns) and 83 ns at 64 (625 ns).

| Bytes | memory.copy before | now | memory.fill before | now |
|---:|---:|---:|---:|---:|
| 0 | 1.5 ns | 2.0 ns | 1.4 ns | 1.3 ns |
| 8 | 4.0 ns | 1.7 ns | 3.5 ns | 1.4 ns |
| 31 | 12.8 ns | 1.0 ns | 14.2 ns | 1.0 ns |
| 200 | 90 ns | 1.9 ns | 71 ns | 1.9 ns |
| 1024 | 429 ns | 8.1 ns | 372 ns | 8.3 ns |
| 16384 | 7321 ns | 160 ns | 6093 ns | 127 ns |

### Measured and not adopted

- Entry thresholds of 8 and 16 iterations instead of 4: −0.1% to +0.2% on Zen 5.
- Claiming single ascending word fills: level on M5 in cycles (−0.2% and 0.0%), slower on Zen 5 as described above.

## Laws

`tools/verify_all_proofs.sh src/ir_memcopy_laws.clvr`: **44/44 proven** (42 by SAT with checked certificates, 2 by Lean), 0 failed, 0 vacuous, 0 guard-never-true.

| Subject | Laws |
|---|---|
| Iteration count: every iteration below M continues, for all ten latch forms and the run-time step | `im_count_*`, `im_advance`, `im_step_minus_one` |
| Range checks: all accesses in bounds, no wrapped address, exact trap condition at 64 KiB page ends | `im_limit`, `im_range_*`, `im_bulk_*_trap`, `im_page_end` |
| Overlap: each vector load sees exactly the writes the scalar load sees, for every distance; the dispatch sends each distance to a routine that is exact for it | `im_chunk_*`, `im_disjoint`, `im_dispatch`, `im_memmove_*` |
| LZ pattern, distances 1–15 | `im_lz_*` |
| Fill pieces cover each byte once, in the right pattern phase | `im_fill_*`, `im_piece_next`, `im_tile` |
| Latch normalisation, `imLog2`, encodings (expected words from llvm-mc) | `im_swap_cmp`, `im_negate_cmp`, `im_log2`, `im_neon_*`, `im_pair_fields` |

The vacuity tool only inspects guards at the top level of a law, and most guards here sit inside a block. As a separate check, the conclusion of each of the 27 guarded laws was removed. The solver refuted all 27, so every guard admits real inputs.

The swap, negate, log2 and encoder laws call the functions the pass uses. The others model the emitted sequence, and the differential tests below tie that model to the generated code. The x86_64 encodings have no laws of their own in this file. The other law files were not re-proven; this branch does not change the code they cover.

## Verification

- **Strict builds.** `clever c --freestanding --require-noabort` passes for `jit_api.clvr`, `jit_x86_64_api.clvr` and `api.clvr`, and `clever checks` reports 0 sites on all three. The generated C has no `fma`, heap or `abort` calls. The new files contain no `unsafe`. The compiler is the `cleverlang-032-switch` build; its `--version` prints 0.3.0.
- **ARM64 differential**, `--fuzz 2000`, seeds 21 and 5: 118,032/118,032 calls agree each.
- **x86_64 differential** on Zen 5, `--fuzz 2000`, seeds 21 and 5: 128,958/128,958 each.
- **`memcopy_lz` group**, part of both: 11,339 calls, 1,728 of them trapping. It covers every distance 0..32 and beyond, page ends, wrapping addresses, all latch forms, strides and widths, and `memory.copy` / `memory.fill` at distances −40..40.
- **unkernel, ARM64:** builds, 19/19 at load 6–12, cold engine ready 2.72 s. An earlier run at load 18 passed 18/19; `smp` missed its speedup limit. Rerun alternately with the base, `smp` passed 3/3 on both builds. In a 12-round comparison of that job the new build was faster with one CPU (676 → 556 ms) and with four (255 → 224 ms), so the speedup ratio is lower because the one-CPU run gained more. Alternating cold starts: 2.70, 2.74, 2.75 s (base 2.73, 3.31, 2.85 s).
- **unkernel, Zen 5:** 18/19. `no_cache_and_copied_code` writes to the hard-coded `/tmp`, which is over quota on that host; the S1 report has the same failure. Cold engine ready 2.93–2.96 s.
- **Peak RSS** of the adapter on Zen 5, four workloads: +72 to +168 KB on 11.8–18 MB.

## Not built

- **Validate-copy loops** (copy while testing for a delimiter or ASCII). They need a data-dependent exit inside the copy.
- **Descending copies at distances −15..−1.** They stay scalar; an LZ decoder does not produce them.
- **AVX-512 fills and copies** in the new prefix. The zig-sparse-cg result suggests a masked tail would help short fills on Zen 5.

## Reproducing

```
export CLEVER_BIN=/Users/betterclever/projects/clever/worktrees/cleverlang-032-switch/.lake/build/bin/clever
tools/verify_all_proofs.sh src/ir_memcopy_laws.clvr
tools/build_jit_bin.sh && python3 tests/conformance/run_jit_diff.py --fuzz 2000 --seed 21
python3 tests/conformance/run_jit_x86_64_diff.py --fuzz 2000 --seed 21     # on x86_64
tools/build_unkernel.sh && python3 tests/conformance/test_unkernel.py
```
