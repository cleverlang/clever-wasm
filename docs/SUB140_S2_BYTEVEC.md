# Sub-140 µs Track S2: NEON byte-loop prefix

Branch `wt-s2-bytevec`, on `fd9e424`. Measured 2026-12-17 on M5 Max and Zen 5.

The track did not reach 140 µs. The new pass gives ARM64 scan and compare loops a 16-byte NEON prefix. Across five alternating rounds of the official wasm.fyi 5x10 runner, steady geomean moved from 169.22 to 168.22 µs on public (−0.59%, 79/70) and from 174.75 to 174.61 µs on balanced `ocorp` (−0.08%, 77/73). Both suites passed **152/152 checksums** in every round. The pass changes code in 33 public and 28 balanced workloads, and those workloads moved −1.06% and −1.11%. zig-lzss-codec ran 23–24% faster on both corpora and tinygo-url-parse 9–10% faster. Zen 5 is unchanged: the pass runs only on ARM64, and the x86_64 images are byte-identical for all 304 workloads.

Two items of the track brief were already present at `fd9e424`, so this branch tests them but does not reimplement them:

- **Runtime alias versioning.** `irGuardedLoop` (`src/ir_guarded.clvr`) and the guarded `IR_RUN` vector prefix (`src/ir_vector.clvr`) already test, in the preheader, whether the written and read ranges overlap. If they do not, the vector code runs; if they do, the scalar loop runs.
- **Two-lane `f64`.** `ivLaneMath` accepts f64 ops `0x9F`–`0xA3` at width 8. ARM64 emits `FSQRT.2D`/`FDIV.2D`/`FMUL.2D`/`FADD.2D` (`ivNeonBody`) and x86_64 emits `VSQRTPD`/`VDIVPD` (`src/ir_avx.clvr`). Each lane does the same IEEE operation as the scalar code, with no FMA and no reassociation.

The new adversarial groups `f64_lanes` and `bytevec` (described below) exercise both.

The brief also listed a copy/validate loop kind. It was not built. Neither was an x86_64 byte prefix.

## Measurements

### Official wasm.fyi runner (M5 Max)

`wasmfyi run -e clever-wasm-jit -c public --launches 5 --max-launches 5 --iters 10 --target-err 0 --no-save --json` was run with a private adapter directory for each build (`WASMFYI_ADAPTERS_DIR`). Balanced used `WASMFYI_CORPORA_DIR=<ocorp> -c all`. Five rounds alternated the order (base first, then new first). The table takes the median of each workload's steady median across the five rounds, then the geomean. The load average was 2–7, from other sessions.

| Suite | fd9e424 | wt-s2-bytevec | Δ | W/L | Changed workloads | Unchanged workloads |
|---|---:|---:|---:|---:|---:|---:|
| Public 5x10, 5 rounds | 169.221 µs | **168.223 µs** | −0.59% | 79/70 | −1.06% (33, 14/19) | −0.46% (119, 65/51) |
| Balanced `ocorp` 5x10, 5 rounds | 174.752 µs | **174.611 µs** | −0.08% | 77/73 | −1.11% (28, 14/14) | +0.15% (124, 63/59) |

