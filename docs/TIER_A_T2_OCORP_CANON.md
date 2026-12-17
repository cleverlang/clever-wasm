# Tier-A Track T2: pre-optimization canonicalization against diversified Wasm

Branch `wt-t2-ocorp-canon`, based on `70537e6` (Unified Tier-2-only). Measured 17 December 2026. The track asked why `clever-wasm-jit` loses 3–3.4% from the public corpus to the balanced (`ocorp`) corpus while V8 loses 0.6%, with single workloads 20–76% slower, and for general fixes that help both corpora on ARM64 and x86_64.

The fix is a canonicalizer that runs while the pre-SSA graph is built (`src/ir_canon.clvr`, 45 laws in `src/ir_canon_laws.clvr`). On AMD Zen 5 it removes most of the balanced penalty: balanced improves by 3.2% and public by 0.6%. On a heavily loaded M5 Max, balanced improves by 2.4–3.4% and public by 0.3–1.4%. Compile time is unchanged on the balanced corpus and 2–5% higher on the public one. A second part, an effective-cost inlining limit, was built, measured on both CPUs and removed, because it gave no speedup and cost compile time and code size.

## Result

Official wasm.fyi runner, 5 launches x 10 iterations per run, steady-state median per workload, geomean over 152 workloads, 152/152 checksums in every run counted.

| Suite | 70537e6 | this branch | Δ | W/L | Compile |
|---|---:|---:|---:|---:|---:|
| Zen 5 balanced, 4 ABBA rounds, core 3 | 235.72 µs | **228.12 µs** | **−3.22%** | 108/44 | ±0.00% |
| Zen 5 balanced, 5-way rotation, 6 runs per build | 233.14 µs | **225.79 µs** | **−3.16%** | 112/40 | −0.91% |
| Zen 5 public, 4 ABBA rounds, core 3 | 226.41 µs | **225.12 µs** | **−0.57%** | 96/56 | +5.31% |
| Zen 5 public, 5-way rotation, 6 runs per build | 225.74 µs | **224.41 µs** | **−0.59%** | 94/58 | +1.80% |

The two Zen 5 series were run at different times of the day, so compare each row only within itself. During the 4-round ABBA series another session loaded the host (load average 3–5); four of its 32 runs have geomeans 20–30% above the rest, two in each build. The medians absorb them, but the public compile-time figure of that series (+5.31%) is less reliable than the 5-way one (+1.80%). On M5 compile time moved −0.1% (balanced) and +1.6% (public). The final branch and the `nocost` build of the 5-way rotation compile all 150 dumpable images of both corpora to byte-identical x86_64 code, so both rows measure this branch.

On Zen 5 the gap between the corpora shrinks from +7.4 µs (+3.3%) to +1.4 µs (+0.6%) in the 5-way rotation, where both corpora ran with the same builds the same afternoon: public 225.74 → 224.41 µs, balanced 233.14 → 225.79 µs.

The M5 Max ran under heavy load from other sessions throughout (load average 10–36). Official ABBA runs there swung from 183 to 305 µs per run, so they say nothing at the 1% level. M5 numbers in this report therefore come from a workload-level interleaved runner (`m2pair.py`, below), which launches the two builds of one workload seconds apart, so that both see the same load. Absolute times are inflated by the load; only the ratio within one session means anything.

| M5 Max, interleaved per workload | 70537e6 | this branch | Δ | W/L |
|---|---:|---:|---:|---:|
| Balanced, 7 reps, load 19–30 | 271.33 µs | **264.82 µs** | **−2.40%** | 100/52 |
| Public, 7 reps, load 19–30 | 240.02 µs | **239.29 µs** | **−0.30%** | 78/71 |
| Balanced, 5 reps (3-way with `new`) | 208.19 µs | **201.03 µs** | **−3.44%** | 104/47 |
| Public, 5 reps (3-way with `new`), load ~20 | 261.85 µs | **258.32 µs** | **−1.35%** | 83/67 |

### The cliff workloads (Zen 5, 5-way rotation, µs)

