# ARM64 on Apple M5 Max

Measured on 16 December 2026, starting from `79e6525b3567`. Results are local. The original public target was below 170 µs, later tightened to 165 µs. The ten-workload target was below 0.65× Wasmtime Speed, against the historical 0.77×. No result for JavaScriptCore is extrapolated from another run.

## Findings

* Seed 21 now passes. All 31 differential runs and both 152-workload checksum sets agreed. The safety wrapper still reports two x86 attribution errors, detailed under Verification.
* In direct comparisons with the starting commit the full-suite geomeans changed by −0.272% public and +0.042% balanced. The official five-launch JIT results were 239.39 and 239.48 µs respectively. Neither met the latency target. In a separate interleaved comparison the JIT took 7.27% less time than V8 on public and 1.77% more on balanced.
* The ten-workload suite took 18.26% less time in the paired comparison with the original JIT. The first rotated run measured 0.829× Wasmtime Speed. After validation finished, the repeat measured 0.751× Wasmtime Speed and 0.926× V8, with crc32 at 101.17 µs and quicksort at 42.12 µs. Only the repeat beat the historical ratio. Neither run reached 0.65×.
* The new NEON prefix accelerated focused loops but did not match the full corpora. The packed stack counters apply to eligible Tier 2 self-recursion. The shared call ABI and the Tier 1 fib implementation remain unchanged.

## The seed 21 failure

The default 400 modules miss the failure. Running the original binary through 2,000 modules isolates three memory mismatches in zero-based module 864. All four calls returned 2. The call with arguments `1 7 116 1` was one of the three incorrect stores. Module 1394 adds four result mismatches. Forcing only Tier 1 in a diagnostic build fixed both modules. Reducing the first module to `phi_address` in the adversarial suite reproduces the incorrect memory on the original binary with arguments `1 7`.

Tier 2 reused flags when the preceding IR value defined the select condition and the preceding machine word looked like a CSET into its register. A phi at the start of a block generates no word. The last word of the preceding block could therefore match even when a different predecessor bypassed that comparison. In the original module the load path jumped to CSEL at word 165, bypassing CMP and CSET at 163–164. The select used stale NZCV and picked the wrong store address.

`irSelect` now requires a word in the current block before inspecting it. At the join, the generated code compares the actual phi against zero. The reduced test changes from `match=0 mem=0` to `match=1 mem=1`. The original baseline also failed in modules 2/646, 4/1229, 5/678, 18/1624, 27/786 and 30/149 (seed/module). The block-local fix alone resolved all eight modules.

## Changes and limits

* The ARM64 emitter uses LDUR/STUR for unaligned positive offsets through 255 when a scaled immediate cannot represent the address. This removes a scratch constant without changing the effective address. Larger offsets still use the register path. Existing UXTW and scaled-index selection still requires a non-wrapping address proof. A signed extension of an arbitrary Wasm32 pointer would change its address.
* Comparisons against zero can branch with CBZ/CBNZ or test the sign bit via TBZ/TBNZ. Branch displacement checks remain active. A final return falls through to its epilogue only when there are no pending copy stubs.
* Single-use producers in the same block can become EXTR, BFI/BFXIL, EON, CSNEG or widening multiply-add/subtract. The emitter verifies the actual instruction before removing it. BFI/BFXIL require the destination to contain the retained bits. Widening products require both inputs to have the same extension. Existing integer flag, carry, CCMP, shifted ALU and bitfield paths remain in place.
* Leaf loops can keep a rematerialized integer multiplier or store payload in an unused x8–x14. The allocation is reported in the caller-clobber mask. A still-valid spill cache entry can supply a GPR operand directly, excluding scratch registers. Existing full-width GPR moves, frame elision, paired saves and single-load restores are preserved. This did not eliminate frame traffic across the corpus.
* The existing Tier 1 bytecode matcher already handles many numeric kernels. The new Tier 2 pass recognizes a ring of one, two or four identical SSA blocks with a byte pointer, unsigned upper bound parameter and optional accumulator. It accepts f32, f64 and i32 dot products and scaled updates, plus counts of bytes equal to a constant. It checks every operation, every cloned recurrence and the back edge. It requires register-resident state, a common induction variable and aligned static displacements. The runtime pointer can be unaligned.
* Each iteration of the prefix processes 16 bytes, or 32 for f64. The guard proves the whole prefix fits the declared memory minimum and leaves at least one original scalar iteration for exact live-outs. The ordinary code handles short ranges, wrapping pointers and potential traps. Offset separation rules exclude a store feeding a later lane. Q loads/stores use LDR/STR. CMEQ, USHR and ADDV count matching bytes. Integer products reduce modulo 2³². FP multiplication and addition round separately. Dot products add lanes in order under the existing default-NaN mode. No floating-point contraction or reassociation was introduced.

## Recursive calls and control flow

I dumped the images with `jit_bench --dump` and decoded the little-endian words with LLVM MC for AArch64. The instruction offsets below are byte offsets in these images. They may change with layout. The source contains no checks for specific modules, function names, data values or benchmark identifiers.

* The shared optimizer can duplicate a latch before its small-diamond pass. The ARM64 pass runs after shared optimization and before register allocation. It can merge pure integer arms up to four instructions long, with no speculative memory operations, calls or traps. Single-entry arms must converge, either with jumps or with the same comparison opcode and both successors in the same order. A triangle may go straight to the join on one side. Up to four phis can receive selected values while retaining other predecessors. A duplicated latch compares the selected operands. Use counts and dominance are recomputed. A first implementation reran whole-function value numbering after rebuilding the CFG, which had cleared loop memory-write flags. That incorrectly reused loads across stores. The `reload` test reproduces this with equal input and output addresses. The final pass shares only identical adjacent selects and runs dead-code elimination.
* A single-use AND mask can feed TST. An increment or complement of one arm can feed CSINC or CSINV. Two adjacent selects of the same integer comparison can share flags. When the two arms are a shift and a masked XOR of that shift, the mask is selected first. The remaining EOR can then absorb the shift. In crc32 the bit-dependent TBZ is gone. The two MADD constants are loaded once at 0x1c4 and 0x1c8. The inner loop starts at 0x26c.

