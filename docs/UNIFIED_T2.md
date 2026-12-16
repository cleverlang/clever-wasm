# WasmIR regression analysis

Results from 2026-12-16 compare the fresh base `29d66cc`, the first unified checkpoint `8a49585` and the corrected compiler `56a7d6d`. Both Zen 5 suites beat the base. M5 Max remained 0.63% slower. All three missed the requested timing targets. The existing Tier 1 optimizations remain in place pending parity.

## Branch `wt-claude3-unified-t2` at `dbc615c`

This branch adds the following to WasmIR on top of `73b86de`:

- **Optimizer passes:** dominator-chain bounds-check elimination and store-to-load forwarding; byte-reversal recognition (`rev`/`bswap`); block merging; threading branches through joins on truth-valued phis; and boolean folding.
- **Register allocation:** liveness-based phi coalescing, bounded per function.
- **ARM64 backend:** shifted operands in compares; `csel`/`cinc`/`csetm` forms; `ldp`/`stp` pairing; single-load frame restores (realfft −37% on M5); width-exact spill reloads; and leaner wide constants.
- **x86_64 backend:** 16-byte entry and loop alignment; spill slots shared through join phis; and stack-operand selects.
- **Both backends:** `eqz` of a comparison folds into the negated comparison.

The ARM64 `IR_VLOOP` vectorizer (`795c301`) was merged and then reverted (`97b9467`). On the official M5 suite it slowed polybench lu, cholesky and ludcmp by 52–80% and yyjson by 5%. It sped up no target workload, and it raised ARM64 compile time by up to 27%. Tier-1 SIMD stays in place, because no Tier-2 replacement has been proven yet.

| Suite (official wasm.fyi, isolated adapters) | 73b86de | dbc615c | Δ | W/L | V8 TurboFan | Wasmtime |
|---|---:|---:|---:|---:|---:|---:|
| Zen 5 public 5x10, CPU 0 | 247.21 | 241.87 | −2.16% | 104/48 | 254.42 (−4.93%, 88/64) | 294.28 (−17.81%, 134/18) |
| Zen 5 balanced (`ocorp`) 3x5, CPU 0 | 266.77 | 260.20 | −2.46% | 97/55 | – | – |

All runs matched **152/152** checksums. Median RSS rose from 7.10 to 7.21 MiB on public and from 6.01 to 6.11 MiB on balanced.

Compile time is the main cost of the new passes. The geometric mean of per-module compile medians rose from 4057 to 4647 µs on public (+14.5%) and from 5354 to 6126 µs on balanced (+14.4%). On ARM64, compile time rose about 12% when the forwarding and bounds-check commits landed. Liveness-based coalescing then cost a further ~17% on large modules until `dbc615c` bounded it.

The largest Zen 5 public gains were:

- toml −23.5%
- wasmparser −20.7%
- zig-uri-parse −16.2%
- regex-lite −15.2%
- sqlparser −14.5%
- as-sha256-merkle −12.4%

The largest losses were:

- moonbit-bytecode-vm +22.8% (reproducible, cause not established)
- md4c-gfm-tables +7.8%
- floyd-warshall +7.6%

On balanced, the gains were toml −37.1%, utf-as-encode −26.4% and postcard −20.8%. The losses were tinygo-json-twitter-parse +11.2% and jsmn-twitter-scan +8.4%.

**M5 Max is not settled.** One full public 5x10 run had load near 5. It measured 193.90 µs against 196.08 for `73b86de` (−1.11%, 99/53), with V8 at 201.90 (−3.96%) and JSC at 211.93 (−8.51%). That tree still contained `795c301`, whose polybench losses the revert removed.

Later full runs of `dbc615c` overlapped other sessions' Lean and clang builds, with load averages of 12 to 28. Engines run one after another, so those runs are not comparable: base and final took 28 s and 88 s of wall time in the same run. A five-workload run in between showed `dbc615c` level with or faster than base on xxh3, blake3 and as-base64. tinygo-sha256-hmac was consistently 12–25% slower. The M5 public 5x10 for `dbc615c` must be repeated on a quiet machine.

Verification at `dbc615c`:

- Strict no-abort builds pass for `jit_api`, `jit_x86_64_api` and `api`, with no `unsafe`, heap or FMA in the generated C.
- The ARM64 differential suite with 1000 fuzz cases agreed on 67,324 calls. It agreed on the same 67,324 calls with every function forced into Tier 2.
- The Zen 5 differential suites agreed on 75,850 and 85,161 calls.
- All 285 laws prove with no vacuous guards: 70 shared IR, 36 x86 IR, 122 ARM64 JIT and 57 x86 JIT.
- unkernel (Linux 7.3.8) booted, ran `uname -a` and powered off with exit code zero on both CPUs.
  - Before `59aa229`, it hung after `Run /init` on ARM64: a call result coalesced into a call-saved value's register was overwritten by that value's reload.