| workload | public base | public final | balanced base | balanced final | Δ balanced | gap before | gap after |
|---|---:|---:|---:|---:|---:|---:|---:|
| toml-manifest-parse | 730.8 | 746.5 | 1318.3 | 759.8 | **−42.4%** | +80.4% | +1.8% |
| moonbit-markdown-lexer | 97.3 | 105.3 | 141.1 | 99.5 | **−29.5%** | +45.0% | −5.5% |
| nalgebra-svd-solve | 219.3 | 217.7 | 302.6 | 218.6 | **−27.8%** | +38.0% | +0.4% |
| flate2-deflate-decompress | 608.7 | 610.2 | 806.9 | 609.0 | **−24.5%** | +32.6% | −0.2% |
| ed25519-dalek-verify | 898.7 | 897.5 | 1193.7 | 972.6 | **−18.5%** | +32.8% | +8.4% |
| chacha20poly1305-aead | 396.7 | 395.7 | 486.4 | 407.2 | **−16.3%** | +22.6% | +2.9% |
| rustfft-spectrum | 321.2 | 320.9 | 380.5 | 325.3 | **−14.5%** | +18.5% | +1.4% |
| zig-json-twitter-serialize | 471.1 | 472.4 | 488.5 | 473.8 | −3.0% | +3.7% | +0.3% |
| lodepng-encode | 1165.8 | 1167.4 | 1140.1 | 1127.6 | −1.1% | −2.2% | −3.4% |
| utf-as-encode | 398.1 | 385.5 | 393.7 | 420.7 | +6.9% | −1.1% | +9.1% |
| zig-csv-columnar | 588.8 | 576.2 | 551.7 | 677.8 | **+22.9%** | −6.3% | +17.6% |

On M5 (3-way session, paired Δ on the balanced corpus only): toml-manifest-parse −44.4%, nalgebra-svd-solve −35.8%, lodepng-encode −23.0%, flate2-deflate-decompress −21.5%, zig-json-twitter-serialize −17.2%, ed25519-dalek-verify −16.1%, rustfft-spectrum −15.7%, chacha20poly1305-aead −14.9%, moonbit-markdown-lexer −12.2%, utf-as-encode −7.0%, zig-csv-columnar +9.3%.

Several cliffs on the M5 list (lodepng, utf-as-encode, zig-json, zig-csv) are not cliffs on Zen 5 at base: the balanced build is not slower there. The track's cliff list came from an M5 sweep.

## Diagnosis

### What the balanced corpus adds

`ophist.py` counted the instructions of the eight cliff modules in both corpora (wasm-tools print). The balanced builds have 14–34% more instructions and 1–3 more functions. The added instructions are the same few shapes in every module:

| module | instructions | top added operators | top added pairs |
|---|---|---|---|
| toml-manifest-parse | 97,307 → 124,048 (1.27x) | `i32.const` +7,535, `local.get` +4,983, `local.set` +4,854, `i32.sub` +2,358, `i32.xor` +1,581, `i32.rotl` +1,229, `else` +658 | `const,const` +4,598, `local.set,local.get` +2,721, `const,sub` +1,581, `local.set,local.set` +1,490 |
| ed25519-dalek-verify | 31,247 → 40,881 (1.31x) | `i32.const` +1,882, `i64.const` +1,776, `local.get/set` +2,422, `i64.xor` +566, `i64.sub` +440, `i64.rotr` +374 | `i64.const,i64.const` +1,329, `i64.const,i64.xor` +566 |
| flate2-deflate-decompress | 19,677 → 24,141 (1.23x) | `i32.const` +1,170, `local.get/set` +1,859, `i32.sub` +391, `i32.xor` +277, `i32.rotl` +237, `else` +160 | `const,const` +861, `local.set,local.get` +513 |
| nalgebra-svd-solve | 10,756 → 12,887 (1.20x) | `i32.const` +618, `local.get/set` +854, `i32.sub` +259, `i32.xor` +164, `else` +80 | `const,const` +449 |
| lodepng-encode | 27,367 → 33,088 (1.21x) | same shapes | `const,const` +1,022 |
| zig-json-twitter-serialize | 6,645 → 7,664 (1.15x) | `local.get/set` +618, `i32.sub` +188 | `const,const` +178 |
| zig-csv-columnar | 886 → 1,014 (1.14x) | `local.get/set` +83, `i32.sub` +23, `i64.xor` +6 | |
| moonbit-markdown-lexer | 260 → 349 (1.34x) | `i32.const` +15, `local.get` +14, `i32.const -1` +6, `i32.eqz` +4, `else` +4 | |

These are four general mechanisms. None of them is specific to the corpus; debug builds and simple code generators emit all four.