```asm
add  w4, w4, #1
tst  w3, #1
csel w5, w1, wzr, ne
eor  w3, w5, w3, lsr #1
cmp  w4, #8
b.lo #-20
```

* The baseline quicksort image was byte-identical to a diagnostic Tier 1 build. Forcing the rejected Tier 2 allocation showed two parameter spills and a 128-byte frame after recursive inlining. The ARM64 frontend now temporarily marks the function being compiled as unavailable for inlining into itself. The normal cost check stays active. The final recursive function uses a 64-byte frame for preserved registers and LR. There are no spill slots. Neither scan carries an index through CSEL. The swap uses the same computed addresses for loads and stores. The scaled index is still formed with a 32-bit shift when Wasm wrapping cannot be excluded.
* With only direct self-calls, no inlined frames, no depth reads and an available callee-saved GPR, the public entry checks both limits and packs biased counters in that register. Each child adds one to logical depth and the frame plus surviving operands to the high halfword. TST of 0x80008000 checks both overflows. The cold path gives depth traps precedence and publishes exact counters for the interpreter on possible value-stack exhaustion. It restores the previous context when that call returns. The public context is unchanged throughout the fast path. Normal recursion still saves registers on the machine stack. A tail call returning its own value or no value branches past the frame setup and reruns parameter copies and local initialization. It consumes exactly the same logical stack budget. In quicksort, x24 holds both counters, the first call targets 0x1cc and the second branches to 0x1e0. The two recursive fast paths have no context counter loads or stores.
* This is a private calling convention. Cross-function and indirect calls, larger signatures, helper calls and Tier 1 keep the shared context ABI. In particular, the short recursive fib function goes straight to the separate Tier 1 emitter in `arm64_fn.clvr`, outside the permitted files. Its image was byte-identical before and after. The implementation does not remove counter traffic from every non-leaf function.

## Verification

| Check | Result |
|---|---|
| Differential suite, 2,000 modules per seed | 72,429/72,429 per seed, 2,245,299/2,245,299 total, 0 fuel skips |
| Seeds | 1 through 30 and default 20261209 |
| Compatibility build, seed 21, 2,000 modules | 72,429/72,429 |
| JIT proofs | 148/148 (141 BV, 6 Lean, 1 kernel data script), 0 vacuous |
| Fortress proofs | 156/156 BV, 0 vacuous |

Each seed repeated the fixed suites as well as its 8,000 random calls. The focused stream and integer tests add 296 calls, plus the separate phi regression and 75 additional control-flow and alias cases. The regenerated JIT proof manifest is checked in. Both files passed the independent vacuity sweep with no never-true guards.

The machine was an Apple M5 Max, Darwin 27.3.0 arm64, 18 logical CPUs. The primary compiler was the requested `cleverlang-032-switch/.lake/build/bin/clever`, revision `6454ad1e`, SHA-256 `acb80f6d618d5b02100bae8cc4f329a3bb9a1f3f6f7849c6bb7d1a14d09be1c1`. Its banner still reads `0.3.0`, as do the version constants in that worktree. No stock compiler was used. The compatibility compiler was `cleverlang-031-flow-switch` at `3ad9a6a7`, SHA-256 `16b7635b0ccf23cbde7039184367da1b71ff9393d834070df3e3327bc0a127c9`.

* Both generated JIT units passed `--require-noabort` and `clever checks src/jit_api.clvr` reported zero sites. The primary trust report had zero trap sites and 5/5 strict exports. The gate's scanner found zero unsafe tokens and zero heap constructs across 67 CleverLang files, excluding comments and strings. It found no trap, abort, exit or allocator calls in either generated C unit.
* **Gate caveat.** The unmodified `python3 tools/jit_gate.py safety` exits 1. It globs `ir_x86_64.clvr` and `ir_x86_64_laws.clvr` as required sources for the ARM64 translation unit. Its only two complaints were missing function attribution for those files. Neither appears in the ARM64 trust report. No gate or x86 source was changed.
* The register and immediate load/store laws now test all bit patterns. Legal inputs round-trip exactly. For oversized inputs the decoded field must match the corresponding low bits. This removes a sparse guard that the sampler missed in an earlier run, though the solver found a valid witness. The 26 new bit-vector laws cover packed depth limits, private branch offsets, merged latch comparisons, selection of conditional increments and complements, register fields, select and branch conditions, bit joins, extended operands, scratch exclusions, address limits, aliasing, byte counting and ordered lane selection. The FP laws check encodings and lane order. Arithmetic relies on architectural IEEE operations, with differential coverage for exceptional operands. These local proofs do not establish correctness of arbitrary generated control flow or model the entire floating-point unit.

## Static profile

Complete public JIT images fell from 3,572,696 to 3,562,476 words (−0.286%). Ten images were byte-identical. These counts include cold paths, trampolines and embedded data. They are static instruction-mask counts. They do not measure dynamic loads or hardware counters. SP counts include single unsigned-immediate loads/stores based on SP, including saves and restores. MOV counts include MOVZ and MOVK. CMP counts are zero-immediate SUBS to the zero register.