Rounds taken one at a time moved −3.18% to +0.59% (public) and −1.28% to +8.02% (balanced; that round's base and new compile times differed by 6% as well). Workloads whose code is unchanged show how large the noise is. Compile time is unchanged within noise (public 3809–4002 µs against 3758–4072 µs).

Largest movements of changed workloads (five-round medians, steady time):

| Workload | Public | Balanced | Prefix loops (public / balanced) |
|---|---:|---:|---:|
| compression/zig-lzss-codec | −23.3% | −24.1% | 1 / 1 |
| edge/tinygo-url-parse | −10.0% | −9.3% | 17 / 13 |
| serialization/zig-json-twitter-parse | −2.7% | −0.7% | 11 / 5 |
| text/zig-uri-parse | +1.6% | −2.4% | 2 / 1 |
| text/wasmparser-module-walk | +1.2% | −2.2% | 22 / 20 |
| text/aho-corasick-scanner | +1.4% | +6.9% | 14 / 7 |
| text/url-normalize-parse | +1.7% | +0.0% | 8 / 4 |

aho-corasick-scanner is bimodal. Three-way adapter runs measured it at −11.2% public and −0.5% balanced, a three-round ABBA run at +6.0% and +13.7%, and an earlier `jit_bench` ABBA at −16.6%. Its hottest function (the DFA step) compiles to the same instructions with both builds; only relative offsets differ.

### Adapter ABBA (M5 Max)

`aabba.py` drives the wasm.fyi adapter protocol directly. Each launch is a fresh process: `compile`, `instantiate` with the manifest's imports, then `call` with 10 samples after 5 warm-up calls. Rounds are ABBA, and every result is checked against the manifest's `expected` value. as-bignum-u128-div exhausts its memory after 15 calls on both builds, so it falls back to 3 samples after 1 warm-up. All workloads ran, three rounds.

| Corpus | fd9e424 | wt-s2-bytevec | Δ | W/L | Changed | Unchanged |
|---|---:|---:|---:|---:|---:|---:|
| Public | 165.175 µs | 164.615 µs | −0.34% | 64/84 | −0.90% | −0.18% |
| Balanced | 170.927 µs | 170.388 µs | −0.32% | 86/66 | −1.28% | −0.09% |

### bench_latest (M5 Max)

`bench_latest/run.py --rounds 5 --iters 41 --warmup-ms 100 --engines clever-jit --no-write`, three alternating launches per build, every result exact. All ten modules compile to byte-identical images with both builds. json_scan carries string and escape state across iterations, so it is not a scan loop. Times (min of launches) were equal within 0.4%: fib 499.3 µs, sieve 57.5/57.7, sha256 10.04, crc32 102.6, quicksort 40.0, memscan 5.83, bsearch 61.25, chacha20 3.42, matmul_i32 5.75, json_scan 3.29.

### Zen 5 (`AMD EPYC 9B45`)

Both trees were emitted locally with CleverLang 0.3.2 (`tools/build_jit_x86_64.sh emit`: 0 trap sites, `@noabort(strict)` 6/6). Each was then compiled on the Zen 5 host with `tools/build_jit_x86_64.sh cc` (clang 23.1.7, `-O3 -march=native -Wall -Wextra -Werror`); both builds were clean. `jit_bench_x86_64 --dump` gave byte-identical images for **152/152 public and 152/152 balanced** workloads, so Zen 5 timings are unchanged by construction. The 5,650-call byte-loop batch below gave 0 disagreements on both x86_64 builds.

## Design (`src/ir_bytevec.clvr`)

The pass runs in `irExpandLoops` before SSA, after latch duplication. It is ARM64 only. It skips shared memory, functions with an inlined region and loops that already have a vector tail.

**Candidates.** A natural loop of at most 8 blocks with 1–4 entry edges. Its latch advances one to four induction slots by one each and compares the bound slot with an invariant end (a slot or a constant). The bound may be `!=`, `<u`, `<s`, `<=u` or `<=s`, with the operands either way round. Every other block is a pure decision:

- **Scan:** on one byte loaded from `base + iv + off` (`load8_u`/`load8_s`, i32 or i64, with an invariant base or `base + iv`).
- **Match:** on two such bytes compared with each other, as in match-length loops.

Calls, stores, other loads, region exits and `args` ops disqualify a loop.

**Exit set.** For scan loops, `ibDecide` runs the loop's own decision blocks on all 256 byte values at compile time. Invariant slots may appear only in an equality with the loaded byte, and they become lanes compared at run time. The 256 results are matched in one of two ways (`ibStrategy`):

- by up to four ranges, as `CMEQ`/`CMHS`/`CMHI` plus `ORR`, with a `DUP` for each invariant atom;
- by a two-level nibble table (`TBL` on the low nibble, `USHR`, `TBL` on the high nibble, `CMTST`).

Match loops use `CMEQ` on the two streams and look for the first lane that differs.

**Scalar peel.** Every entry goes to a scalar copy of the loop whose bound is `lim` instead of `end`. Each entry block computes `lim` from the trip count N that the bound allows (`ibPeelLim`):

| N | lim | What runs |
|---|---|---|
| N ≤ 17 | `end` | Only the copy: no block could follow the first iteration. |
| 18 ≤ N ≤ 32 | one iteration | One scalar iteration, then blocks. |
| N > 32 | 32 iterations | 32 scalar iterations, then blocks. |

When the copy runs out, a compare re-tests the original bound. If it no longer holds, control takes the loop's exit edge. Otherwise control goes to the prefix and then the original loop. A loop that leaves early, such as an ASCII tail loop that stops at the first non-ASCII byte, therefore never pays for the setup of roughly 20 instructions. An earlier version without the peel was +19% on quick-xml. A fixed 16-iteration countdown was +12–20% on zig-lzss. A single tier was +4% on zig-lzss. The three tiers are −23% on zig-lzss and level on quick-xml.

**Prefix (`ibNeon`).**

1. `S2` = N − 1 is computed in 32 bits from the bound form, so `p + 16 <= end` is never formed and nothing can wrap. For `<`/`<=` forms a failed precondition skips the prefix. The block count is `S2 >> 4`, which always leaves at least the last iteration to the scalar loop.
2. For each stream the count is clamped to `(memory_bytes − (base + iv + off)) >> 4`, with the address zero-extended to 64 bits. The prefix is skipped when the address is at or past the end of memory, so every `LDR Q` lies inside linear memory.
3. Each block: `LDR Q` (post-index), the predicate, `SHRN #4` to a 64-bit mask, `FMOV`, `CBNZ` (match: `CMN #1`).
4. On a hit, `RBIT`/`CLZ` gives the first lane. The distance is `16·blocks + lane`, and it is added to every induction slot.
5. The original loop then runs at least one iteration, from the first byte that could leave. It decides every exit, trap and live-out value itself.

The prefix never reads a byte the loop would not visit before its bound.

Hooks in existing files: `ir_opt.clvr` calls `irByteLoops` in `irExpandLoops` and makes `irEval` visible; `ir_neon.clvr` sends plans tagged `IB_FMT` to `ibNeon`.

## Proofs (`src/ir_bytevec_laws.clvr`)

`tools/verify_all_proofs.sh src/ir_bytevec_laws.clvr`: **34/34 proven (bv 34), 0 failed, 0 vacuous, 0 guard-never-true.** The receipt is `src/ir_bytevec_laws.proofs.json`.

| Group | Laws |
|---|---|
| Lane mask | `ib_shrn_nibbles`, `ib_rbit_clz`, `ib_first_lane`, `ib_first_clear_lane`, `ib_found_distance` |
| Exit set | `ib_range_mid`, `ib_range_edges`, `ib_table_lane`, `ib_table_index`, `ib_atom_u32`, `ib_atom_s32`, `ib_atom_u64`, `ib_atom_s64`, `ib_atom_polarity` |
| Block count, per bound form | `ib_blocks_ne`, `ib_blocks_ltu`, `ib_blocks_lts`, `ib_blocks_leu`, `ib_blocks_les`, `ib_blocks_machine` |
| Peel | `ib_peel_ne`, `ib_peel_ltu`, `ib_peel_lts`, `ib_peel_leu`, `ib_peel_les` |
| Memory clamp | `ib_clamp_inbounds`, `ib_clamp_min` |
| Bound rewriting | `ib_swap_cmp`, `ib_negate_cmp`, `ib_bound_forms` |
| Encodings | `ib_run_pack`, `ib_neon_encodings`, `ib_movi_fields`, `ib_vec3_fields` |

The block-count laws show that blocks never cover the scalar loop's last iteration for every 32-bit start and end. The peel laws show four things for every start and end:

- the copy never runs an iteration the loop would not;
- when `lim != end` it stops after at most 32 iterations, before the loop would;
- it stops after one iteration only if at least 17 remain;
- the bound test in E matches the loop's.

The clamp laws show that every 16-byte load ends inside memory.

## Correctness

- `tests/conformance/run_jit_diff.py --fuzz 2000` with seeds **21**, 20261209 and 7: each 106,368 calls, **0 disagreements**, all native.
- New group `bytevec`: 12,367 calls, 0 disagreements on both builds. All 65 scan functions get a prefix (131 `SHRN` sites). It covers:
  - 12 predicates (single bytes, ranges, sets that need the nibble table, signed bytes, invariant needles) × 5 bound forms;
  - base + index addressing, `i64.load8_s`, and match loops at offsets 0 and 1;
  - the leaving byte, for scans and matches, at every offset 0–66 after one scalar iteration and after the long peel, so it falls in every lane 0–15 of the first prefix blocks, from aligned and unaligned starts;
  - starts at offsets 0–3, 7, 8, 15–17 and 31 from an aligned address, with the leaving byte sampled around block edges;
  - scans that run into the end of the 64 KiB page (exact trap at the same byte), across `memory.grow`, and with wrapping pointers.
- New group `f64_lanes`: 2,240 calls, 0 disagreements. It covers `sqrt`, `div`, `sqrt∘div`, `mul+add` and `div∘sqrt` over NaN, ±0, ±∞, subnormals and ±max, with unaligned starts and outputs that overlap the inputs a lane ahead, a lane behind, or not at all. 8 `FSQRT.2D`, 6 `FDIV.2D`, 2 `FMUL.2D`, 2 `FADD.2D`, 0 FMA.
- A standalone C-generated module of byte loops (5,650 calls, seeds 1–6): 0 disagreements on ARM64 and on both Zen 5 builds.
- `tools/build_unkernel.sh`: ok. `tools/clever_unkernel.sh run` boots Linux 7.3.8+, prints `BOOT_OK`, runs `sort`/`tr`/`sed` correctly, exit 0.
- `tools/jit_gate.py safety`:
  - `src/ir_bytevec.clvr`: unsafe 0, heap 0, trap sites 0 in both JIT programs.
  - Emitted C: `fma=0`, `fp_contract_off=1`.
  - The gate's overall status is FAILED, from the same seven attribution problems as at `fd9e424` (`ir_avx`, `ir_neon`, `jit_simd128_*`, `jit_stack`, `jit_wide_arith`).
- `--require-noabort` builds of `src/jit_api.clvr` and `src/jit_x86_64_api.clvr` with CleverLang 0.3.2 report 0 trap sites.