1. **Constant expressions that are not folded before the pre-SSA recognizers.** `const k1; const k2; sub|xor|rotl` computes a constant at run time in the bytecode. The IR folded it only after SSA (`irSimplify`), so the loop, stream, induction and addressing recognizers that run before SSA saw an operation where they expected a constant. An example in zig-csv-columnar's hash function: the multiply-high recognizer did not fire because one input was `(x ^ K) ^ K`; with the canonicalizer it becomes one `umulh` on ARM64 and one `mulx` on x86_64 instead of about 20 instructions.
2. **Non-canonical operand and predicate order.** `k - x`, `k + x`, `x - (-k)`, `k < x` and their mirror images. Matchers expect the constant on the right and `add` rather than `sub` of a negative.
3. **Inverted branch polarity and redundant tests.** `if (eqz c) {} else {B}`, `eqz (eqz c)`, `x != 0` as a condition, `(x ^ -1)` used as a not, and empty arms that only jump to the join. Loop recognition and latch duplication looked at the extra empty block, not at the loop.
4. **Raw size inflation** (local copies, constant arithmetic): 14–34% more bytecode words, which moves some callees past the inliner's word limits (220 / 72 / 48).

### Which mechanism costs what: ablation

Five ARM64 builds of the M5 session, 21 interleaved reps on the eleven workloads of the cliff list (load 15–20). Each column turns on one part:

| | balanced geomean | public geomean |
|---|---:|---:|
| expression canonicalization only (`ircBinary`/`ircUnary`/`ircSelect`) | 0.905 | 1.000 |
| CFG canonicalization only (`ircCanonCFG`) | 0.945 | 1.012 |
| effective-cost inlining only | 1.002 | 1.003 |
| all three | **0.816** | 1.006 |

The two canonicalizations together are worth more than the product of their parts (0.855): the CFG part finds loop shapes only after the expression part has folded their conditions. toml-manifest-parse needs either one (0.528 / 0.576 alone, 0.536 together); nalgebra-svd-solve needs both (0.864 / 1.030 alone, 0.723 together). The effective-cost inliner moved nothing on its own.

Mechanism 4 turned out not to matter. Making the inliner's limits count effective operations instead of raw words inlined more on the balanced corpus (code +3.8% over the 80 images jit_bench can dump), raised compile time 3.5% on Zen 5 and 4.9% on M5, and gave no speedup on either CPU:

| Zen 5, 5-way rotation | balanced | public | compile (balanced) |
|---|---:|---:|---:|
| expression + CFG canon + effective cost (`new`) | −3.13% | −0.28% | +3.58% |
| expression + CFG canon, raw limits (`nocost`, **this branch**) | **−3.16%** | **−0.59%** | **−0.91%** |
| as `new`, without latch-edge splitting (`nosplit`) | −3.08% | −0.74% | +3.20% |
| as `nocost`, without latch-edge splitting (`nsnc`) | −2.82% | −0.70% | −0.71% |

M5 agrees (3-way session): `new` −3.10% balanced, −0.38% public; `nocost` −3.44% balanced, −1.35% public. The cost model was removed. A note at the top of `src/ir_canon.clvr` records why.

Latch-edge splitting is worth about 0.3% of the balanced geomean on Zen 5 (−3.16% with it, −2.82% without, both without the cost model). It is what fixes moonbit-markdown-lexer there (0.705 with it, 0.853 without). It is kept, despite the ARM64 loss described under *Open issues*.

## What changed

New files, with four one-line hooks in existing files:

- `src/ir_canon.clvr` (527 lines). `irLower` builds every unary, binary, comparison and select operator through `ircUnary`, `ircBinary` and `ircSelect`, which emit the canonical form directly:
  - constants on the right of commutative operators and of comparisons (with the predicate swapped), and lower-ranked operands to the right (constant < variable read < unary < other);
  - `x - k` becomes `x + (-k)`; `(x op k1) op k2` becomes `x op (k1 op k2)` for add, mul, and, or, xor of both widths;
  - identities (`x + 0`, `x | 0`, `x ^ 0`, `x * 1`, `x & -1`, shifts and rotates by a multiple of the width) return `x`; absorbing constants (`x * 0`, `x & 0`, `x | -1`) return the constant; shift counts are reduced modulo the width;
  - `x - x`, `x ^ x` → 0; `x & x`, `x | x` → x; `x + x` → `x << 1`; `x cmp x` → its constant;
  - every non-trapping integer operator on two constants is folded with `ircEval`, the interpreter's own primitives;
  - `eqz (a cmp b)` → `a !cmp b`; `eqz (eqz b)` → b for a boolean b, `b != 0` otherwise; `wrap (extend x)` → x; two sign extensions → the narrower one;
  - `select (c, x, x)` → x; a constant condition picks its arm; `select (eqz c, x, y)` → `select (c, y, x)`;
  - f32/f64 add and mul only get the operand order (bit-identical, NaN results are canonical on both sides).

  `ircCanonCFG` runs between `irLower` and `irDominators`. It strips `eqz` / `!= 0` / `== 0` from branch conditions by swapping the targets (also the branch hint), turns constant conditions and branches with equal targets into jumps, forwards edges through empty blocks that only jump, as long as the path is straight (each block has one predecessor, same frame, never into an inlined body), splits conditional edges into short loop latches so latch duplication applies, and puts the variable's own read first in `v = y op v` recurrences.
- `src/ir_canon_laws.clvr`: 45 laws (41 `bv`, 4 Lean), listed under *Verification*.
- `src/ir_build.clvr`: three operator constructors in `irLower` call the canonicalizing ones; `irBuildFunc` calls `ircCanonCFG`.
- `src/ir_opt.clvr`: `irRepairCFG` is no longer private.
- `tests/conformance/run_jit_diff.py`: new adversarial group `canon_cfg` (1,431 calls), described under *Verification*.

The canonicalizer matches only operators and graph shapes. It reads no module name, hash or corpus property. The rewrites are the ones any compiler's instruction combiner does (LLVM's InstCombine puts constants on the right and turns `sub` of a constant into `add` the same way).

## Open issues

- **zig-csv-columnar on Zen 5, balanced: +22.9%** (551.7 → 677.8 µs; jit_bench pinned to core 2: 548 → 650 µs, reproducible). The x86_64 code of the hot loops is shorter: the xor pairs are gone, the 64x64 high multiply is one `mulx`, and a stack reload in the loop disappears. No instruction in the new code does more work. `perf` is not installed on the host, so the cause is not known; code placement (loop alignment, µop cache) is the main suspect. On M5 the balanced workload is +6% to +27% depending on the session, +9.3% in the 3-way session; public is −6% to +2%.
- **moonbit-csv-agg on ARM64, balanced: +18%** (+0.9% on Zen 5). Latch-edge splitting makes latch duplication copy a latch into the arms of an `if` that if-conversion used to turn into a `csel`; the loop now has three back edges and a branch. Without splitting it is +0.4%, but moonbit-markdown-lexer on Zen 5 then loses most of its gain (0.705 → 0.853). A fix would keep the edge of an if-convertible triangle unsplit; it is not done.
- utf-as-encode balanced (+6.9%) and moonbit-markdown-lexer public (+8.2%) are slower on Zen 5. On M5 they are −7.0% and −2.8%. Not investigated.
- Not done from the brief: no region-split guard and no `IR_MAX_INSTS` guard; the size limits stay as they were. `i32.wrap_i64 (i64.extend_i32_*)`, `(x == 0) == 0` and `select (c, x, x)` are handled; `x * 2^k → x << k` and other strength reductions are left to the post-SSA simplifier.

## Verification

All of it on the final tree, except where a base run is named for comparison.