| Workload | Words before | Words after | SP accesses | MOVZ/K | CMP zero |
|---|---:|---:|---:|---:|---:|
| engines/moonbit-bst-map | 1478 | 1486 | 88 → 88 | 147 → 146 | 4 → 4 |
| compute/box2d-lite-stack | 13935 | 13793 | 1158 → 1155 | 1217 → 1197 | 189 → 147 |
| graphics/zig-qoi-raster | 663 | 663 | 12 → 12 | 104 → 104 | 0 → 0 |
| serialization/zig-csv-columnar | 694 | 688 | 8 → 8 | 100 → 100 | 4 → 0 |
| text/utf-as-encode | 886 | 882 | 16 → 16 | 93 → 93 | 9 → 3 |
| dsp/realfft-stft-bins | 97490 | 97488 | 19659 → 19659 | 6746 → 6744 | 516 → 498 |
| polybench/gemm | 1421 | 1421 | 60 → 60 | 181 → 181 | 0 → 0 |
| polybench/jacobi-1d | 1371 | 1371 | 36 → 36 | 169 → 169 | 0 → 0 |

The map's call-heavy paths save callee registers and update depth. The new image adds eight words with unchanged SP traffic. The CSV conversion loop still includes a multiply by 10, carry handling and multiple tests per digit. The raster and UTF encoders have few SP accesses. The raster image was byte-identical, so a timing swing there cannot be credited to instruction selection. Box2D and realfft have many more stack references. The number of SP-based single loads and stores fell by 106 across the suite, while the count of ADD-immediate instructions targeting SP rose by 20. GEMM and Jacobi retain the existing vector machinery.

The new prefix was absent from the public and balanced images. A scan of all 304 emitted images found none of its fixed-register CMEQ or vector multiply words, and no scalar FMADD-family or vector FMLA/FMLS words. Focused test disassembly showed the new prefix, EXTR, BFI/BFXIL, EON, CNEG and all four widening multiply-accumulate/subtract forms.

## Measurement protocol

The public manifest came from the local wasm.fyi checkout at `3756a790` (manifest SHA-256 `e6f568a117c470e3cbff56f7e4d02fec76e186ca0a3ffdda6a6710cd05b08520`). For balanced, the wasm-fyi/ocorp repository at `8799abdb` builds a binary named `oscorp`. Batch generation used `--level balanced --seed 2026` on that manifest (output SHA-256 `6ebcb641ea8b62679ea33fa6f85fcb9248c6683baffb2edca8141cc70791a055`).

Both binaries used the same adapter source and native CPU flags, with Clang -O3 for the JIT and interpreter and -O2 for the adapter. The ABBA harness launched a fresh adapter process per letter, compiled and instantiated the workload, warmed up five calls, and took the median of ten in-process timings. Host-to-Wasm used 10,000 calls per sample as in the official runner. Each workload ran three ABBA rounds. Each build's workload estimate is the median of its six process medians. Every launch checked the input hash, JIT tier and expected result bits. Times are geometric means across workloads. Percent change is 100 × (after / before − 1). A win means a strictly lower time, including differences inside timing noise. Load triples are the one-, five- and fifteen-minute system averages.

### Reproduction

With the selected compiler in `CLEVER_BIN`, the native runner in `out/jit_test`, and WABT on PATH, the core checks can be repeated with

```sh
export CLEVER_TV=strict
"$CLEVER_BIN" c src/jit_api.clvr --require-noabort -o out/jit/cw_jit.c
"$CLEVER_BIN" checks src/jit_api.clvr
for seed in $(seq 1 30) 20261209
do
  python3 tests/conformance/run_jit_diff.py --jit-test out/jit_test --fuzz 2000 --seed "$seed" || exit 1
done
for unit in jit_laws formal_fortress_laws
do
  "$CLEVER_BIN" prove "src/$unit.clvr" -o "out/$unit.proofs.json" --cache out/prove-cache || exit 1
  "$CLEVER_BIN" laws "src/$unit.clvr" --vacuity || exit 1
done
```

For the paired measurements, the adapter command was `wasmfyi-clever-wasm --backend=jit`. Each launch received three JSON lines over stdin. The first request was `compile` with the absolute Wasm path, the second `instantiate` with module_id `m1` and the manifest's imports, and the third `call` with instance_id `i1`, the manifest's export and args, samples 10, warmup 5 and repeat 1 or 10,000. The measurement used `samples_ns` from the call response. The separate V8 comparison used the same requests and the flags and arguments from the `turbofan` entry in `adapters/v8/adapter.json`.

## Paired results

| Set | Checksums | Before, µs | After, µs | Change | Wins / losses / ties |
|---|---:|---:|---:|---:|---:|
| Public | 152/152 | 255.1835 | 254.4896 | -0.272% | 86 / 64 / 2 |
| Balanced | 152/152 | 264.3310 | 264.4419 | +0.042% | 84 / 64 / 4 |

Public load moved from 16.38 / 22.97 / 21.46 to 14.48 / 21.15 / 20.88. Individual round changes were -0.14%, -0.20%, -0.71%.

Balanced load moved from 14.48 / 21.15 / 20.88 to 13.11 / 19.42 / 20.25. Individual round changes were -0.13%, +0.02%, +0.41%.

## Official wasm.fyi runs

The isolated CLI runs used the final adapter in a separate directory for each manifest. The invocation was `wasmfyi run -e clever-wasm-jit -c public --launches 5 --max-launches 5 --iters 10 --target-err 0 --no-save --json`. Adaptive launch increases were disabled. These runs use the CLI’s own timing and filtering policy. They are independent of the before/after ratios above.

| Set | Checksums | Steady geomean, µs | Starting load | Ending load |
|---|---:|---:|---|---|
| Public | 152/152 | 239.3933 | 13.11 19.42 20.25 | 11.50 18.54 19.90 |
| Balanced | 152/152 | 239.4788 | 11.50 18.54 19.90 | 14.59 18.41 19.79 |