## Method

The official wasm.fyi runner used isolated adapters, five launches and ten iterations for public, three launches and five iterations for balanced, with the runner's normal adaptive sampling. Zen 5 ran pinned to CPU 0. The builds, proof checks and differential tests finished before timing. Desktop processes were active on the Mac, so the M5 run cannot be described as dead quiet. Each suite passed **152/152 checksums** and the workload hashes matched across versions.

Times are geometric means of per-workload medians in microseconds. RSS is the median peak in MiB. Deltas use unrounded medians. A negative time delta means faster.

| Suite | Base | Checkpoint | Verified | vs base | Compile base | Compile checkpoint | Compile verified | RSS |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| M5 Max public | 192.94 | 194.64 | 194.16 | +0.63% | 2604.56 | 2873.35 | 2802.51 | 6.57 |
| Zen 5 public | 250.44 | 253.46 | 247.50 | -1.17% | 3903.34 | 4142.64 | 4052.22 | 7.13 |
| Zen 5 balanced | 268.59 | 275.19 | 266.25 | -0.87% | 5233.03 | 5434.67 | 5325.28 | 5.99 |

Compile time fell from the checkpoint in all suites, but remained above base by 7.60%, 3.81% and 1.76% respectively. The public host-to-Wasm compile medians went from 101.7 to 100.6 µs on M5 and 135.9 to 134.9 µs on Zen 5. Wasm-to-host went from 147.8 to 180.1 µs and from 184.7 to 184.6 µs. These module-level measurements do not isolate individual cold functions.

The earlier combined run before the switch, split-cost and exit-copy corrections measured 194.36, 248.59 and 268.21 µs. The tables below use the corrected binaries throughout.

## Findings

- The x86 checkpoint emitted a self-compare and a parity branch after observable floating-point arithmetic, plus an out-of-line repair path. Instrumenting the compiler counted 13 static checks for `moonbit-nbody-sim`, 33 for `adi`, 61 for `3mm`, 81 for `zig-fft-equalizer`, 56 for `2mm`, 141 for `nalgebra-svd-solve`, 51 for `correlation`, 233 for `kissfft-1d-spectrum`, 258 for `kissfft-real-stft` and 2,064 for `realfft-stft-bins`. The revised backend emits none of those checks. All ten improved relative to the checkpoint.
- On ARM64, rounding every header to a 64-byte boundary added 1,105 padding words across 137 headers in `aho-corasick-scanner` and 52 across nine in `zig-csv-columnar`. The latter had no split spills. The compiler now bounds padding at three words and only inserts extra padding for a conflicting join after an unconditional transfer. The final CSV module emitted byte-identical native code to the base.
- Two equal switch ranges separated by a power of two can share a masked comparison. This replaced repeated mask materialization and variable shifts in `jsmn-twitter-scan`. Its M5 timing still exceeds the base by 7.30%. The largest remaining slowdown from the original M5 ten is `tinygo-url-parse` at 9.77%.
- Zen 5 disassembly showed extra register loads for some split intervals where an ALU instruction could read its stack operand directly. The allocator now accounts for that cost. The final balanced `zig-uri-parse` image still has 710 disassembly lines, matching the base, but the exit copies now follow the return and the conditional branches are inverted. It remains 29.84% slower on balanced and 13.07% slower on public. The measurements do not establish a single cause for the residual regression.
- The runner flagged 14 M5 public workloads as unstable. The largest new M5 outlier, `as-bignum-u128-div`, measured 427.12 to 554.58 µs despite identical 5,812-byte native images. All measurements remain in the aggregate.

## Ten largest checkpoint regressions per suite

Ranked by the percentage increase in steady time from base to checkpoint. The last column measures the corrected compiler against the same base.

### M5 Max public