- **No trap sites, no `unsafe`, no heap, no FMA.** `tools/jit_gate.py safety` with CleverLang 0.3.2 (`cleverlang-032-switch`): `clever c --require-noabort` for `src/jit_api.clvr`, `src/jit_x86_64_api.clvr` and `src/api.clvr` passes, `clever checks` reports 0 sites, the trust report 0 trap sites, every export is `@noabort(strict)`, and the generated C has no trap, exit, allocator or `fma` call and has `#pragma STDC FP_CONTRACT OFF`. `src/ir_canon.clvr`: 14 functions, 0 trap sites, 0 `unsafe`, 0 heap. The gate ends with `safety: FAILED` because of nine "attribution failed" lines (`ir_avx`, `ir_neon`, `jit_simd128_*`, `jit_stack`, `jit_wide_arith`); base `70537e6` prints the same nine lines, byte for byte.
- **Laws.** `tools/verify_all_proofs.sh src/ir_canon_laws.clvr`: 45/45 proven (41 bv, 4 Lean), 0 failed, 0 vacuous, 0 guard-never-true. By section: operand order 6 (predicate swap for both widths, swap/negation involutions, commutativity including the Lean ring proofs for mul), subtraction of a constant 3, identities and absorbing constants 7 (shift counts modulo width, every neutral and absorbing constant of every folded operator, completeness of the table), reassociation 6 (add/and/or/xor/mul of both widths), equal operands 3, boolean and conversion chains 12 (eqz of comparisons, eqz-eqz on booleans and non-booleans, wrap of extend, sign-extension pairs, folded unary results stay zero-extended), selects and branches 4 (select on eqz, branch on eqz, branch on `== 0`/`!= 0`, i64 conditions keep their 64-bit test), control-flow edges 4 (forwarding through an empty block preserves the path, frames match, deeper blocks are refused, constant branches). The proofs are stated against `ircEval`, which is built from the interpreter's primitives in `src/ops.clvr`.
- **Differential testing, ARM64 (M5 Max).** `tests/conformance/run_jit_diff.py --fuzz 2000` with seeds 21, 7 and 1234: 108,124 calls each, **0 disagreements**. The new `canon_cfg` group: 1,431 calls, all agree. It covers every rewrite at its edge values (wrap-around in reassociation, shift counts at and above the width, all 20 integer predicates with a constant on the left and with equal operands, eqz chains on non-boolean values, wrap/extend and sign-extension pairs), branch conditions (eqz, `== 0`, `!= 0`, i64 conditions with only high bits set, constant conditions, empty and else-only arms), loop latches reached by conditional edges, and a loop whose body starts with an inlined call. That last case found a bug during the track: forwarding an edge into an inlined frame made the callee's entry the rotated loop's header, and the loop never ended. Forwarding now never crosses a frame (law `irc_forward_frames`).
- **Differential testing, x86_64 (Zen 5).** The same suite against `out/jit_test_x86_64` with seeds 21, 7 and 1234: 108,124 calls each, **0 disagreements**, `canon_cfg` 1,431/1,431.
- **unkernel.** `tools/build_unkernel.sh` and `tests/conformance/test_unkernel.py --require`: 19/19 pass (cold and warm start, cache checks, snapshots, mounts, shell, 4-CPU SMP). Cold engine-ready was 4.6 s in that run, above the 3.0 s target. It is load: with load average 14–36, three alternating cold starts measured base 4.83 / 3.70 / 3.29 s and this branch 3.85 / 3.77 / 3.23 s. The target can't be checked on this machine until it is quieter.
- **Code identity.** The final tree and the `nocost` build compile all 150 dumpable images of both corpora to byte-identical x86_64 code, and all 80 images jit_bench can run per corpus to byte-identical ARM64 code. (The final tree keeps the inliner's 256-word frame maps; `nocost` had the 512-word maps of the removed cost model.)

## Measurement notes

- Zen 5 (`clevergcp`, AMD EPYC 9B45): `wasmfyi run --pin-cpu 3 --launches 5 --max-launches 5 --iters 10 --target-err 0`, public from `~/wasm-fyi-bench-zen5/corpora`, balanced from `~/ocorp-balanced-zen5`. Other sessions' jobs were seen on cores 0, 1 and 6; per-run geomeans of one build stayed within ±0.5% except two public runs.
- M5 Max: load average 10–36 from other sessions throughout. One session (T4) ran `pkill -f wfy_abba.sh` and `pkill -f "wasmfyi run -e clever-wasm-jit"` while this track's first ABBA run was going; that run was lost and later scripts used other names. The first public ABBA run that survived (new vs base, 4 rounds, 15 runs) gave −3.70% with per-run geomeans from 183 to 305 µs; it is not used.
- `m2pair.py` drives the wasm.fyi adapter protocol (compile, instantiate, call with 2 warm-up calls and 11 samples) and launches the builds of one workload back to back in rotating order; every result is checked against the manifest's expected value.
- `jit_bench` runs 80 of the 152 workloads per corpus on ARM64 (the others need imports or exit at load); code-size figures cover those 80. Of these, 77 public and 80 balanced images change with this branch. ARM64 code size over them: public −0.09%, balanced −0.70%.
- The interleaved runs used ARM64 builds of the ablation variants made by editing copies of the tree. They are in the session scratchpad and not part of the branch.