## Comparison with V8

The direct V8 comparison used the same ABBA procedure, replacing the baseline engine with the wasm.fyi V8 adapter in its eager optimizing mode. The order was V8, final JIT, final JIT, V8. Times include the entire 10,000-call batch for the host-to-Wasm workload, matching the CLI. Each launch checked its result. The official runs measured the two engines at different times. Use the interleaved numbers for relative speed.

| Set | V8 paired, µs | JIT paired, µs | JIT / V8 | JIT wins / losses / ties | V8 official 5×10, µs | JIT official 5×10, µs |
|---|---:|---:|---:|---:|---:|---:|
| Public | 240.0248 | 222.5831 | 0.9273× | 108 / 44 / 0 | 255.0700 | 239.3933 |
| Balanced | 302.0011 | 307.3608 | 1.0177× | 71 / 81 / 0 | 218.5542 | 239.4788 |

The CLI used `-e v8-turbofan` for V8. Node v24.14.1 reported V8 13.6.233.17-node.44. Both engines returned 152/152 expected checksums on both manifests.

Public paired load moved from 14.59 / 18.41 / 19.79 to 10.23 / 15.58 / 18.49. Official V8 load moved from 16.79 17.23 19.25 to 9.74 14.81 18.08.

Balanced paired load moved from 10.23 / 15.58 / 18.49 to 13.10 / 15.03 / 17.80. Official V8 load moved from 9.74 14.81 18.08 to 7.60 12.51 16.81.

## Ten-workload comparison

The published 0.77× baseline is the historical JIT / Wasmtime Speed time ratio. I ran `python3 bench_latest/run.py --rounds 5 --iters 41 --warmup-ms 100 --engines clever-jit,v8-node,wasmtime-speed --no-write` using Node with Liftoff disabled and Wasmtime 51.0.1. Each engine column shows the minimum of five rotated launch medians. All 150 cells matched. The paired columns separately compare the original and final `jit_bench` with three ABBA rounds using the same 100 ms warmup and 41 calls per launch. They show medians over six launch medians per build. All 120 paired cells matched. Times are in µs.

| Workload | JIT | V8 | Wasmtime Speed | Paired before | Paired after | Change |
|---|---:|---:|---:|---:|---:|---:|
| fib | 961.42 | 762.38 | 1105.12 | 842.792 | 859.813 | +2.020% |
| sieve | 70.12 | 81.33 | 74.92 | 68.959 | 91.730 | +33.021% |
| sha256 | 14.88 | 13.96 | 13.96 | 19.125 | 19.500 | +1.961% |
| crc32 | 99.58 | 222.79 | 371.92 | 543.583 | 187.354 | -65.534% |
| quicksort | 62.33 | 58.50 | 75.42 | 215.770 | 135.021 | -37.424% |
| memscan | 5.88 | 6.17 | 6.04 | 7.771 | 7.833 | +0.811% |
| bsearch | 82.54 | 74.42 | 141.75 | 214.521 | 114.980 | -46.402% |
| chacha20 | 5.88 | 4.83 | 5.33 | 8.208 | 7.292 | -11.160% |
| matmul_i32 | 8.62 | 7.46 | 7.96 | 13.396 | 13.354 | -0.310% |
| json_scan | 4.46 | 3.71 | 3.79 | 5.250 | 4.896 | -6.743% |
| Geomean | 30.44 | 30.48 | 36.73 | 51.268 | 41.907 | -18.258% |

Using the printed timings, JIT / Wasmtime Speed was 0.829× and JIT / V8 was 0.999×. The rotated run’s one-minute load moved from 18.48 to 16.83. Paired load moved from 16.83 / 23.40 / 21.58 to 16.38 / 22.97 / 21.46.

The paired ten-workload change was dominated by crc32, quicksort and binary search. The fib, sieve, memscan and chacha20 images were byte-identical. Their timing differences, including the large sieve swing, illustrate scheduler and frequency noise. A different machine load can also change the absolute times from the published run. The quicksort image grew from 273 to 331 words including the new cold handler. The crc32 image shrank from 200 to 189 words.

### Repeat after validation

I repeated the same five-round command after the proof checks and corpus runs finished. This second run also matched all 150 cells. Its one-minute load moved from 10.12 to 10.34. Both runs are reported independently.

| Workload | JIT, µs | V8, µs | Wasmtime Speed, µs |
|---|---:|---:|---:|
| fib | 749.33 | 770.21 | 1067.46 |
| sieve | 58.04 | 81.25 | 71.04 |
| sha256 | 10.21 | 10.38 | 10.83 |
| crc32 | 101.17 | 220.17 | 305.62 |
| quicksort | 42.12 | 40.38 | 74.88 |
| memscan | 5.92 | 6.00 | 6.08 |
| bsearch | 62.00 | 59.25 | 99.17 |
| chacha20 | 4.42 | 3.92 | 4.75 |
| matmul_i32 | 6.08 | 5.67 | 6.17 |
| json_scan | 3.58 | 3.17 | 3.54 |
| Geomean | 24.13 | 26.06 | 32.14 |

The repeat JIT / Wasmtime Speed ratio was 0.751× and JIT / V8 was 0.926× using printed timings.

## Focused stream timings

These are separate test loops from `adv_arm_streams`, scaled to the indicated byte range. For the numeric loops the input offsets are zero and the range length. For scaled updates the destination starts at twice the length. Each build ran ten fresh processes in five ABBA rounds, with five warmups, ten samples of 50 calls and a median of process medians. The interpreter checked each function on both binaries. Results are microseconds per call. The larger offsets can trigger indexed-address lowering and prevent a match. Results include those cases.