| Workload | Base | Checkpoint | Verified | Checkpoint vs base | Verified vs base |
|---|---:|---:|---:|---:|---:|
| `text/aho-corasick-scanner` | 649.67 | 788.50 | 633.29 | +21.37% | -2.52% |
| `serialization/zig-csv-columnar` | 461.42 | 534.10 | 448.19 | +15.75% | -2.87% |
| `polybench/jacobi-1d` | 4.17 | 4.58 | 4.29 | +10.01% | +3.02% |
| `text/utf-as-decode` | 235.96 | 258.75 | 238.17 | +9.66% | +0.94% |
| `compression/zig-lzss-codec` | 194.92 | 212.90 | 200.83 | +9.22% | +3.04% |
| `compression/flate2-deflate-decompress` | 619.75 | 672.12 | 669.23 | +8.45% | +7.98% |
| `serialization/moonbit-json-twitter-parse` | 64.48 | 69.92 | 65.46 | +8.43% | +1.52% |
| `serialization/jsmn-twitter-scan` | 544.83 | 590.19 | 584.58 | +8.32% | +7.30% |
| `text/url-normalize-parse` | 364.65 | 394.17 | 370.02 | +8.10% | +1.47% |
| `edge/tinygo-url-parse` | 158.69 | 170.46 | 174.19 | +7.42% | +9.77% |

### Zen 5 public

| Workload | Base | Checkpoint | Verified | Checkpoint vs base | Verified vs base |
|---|---:|---:|---:|---:|---:|
| `compute/moonbit-nbody-sim` | 1244.32 | 1668.01 | 1229.87 | +34.05% | -1.16% |
| `polybench/adi` | 59.18 | 72.99 | 58.68 | +23.35% | -0.85% |
| `polybench/3mm` | 12.37 | 15.19 | 12.37 | +22.84% | +0.01% |
| `dsp/zig-fft-equalizer` | 549.93 | 663.53 | 540.95 | +20.66% | -1.63% |
| `polybench/2mm` | 9.74 | 11.61 | 9.40 | +19.17% | -3.44% |
| `compute/nalgebra-svd-solve` | 285.72 | 336.31 | 283.89 | +17.70% | -0.64% |
| `polybench/correlation` | 14.04 | 16.24 | 14.09 | +15.69% | +0.32% |
| `dsp/kissfft-1d-spectrum` | 443.04 | 507.07 | 450.45 | +14.45% | +1.67% |
| `dsp/kissfft-real-stft` | 144.12 | 164.79 | 142.55 | +14.35% | -1.08% |
| `dsp/realfft-stft-bins` | 342.79 | 388.84 | 347.82 | +13.43% | +1.47% |

### Zen 5 balanced

| Workload | Base | Checkpoint | Verified | Checkpoint vs base | Verified vs base |
|---|---:|---:|---:|---:|---:|
| `compute/moonbit-nbody-sim` | 1338.35 | 1721.26 | 1298.30 | +28.61% | -2.99% |
| `polybench/3mm` | 12.08 | 15.39 | 12.30 | +27.45% | +1.82% |
| `text/zig-uri-parse` | 122.81 | 154.69 | 159.45 | +25.97% | +29.84% |
| `dsp/zig-fft-equalizer` | 535.01 | 657.41 | 535.42 | +22.88% | +0.08% |
| `polybench/adi` | 59.12 | 71.16 | 59.67 | +20.36% | +0.93% |
| `polybench/correlation` | 13.93 | 16.19 | 13.90 | +16.25% | -0.21% |
| `polybench/covariance` | 13.49 | 15.51 | 13.33 | +15.04% | -1.15% |
| `graphics/toojpeg-encode` | 403.66 | 461.97 | 410.07 | +14.45% | +1.59% |
| `polybench/2mm` | 9.94 | 11.35 | 9.73 | +14.22% | -2.01% |
| `compute/nalgebra-svd-solve` | 304.64 | 346.12 | 296.89 | +13.62% | -2.54% |

## Verification

- Strict no-abort builds passed for both JITs and the interpreter. The rebuilt ARM64 driver used the same generated translation units. The x86 translation unit hash matched the one compiled remotely.
- The ARM64 differential driver agreed on 64,190 calls. The Zen 5 drivers agreed on 75,008 and 84,427 calls with the original signaling NaNs, large-magnitude inputs and callbacks enabled. The forced AVX2 vector suite agreed on 324 calls.
- Exact bit comparison remains the default. The x86 drivers explicitly annotate the arithmetic output lanes of three adversarial modules, including unaligned streams and forwarded results. A canonical interpreter NaN in those lanes can match a quiet hardware NaN. Separate tests require canonical magnitude for invalid arithmetic with no noncanonical inputs and exact payload bits through sign operations, select, memory and reinterpretation. The annotation mechanism relies on the fixture's description of the output lanes.
- Tests and kernel proof checks passed for all 279 laws, including 65 shared IR, 36 x86 IR, 121 ARM64 JIT and 57 x86 JIT laws. No vacuous guards were reported.
- Both unkernel guests booted, ran `uname -a` and powered off with exit code zero. All 15,849 defined functions compiled natively. Code size was 15.39 MiB on M5 and 19.63 MiB on Zen 5.