| Range | Loop | Before | After | Change |
|---|---|---:|---:|---:|
| 4 KiB | count | 1.36104 | 0.14708 | -89.19% |
| 4 KiB | dot_i32 | 0.42688 | 0.14395 | -66.28% |
| 4 KiB | axpy_i32 | 0.40146 | 0.13979 | -65.18% |
| 4 KiB | dot_f32 | 1.06167 | 0.78082 | -26.45% |
| 4 KiB | axpy_f32 | 0.36438 | 0.14084 | -61.35% |
| 4 KiB | dot_f64 | 0.59916 | 0.46750 | -21.97% |
| 4 KiB | axpy_f64 | 0.20167 | 0.12188 | -39.57% |
| 16 KiB | count | 4.93417 | 0.41480 | -91.59% |
| 16 KiB | dot_i32 | 1.48708 | 1.47792 | -0.62% |
| 16 KiB | axpy_i32 | 1.51584 | 1.51166 | -0.28% |
| 16 KiB | dot_f32 | 4.11479 | 4.08688 | -0.68% |
| 16 KiB | axpy_f32 | 1.35270 | 1.36021 | +0.55% |
| 16 KiB | dot_f64 | 2.06583 | 1.56271 | -24.35% |
| 16 KiB | axpy_f64 | 0.68854 | 0.68708 | -0.21% |

4 KiB load moved from 16.38 / 22.97 / 21.46 to 16.38 / 22.97 / 21.46.

16 KiB load moved from 16.38 / 22.97 / 21.46 to 16.38 / 22.97 / 21.46.

## Follow-up on public outliers

I repeated the three largest increases and three largest decreases from the public ABBA run, plus the map and realfft workloads, using 12 ABBA rounds each. Columns show the original three-round change and the separate repeat. The main table retains every original result.

| Workload | Original change | Repeat before, µs | Repeat after, µs | Repeat change |
|---|---:|---:|---:|---:|
| crypto/xxhash-xxh3 | +29.514% | 105.781 | 105.708 | -0.069% |
| dsp/dr-wav-decode-mix | +18.889% | 193.114 | 192.865 | -0.129% |
| dsp/realfft-stft-bins | -3.325% | 281.854 | 278.531 | -1.179% |
| dsp/zig-fft-equalizer | -13.236% | 407.552 | 404.052 | -0.859% |
| engines/moonbit-bst-map | -3.097% | 843.490 | 852.375 | +1.053% |
| serialization/ciborium-cbor-roundtrip | -15.019% | 283.719 | 266.406 | -6.102% |
| serialization/cjson-twitter-roundtrip | -14.241% | 424.021 | 427.875 | +0.909% |
| serialization/yyjson-patch-merge | +27.255% | 197.364 | 196.656 | -0.359% |

Repeat load moved from 12.38 / 14.85 / 17.72 to 11.78 / 14.69 / 17.65.

The initial increases of 29.51% for xxHash and 27.26% for yyjson patch merge shrank to differences under 0.4% on repeat. The map moved from a 3.10% improvement to a 1.05% regression. These results do not establish a consistent speedup on those workloads.

## Per-workload ABBA medians

All times are in µs. The two change columns use unrounded medians.

| Workload | Public before | Public after | Δ | Balanced before | Balanced after | Δ |
|---|---:|---:|---:|---:|---:|---:|
| calls/host-to-wasm | 59.823 | 59.760 | -0.105% | 75.812 | 76.489 | +0.893% |
| calls/wasm-to-host | 2136.188 | 2203.927 | +3.171% | 2505.834 | 2580.531 | +2.981% |
| compression/as-lz77-codec | 235.489 | 226.281 | -3.910% | 277.583 | 271.167 | -2.312% |
| compression/brotli-web-roundtrip | 1165.968 | 1207.354 | +3.549% | 1689.344 | 1669.947 | -1.148% |
| compression/flate2-deflate-compress | 1604.635 | 1635.396 | +1.917% | 1562.552 | 1520.125 | -2.715% |
| compression/flate2-deflate-decompress | 1017.208 | 1033.718 | +1.623% | 946.812 | 939.167 | -0.808% |
| compression/heatshrink-stream | 511.312 | 504.917 | -1.251% | 458.125 | 461.604 | +0.759% |
| compression/lz4-compress-text | 221.604 | 239.104 | +7.897% | 214.552 | 215.864 | +0.612% |
| compression/lz4-decompress-text | 1757.323 | 1704.365 | -3.014% | 1916.771 | 1873.843 | -2.240% |
| compression/lz4-flex-block-codec | 811.312 | 808.740 | -0.317% | 628.979 | 734.771 | +16.820% |
| compression/lz4-hc-compress | 310.719 | 309.114 | -0.516% | 281.969 | 297.802 | +5.615% |
| compression/miniz-deflate | 322.438 | 307.208 | -4.723% | 313.520 | 313.708 | +0.060% |
| compression/miniz-inflate | 732.656 | 735.719 | +0.418% | 621.042 | 572.396 | -7.833% |
| compression/snap-snappy-codec | 917.333 | 922.958 | +0.613% | 752.990 | 751.208 | -0.237% |
| compression/tinygo-flate-decompress | 277.677 | 276.646 | -0.371% | 348.792 | 322.219 | -7.619% |
| compression/zig-huffman-codec | 2425.094 | 2298.917 | -5.203% | 3301.667 | 3238.896 | -1.901% |
| compression/zig-lzss-codec | 229.000 | 242.385 | +5.845% | 340.771 | 339.760 | -0.297% |
| compute/as-bignum-u128-div | 702.021 | 683.385 | -2.655% | 1110.510 | 1082.854 | -2.490% |
| compute/as-bignum-u256 | 62.541 | 63.427 | +1.416% | 91.031 | 91.302 | +0.297% |
| compute/box2d-lite-pendulum | 248.385 | 259.302 | +4.395% | 344.167 | 343.719 | -0.130% |
| compute/box2d-lite-stack | 694.406 | 666.844 | -3.969% | 895.750 | 957.000 | +6.838% |
| compute/moonbit-nbody-sim | 991.417 | 999.938 | +0.859% | 1326.833 | 1339.229 | +0.934% |
| compute/nalgebra-svd-solve | 283.135 | 283.875 | +0.261% | 409.178 | 408.803 | -0.092% |
| compute/num-bigint-rsa-modpow | 3553.792 | 3515.302 | -1.083% | 5008.948 | 5188.500 | +3.585% |
| compute/zig-sparse-cg | 543.146 | 547.073 | +0.723% | 826.281 | 788.989 | -4.513% |
| crypto/aes-gcm-seal-open | 826.229 | 805.000 | -2.569% | 1168.458 | 1154.677 | -1.179% |
| crypto/as-sha256-merkle | 355.708 | 357.302 | +0.448% | 467.604 | 467.250 | -0.076% |
| crypto/blake3-merkle-hash | 345.146 | 337.510 | -2.212% | 484.906 | 484.031 | -0.180% |
| crypto/chacha20poly1305-aead | 484.292 | 495.698 | +2.355% | 556.938 | 558.750 | +0.325% |
| crypto/ed25519-dalek-verify | 1080.010 | 1108.938 | +2.678% | 1686.333 | 1663.208 | -1.371% |
| crypto/monocypher-blake2b | 587.198 | 572.667 | -2.475% | 691.729 | 699.583 | +1.135% |
| crypto/monocypher-chacha20-poly1305 | 795.218 | 794.292 | -0.117% | 768.458 | 760.479 | -1.038% |
| crypto/monocypher-ed25519 | 855.979 | 856.261 | +0.033% | 1303.604 | 1303.865 | +0.020% |
| crypto/monocypher-x25519 | 1639.968 | 1667.427 | +1.674% | 2294.354 | 2252.865 | -1.808% |
| crypto/moonbit-sha256-hash | 321.677 | 325.656 | +1.237% | 369.875 | 360.625 | -2.501% |
| crypto/sha2-hmac-verify | 453.917 | 464.135 | +2.251% | 471.792 | 466.969 | -1.022% |
| crypto/tinygo-sha256-hmac | 374.437 | 376.125 | +0.451% | 379.156 | 371.469 | -2.028% |
| crypto/xxhash-xxh3 | 191.083 | 247.479 | +29.514% | 169.635 | 170.938 | +0.768% |
| crypto/xxhash-xxh64 | 174.521 | 172.739 | -1.021% | 174.396 | 164.209 | -5.842% |
| crypto/zig-blake3-hash | 558.010 | 554.896 | -0.558% | 544.969 | 548.000 | +0.556% |
| crypto/zig-chacha20-poly1305 | 808.386 | 801.750 | -0.821% | 857.958 | 846.646 | -1.319% |
| crypto/zig-ed25519-verify | 3462.198 | 3484.771 | +0.652% | 17512.177 | 17162.167 | -1.999% |
| crypto/zig-sha256-hmac | 585.761 | 587.302 | +0.263% | 594.677 | 582.333 | -2.076% |
| dsp/dr-wav-decode-mix | 258.635 | 307.490 | +18.889% | 278.427 | 281.229 | +1.006% |
| dsp/kissfft-1d-spectrum | 577.657 | 541.792 | -6.209% | 628.156 | 599.885 | -4.501% |
| dsp/kissfft-real-stft | 230.896 | 227.312 | -1.552% | 221.260 | 232.906 | +5.263% |
| dsp/realfft-stft-bins | 451.458 | 436.448 | -3.325% | 471.489 | 482.250 | +2.282% |
| dsp/rustfft-spectrum | 433.115 | 433.052 | -0.014% | 414.813 | 423.427 | +2.077% |
| dsp/zig-fft-equalizer | 617.489 | 535.760 | -13.236% | 554.698 | 554.667 | -0.006% |
| edge/httparse-request-batch | 514.740 | 501.135 | -2.643% | 483.583 | 486.062 | +0.513% |
| edge/minijinja-template-render | 236.510 | 211.281 | -10.667% | 275.021 | 275.531 | +0.185% |
| edge/tinygo-http-headers | 678.667 | 675.011 | -0.539% | 878.521 | 871.927 | -0.751% |
| edge/tinygo-url-parse | 213.083 | 210.906 | -1.022% | 252.635 | 252.239 | -0.157% |
| engines/as-btree-index | 1723.552 | 1711.688 | -0.688% | 2325.584 | 2351.271 | +1.105% |
| engines/lua-json-parser | 3412.198 | 3413.469 | +0.037% | 5106.541 | 5048.292 | -1.141% |
| engines/lua-nbody-sim | 2722.948 | 2689.240 | -1.238% | 2636.833 | 2836.979 | +7.590% |
| engines/lua-table-sort | 2141.833 | 2076.396 | -3.055% | 1688.260 | 1684.771 | -0.207% |
| engines/moonbit-bst-map | 1021.782 | 990.136 | -3.097% | 1124.073 | 1085.656 | -3.418% |
| engines/moonbit-bytecode-vm | 1387.604 | 1332.417 | -3.977% | 755.052 | 732.927 | -2.930% |
| engines/petgraph-dijkstra-scc | 914.417 | 909.906 | -0.493% | 676.938 | 620.781 | -8.296% |
| engines/roaring-bitmap-query | 1614.760 | 1500.240 | -7.092% | 1241.792 | 1181.510 | -4.854% |
| graphics/as-raytracer-bvh | 56.563 | 57.146 | +1.031% | 50.854 | 50.782 | -0.143% |
| graphics/earcut-triangulate | 263.135 | 260.687 | -0.930% | 278.542 | 277.583 | -0.344% |
| graphics/kurbo-bezier-flatten | 78.490 | 76.000 | -3.172% | 58.917 | 57.552 | -2.316% |
| graphics/lodepng-decode | 1047.521 | 1092.792 | +4.322% | 799.094 | 806.885 | +0.975% |
| graphics/lodepng-encode | 1214.333 | 1216.250 | +0.158% | 1016.240 | 1014.094 | -0.211% |
| graphics/lyon-path-tessellate | 178.542 | 171.812 | -3.769% | 149.552 | 145.302 | -2.842% |
| graphics/meshoptimizer-simplify | 663.063 | 648.000 | -2.272% | 551.469 | 554.063 | +0.470% |
| graphics/meshoptimizer-vertex-cache | 419.979 | 388.781 | -7.428% | 608.552 | 611.156 | +0.428% |
| graphics/moonbit-raytracer | 64.354 | 62.781 | -2.444% | 73.917 | 73.948 | +0.042% |
| graphics/png-encode-decode | 281.917 | 281.239 | -0.240% | 304.396 | 313.281 | +2.919% |
| graphics/qoi-encode-decode | 699.469 | 699.354 | -0.016% | 780.854 | 776.438 | -0.566% |
| graphics/rstar-spatial-knn | 292.688 | 300.479 | +2.662% | 329.396 | 340.083 | +3.244% |
| graphics/stb-dxt-compress | 61.844 | 61.407 | -0.707% | 67.927 | 68.292 | +0.537% |
| graphics/stb-image-decode-png | 642.698 | 634.052 | -1.345% | 694.011 | 705.729 | +1.688% |
| graphics/stb-image-resize | 913.604 | 919.677 | +0.665% | 1002.344 | 998.208 | -0.413% |
| graphics/stb-perlin-terrain | 145.500 | 145.573 | +0.050% | 159.510 | 159.177 | -0.209% |
| graphics/toojpeg-encode | 248.375 | 247.750 | -0.252% | 274.917 | 275.135 | +0.079% |
| graphics/zig-qoi-raster | 428.917 | 440.365 | +2.669% | 556.781 | 538.031 | -3.368% |
| polybench/2mm | 8.114 | 7.990 | -1.534% | 9.167 | 9.229 | +0.679% |
| polybench/3mm | 9.844 | 9.885 | +0.416% | 11.500 | 11.521 | +0.183% |
| polybench/adi | 37.521 | 37.458 | -0.168% | 45.625 | 46.156 | +1.164% |
| polybench/atax | 21.573 | 21.531 | -0.194% | 29.802 | 29.739 | -0.211% |
| polybench/bicg | 17.875 | 17.104 | -4.312% | 26.959 | 26.948 | -0.040% |
| polybench/cholesky | 31.250 | 31.250 | +0.000% | 36.917 | 36.906 | -0.028% |
| polybench/correlation | 11.511 | 11.511 | +0.000% | 14.167 | 14.167 | +0.002% |
| polybench/covariance | 11.542 | 11.500 | -0.364% | 13.625 | 13.625 | +0.000% |
| polybench/deriche | 53.886 | 51.625 | -4.195% | 58.750 | 58.698 | -0.089% |
| polybench/doitgen | 11.833 | 11.552 | -2.373% | 12.750 | 12.760 | +0.080% |
| polybench/durbin | 9.229 | 9.135 | -1.019% | 9.875 | 9.886 | +0.106% |
| polybench/fdtd-2d | 27.958 | 27.979 | +0.074% | 32.833 | 34.157 | +4.030% |
| polybench/floyd-warshall | 115.323 | 112.646 | -2.321% | 124.531 | 125.573 | +0.836% |
| polybench/gemm | 10.906 | 10.791 | -1.054% | 11.031 | 11.021 | -0.093% |
| polybench/gemver | 26.875 | 26.510 | -1.357% | 32.375 | 32.500 | +0.386% |
| polybench/gesummv | 22.271 | 22.708 | +1.963% | 38.375 | 38.375 | +0.000% |
| polybench/gramschmidt | 20.834 | 21.104 | +1.298% | 22.292 | 22.281 | -0.050% |
| polybench/heat-3d | 28.146 | 28.094 | -0.183% | 28.406 | 28.688 | +0.992% |
| polybench/jacobi-1d | 4.333 | 4.416 | +1.910% | 4.625 | 4.625 | +0.000% |
| polybench/jacobi-2d | 20.969 | 20.938 | -0.149% | 27.948 | 27.927 | -0.074% |
| polybench/lu | 41.948 | 41.917 | -0.075% | 45.240 | 45.604 | +0.805% |
| polybench/ludcmp | 28.302 | 28.344 | +0.147% | 31.615 | 31.437 | -0.562% |
| polybench/mvt | 21.718 | 21.052 | -3.069% | 24.645 | 24.656 | +0.044% |
| polybench/nussinov | 25.948 | 27.417 | +5.662% | 34.177 | 34.157 | -0.061% |
| polybench/seidel-2d | 88.011 | 89.812 | +2.047% | 94.239 | 94.219 | -0.021% |
| polybench/symm | 8.896 | 8.917 | +0.239% | 10.406 | 10.396 | -0.096% |
| polybench/syr2k | 14.698 | 14.896 | +1.349% | 15.239 | 15.229 | -0.066% |
| polybench/syrk | 12.146 | 11.906 | -1.974% | 12.834 | 14.167 | +10.391% |
| polybench/trisolv | 7.583 | 7.562 | -0.277% | 10.208 | 10.208 | +0.000% |
| polybench/trmm | 7.583 | 7.562 | -0.270% | 8.000 | 8.010 | +0.128% |
| serialization/as-base64-codec | 252.802 | 253.198 | +0.157% | 285.198 | 285.062 | -0.048% |
| serialization/assemblyscript-json-parse | 176.979 | 176.875 | -0.059% | 213.990 | 232.208 | +8.514% |
| serialization/base64-jwt-codec | 1101.583 | 1049.062 | -4.768% | 1295.010 | 1294.646 | -0.028% |
| serialization/ciborium-cbor-roundtrip | 376.125 | 319.635 | -15.019% | 347.031 | 338.354 | -2.500% |
| serialization/cjson-twitter-roundtrip | 627.958 | 538.532 | -14.241% | 554.594 | 540.969 | -2.457% |
| serialization/csv-sales-aggregate | 206.552 | 213.281 | +3.258% | 142.198 | 140.677 | -1.070% |
| serialization/jsmn-twitter-scan | 838.292 | 836.938 | -0.162% | 641.875 | 649.344 | +1.164% |
| serialization/json-as-twitter-parse | 152.708 | 151.948 | -0.498% | 148.323 | 147.406 | -0.618% |
| serialization/json-as-twitter-serialize | 132.844 | 131.719 | -0.847% | 99.156 | 98.656 | -0.504% |
| serialization/moonbit-json-twitter-parse | 106.521 | 103.313 | -3.012% | 81.083 | 81.834 | +0.925% |
| serialization/postcard-rpc-codec | 171.854 | 182.053 | +5.934% | 117.448 | 118.041 | +0.506% |
| serialization/quick-xml-feed-parse | 610.396 | 614.240 | +0.630% | 409.250 | 413.490 | +1.036% |
| serialization/serde-json-twitter-parse | 306.823 | 292.166 | -4.777% | 259.792 | 258.906 | -0.341% |
| serialization/serde-json-twitter-serialize | 355.979 | 376.021 | +5.630% | 299.448 | 297.885 | -0.522% |
| serialization/tinygo-base64-codec | 419.791 | 411.552 | -1.963% | 289.833 | 290.302 | +0.162% |
| serialization/tinygo-csv-parse | 222.010 | 251.177 | +13.137% | 176.958 | 172.104 | -2.743% |
| serialization/tinygo-json-twitter-parse | 234.406 | 254.458 | +8.554% | 210.771 | 213.552 | +1.320% |
| serialization/toml-manifest-parse | 1908.479 | 1914.157 | +0.297% | 1459.271 | 1456.083 | -0.218% |
| serialization/yyjson-geojson-query | 106.312 | 103.021 | -3.096% | 165.406 | 168.167 | +1.669% |
| serialization/yyjson-patch-merge | 249.458 | 317.448 | +27.255% | 247.146 | 253.760 | +2.676% |
| serialization/yyjson-twitter-parse | 128.261 | 117.083 | -8.715% | 110.698 | 110.209 | -0.442% |
| serialization/yyjson-twitter-serialize | 192.021 | 196.177 | +2.164% | 198.698 | 202.261 | +1.793% |
| serialization/zig-base64-codec | 1340.844 | 1273.562 | -5.018% | 868.698 | 869.635 | +0.108% |
| serialization/zig-csv-columnar | 785.198 | 777.677 | -0.958% | 506.500 | 518.698 | +2.408% |
| serialization/zig-json-twitter-parse | 391.177 | 384.719 | -1.651% | 315.719 | 317.916 | +0.696% |
| serialization/zig-json-twitter-serialize | 753.583 | 699.292 | -7.205% | 648.646 | 645.448 | -0.493% |
| text/aho-corasick-scanner | 1038.406 | 1037.552 | -0.082% | 625.313 | 638.771 | +2.152% |
| text/md4c-gfm-tables | 662.406 | 671.635 | +1.393% | 514.521 | 492.010 | -4.375% |
| text/md4c-markdown-html | 414.541 | 430.365 | +3.817% | 312.500 | 308.344 | -1.330% |
| text/moonbit-csv-agg | 230.136 | 210.729 | -8.432% | 150.573 | 138.458 | -8.046% |
| text/moonbit-expr-eval | 494.427 | 512.292 | +3.613% | 424.698 | 409.396 | -3.603% |
| text/moonbit-markdown-lexer | 189.979 | 190.938 | +0.505% | 205.958 | 187.938 | -8.750% |
| text/nom-http-log-parser | 541.281 | 541.656 | +0.069% | 375.229 | 360.698 | -3.873% |
| text/pulldown-cmark-html | 817.468 | 841.229 | +2.907% | 538.438 | 686.344 | +27.470% |
| text/regex-lite-log-extract | 7277.844 | 7124.011 | -2.114% | 6058.209 | 6082.844 | +0.407% |
| text/similar-text-diff | 1273.115 | 1261.208 | -0.935% | 865.240 | 849.750 | -1.790% |
| text/sqlparser-query-ast | 2868.562 | 2864.625 | -0.137% | 3006.364 | 2992.011 | -0.477% |
| text/tinyexpr-formula-eval | 182.677 | 193.021 | +5.662% | 175.792 | 208.323 | +18.506% |
| text/url-normalize-parse | 611.854 | 633.000 | +3.456% | 623.531 | 620.646 | -0.463% |
| text/utf-as-decode | 424.000 | 431.500 | +1.769% | 380.125 | 368.885 | -2.957% |
| text/utf-as-encode | 596.958 | 528.854 | -11.409% | 751.625 | 733.031 | -2.474% |
| text/wasmparser-module-walk | 1184.125 | 1184.500 | +0.032% | 805.822 | 805.385 | -0.054% |
| text/zig-uri-parse | 214.094 | 229.291 | +7.099% | 139.229 | 137.677 | -1.115% |
