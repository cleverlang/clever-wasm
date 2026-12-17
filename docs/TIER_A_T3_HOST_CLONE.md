# Tier A Track T3: host calls, constant-argument clones, `sret` and single-call-site inlining

Branch `wt-t3-host-abi-clone`, based on `70537e6`. Measured 17 December 2026. The track asked for cheaper calls between host and Wasm, real constant-argument clones, a measured answer on `sret` and other non-inlined call sites, and single-call-site inlining, each kept only if it improves both the Public and the Balanced (`ocorp`) corpus.

| Part | Outcome |
|---|---|
| Host to Wasm | kept; meets the goal |
| Wasm to host | kept; meets the goal on M5 Max, not on Zen 5 |
| Single-call-site inlining | kept on ARM64, where its gain is within noise; removed on x86-64 |
| Constant-argument clones | built on both backends, measured, removed |
| `sret` | prototyped in two forms, measured, removed |
| Larger inline budget for constant arguments | measured, removed |

## Result

Interleaved ABBA runs of `70537e6` and this branch over all 152 workloads of each corpus, with the geomean of per-workload medians. Every call's result was checked against the corpus.

| Suite | `70537e6` | this branch | Δ | Δ without the two `calls/` workloads |
|---|---:|---:|---:|---:|
| Zen 5 Public, 8 rounds, idle, core 3 | 223.99 µs | 222.50 µs | −0.66% | +0.04% |
| Zen 5 Balanced, 8 rounds, idle, core 3 | 231.33 µs | 229.60 µs | −0.75% | −0.00% |
| M5 Max Public, 6 rounds, load 18–23 | 283.88 µs | 283.09 µs | −0.28% | +1.02% |
| M5 Max Balanced, 6 rounds, load 18–23 | 293.43 µs | 289.46 µs | −1.35% | −0.03% |

| Host calls (Public / Balanced) | `70537e6` | this branch | Goal |
|---|---:|---:|---:|
| `host-to-wasm`, M5 Max, lightly loaded | 42 µs | 14 µs | ~15 µs |
| `wasm-to-host`, M5 Max, lightly loaded | 1,400 µs | ~700 µs | ~800 µs |
| `host-to-wasm`, Zen 5 | 48.3 / 48.3 µs | 24.3 / 24.2 µs | |
| `wasm-to-host`, Zen 5 | 1,953 / 2,003 µs | 1,341 / 1,279 µs | |

**The whole geomean gain comes from the two `calls/` workloads.** Zen 5 shows this cleanly: the other 150 are level.

The M5 geomeans are not usable as absolute numbers or as evidence below about 1%. Other sessions kept the machine at load 18 to 30, absolute times are about 1.7 times the idle ones, and workloads whose machine code did not change drifted by +1.19% (Public) and +0.08% (Balanced) in the same run. The host-call gains are far above that: −69% and −73% for `host-to-wasm`, −53% and −51% for `wasm-to-host`. No run of the official runner on an idle M5 was made, so the 169.23 and 174.22 µs reference figures have no counterpart here.

Compile time on Zen 5 was −1.0% and −0.8% against base. On the M5 it was +1.0% to +1.3% over each corpus.

`as-bignum-u128-div` was measured on the M5 with 13 calls per instance instead of 15. It never frees memory, and 15 calls exceed the 128 MiB the macOS adapter allows, on every build including the base. V8 traps the same way after 239 calls.

## What changed

### Host to Wasm

- **Trap routing without thread-local state (ARM64).** Instances register their linear memory once, at creation, in a lock-free list the SIGSEGV handler searches. A fault is a Wasm trap if its address lies in a registered memory and its PC in that instance's code. Entering native code no longer writes thread-local variables.
- **Pure leaves.** The compiler marks a function that only computes on integer registers: no memory, globals, traps, calls, frame or preserved registers, at most four integer parameters, one integer result (`spPureLeaf`). `cw_jit_call_fn` enters it as a plain C call behind its stack guard, with no context, trampoline or trap frame. Such a function cannot re-enter the host. Every other function keeps the general path.
- An `i32` argument with a dirty high half still goes to the interpreter, as on every native path.

### Wasm to host

A typed import called from a loop is emitted in the caller instead of through its stub. The arguments go straight to the context buffer. The caller's entry guard also covers the import's two logical stack limits, so exhaustion is still reported at exactly the same depth. Trapping imports, growth during a callback and the pinned global behave as before.

On the M5 the first versions were bistable: the same code took 3.2 or 8 cycles per call in different runs, because the argument and result travel through memory and the loop settles into one of two schedules. An `stp`/`ldp` of x29 and x30 around the branch keeps it at the fast end. The registers are safe without it; the pair is there only for this.

### Single-call-site inlining

A function with exactly one direct call, no export, no table element and no `ref.func`, that is not its own caller, is inlined at that call without a budget charge, on ARM64 only. Its body moves, so code size stays flat (+0.05% Public, +0.1% Balanced). Bodies up to 500 instructions qualify.

A moved body is compiled out of line after all if some copy of its caller still calls it. The first version missed this case and sent such calls to the interpreter, 10 to 25 times slower. Functions with one call site are therefore compiled last, and every emitted call marks its target (`spWave`, `JitState.pending`).

Measured on the 36 Public and 46 Balanced modules whose code it changes:

| | Public | Balanced | Compile time (changed) |
|---|---:|---:|---:|
| M5 Max, first run | −0.25% | −0.38% | +5.1% / +3.8% |
| M5 Max, 16 rounds, load ~22 | +0.05% | −0.24% | +4.2% / +3.7% |
| Zen 5, 12 rounds, idle | −0.45% | +0.31% | +11.0% / +1.8% |

On Zen 5 it loses on Balanced and costs about 2.5% compile time over the Public corpus, so it was removed there. The loss is one workload, `utf-as-decode` at +17%, which is function placement; without it Balanced is level, which is still not a win. x86-64 code is now byte-identical to the build without the pass.

On the M5 the result is within noise: Balanced improves in both runs, Public in one of two. The one consistent gain is `zig-fft-equalizer`, −4% to −5% on both corpora. **This does not clearly meet the rule that a change must win on both corpora.** It stays because its code size is flat, its compile cost is about 1% overall, and it was asked to stay once measurement on the loaded machine was stopped.

A variant that moves bodies only at calls inside loops had no compile-time cost. It gave −0.57% / −0.24% in 16 rounds on the M5 and +0.25% / −0.46% in a 24-round repeat. The rule set before the repeat was that both corpora had to win again, so it was dropped. It was never fuzzed.

Eligible functions: 180 of 9,285 in Public (41 modules) and 191 of 9,742 in Balanced (52 modules); 104 and 134 of them were still called out of line. Only the two in `zig-fft-equalizer` are dynamically hot. Most of the others are initialization code, which is why the overall gain is small.

### A fixed x86-64 bug

The new tests found a bug that predates this branch. When a host callback re-entered an x86-64 instance, the nested call overwrote the stack pointer that the outer call's trap exit unwinds to. A trap in the outer call afterwards jumped into a dead frame; in the test it looped forever. Nested calls now restore that pointer and the argument and result buffers, as the ARM64 host already did.

## Measured and removed

Each variant ran in interleaved ABBA order. Numbers are the geomean change over the workloads whose code changed, Public / Balanced; negative is faster. An A/B of one build against itself on the M5 gives up to ±0.14%, with single workloads at ±5%. On Zen 5 the start offset of a function moves single workloads by up to ±17% without any other change, so a subset result below about 0.5% is weak evidence there.

| Variant | M5 Max | Zen 5 | Compile time (changed) |
|---|---:|---:|---:|
| Clones, score ≥ 4, no module budget | −0.35% / +0.11% | not run | |
| Clones, gated, 2,048-instruction module budget | −0.48% / +0.12%; repeat +0.11% / +0.76% | −0.02% / −0.04% | +5.3% / +5.6% |
| Clones, only in loops and only if a branch folds | +0.23% / −0.31% | not run | |
| Clones, widest gate, 65,536-instruction budget | not run | −0.31% / −0.11% | +6.4% / +6.8% |
| +32 to +64 cold inline budget for constant arguments | −0.68% / −0.47%; repeat −0.12% / −0.08% | +0.35% / +0.46% | +0.3% to +2.3% |
| `sret`: inline the hottest helper at every site | −8.7% / +10.6% (`zig-ed25519-verify` only) | not run | +55% / +34% |
| `sret`: inline hot void callees followed by a load | −0.10% / +0.56% | +0.08% / −0.08% | +4.6% to +5.9% |
| Single-call inlining on x86-64, 220-instruction cap | – | −0.45% / +0.31% | +11.0% / +1.8% |
| Repeated leaves share variables, so more are inlined | +0.48% / +0.08% | not run | +3.9% / +2.6% |
| 32-byte function alignment (x86-64) | – | −0.09% / −0.13%; repeat −0.14% / +0.15% | |
| 64-byte function alignment (x86-64) | – | −0.00% / +0.40% | |

The first 32-byte run was taken with an unrelated accidental edit in the same file; the repeat is the clean one, and it lost on Balanced.

**Constant-argument clones.** The clones were real second copies of the callee with the constants bound to its parameters, at most three per callee under a module-wide budget, on both backends. 129 pairs of workload and callee spend more than about 0.2% of their time in calls that pass constants and are not inlined. The clones are neutral. LLVM has already propagated most arguments that are constant at every site, and what is left rarely decides a branch in the callee. They also cost more compile time than the 2% allowed on the modules they change.

**`sret`.** Residual calls that return through a pointer and are followed by a load happen 0.0058 times per nanosecond in Public and 0.0053 in Balanced (mean over workloads). At 1 ns each that bounds the gain at about 0.55%. `zig-ed25519-verify` leads with 0.11 calls/ns, then `tinygo-flate-decompress` with 0.04 and 0.09. Of the other named workloads, `earcut-triangulate` has 240 such calls per run and `kurbo-bezier-flatten`, `zig-csv-columnar` and `zig-uri-parse` have none.

A C microbenchmark gave the cost of the reload that register returns would remove. On Zen 5 it is zero in dependent and independent chains (1.46 against 1.46 ns, 0.97 against 0.97 ns). On the M5 it is zero in an independent chain and about 1.6 ns when each call depends on the last. Register returns would therefore do nothing on Zen 5 and help only dependent chains on the M5. The return convention itself was not changed: that conclusion rests on the microbenchmark and the call counts, not on a prototype of the ABI. The two inlining variants in the table are what was built.

**Selective callee-saves and leaf calls.** Both backends already save only the registers a callee uses and give leaves a fast entry. No further variant was built.

## Verification

All of this ran on the final code unless noted.

- **Laws.** `src/ir_specialize_laws.clvr`: 29/29 proven by bit-vector refutation, 0 vacuous, 0 guard-never-true. They cover eligibility (no second use, export, table element, `ref.func` or direct recursion), bounds of the moves, compilation order, the stack guard, slots and encodings of in-place import calls, and pure leaves. The last five model the clone prototype, which is not in the compiler; they prove its design, not shipped code. `ir_inline_frames` in `src/ir_laws.clvr` was updated for the larger inline maps and the file re-proven, 99/99. **The other law files were not re-run in full.** The S1 report records one failure in them that predates both tracks (`af_summary_above_patch_area`).
- **Differential tests**, `--fuzz 2000 --seed 21`, against the verified interpreter: ARM64 109,282/109,282 and Zen 5 120,208/120,208 calls agree.
- **`specialize_host`**, 2,589 calls in each of those runs: pure leaves with 0 to 5 arguments and near misses, imports in loops with 0 to 8 arguments, both stack limits to the exact depth, trapping and re-entrant imports, constant arguments, the single-call exclusions and 120 random call graphs. Deliberately broken builds confirmed that it detects errors in the eligibility test, the pinned global around a call, the nested stack pointer, the argument width check and, on x86-64, the depth guard.
- **Strict builds.** `clever c --freestanding --require-noabort` passes for `jit_api`, `jit_x86_64_api` and `api` with 0 trap sites. No heap, `abort` or `fma` calls in the generated C, and no `unsafe`.
- **unkernel.** 19/19 on both. On Zen 5 the cold engine start is 2.93 s; alternating runs gave a best of 2.96 s for base and branch alike. On the M5 the run was made before the x86-64 removal, which does not change ARM64 code. Under load its cold start varied from 2.7 to 8.1 s for every build including the base, so **the 3.0 s limit was not confirmed there**. Retired instructions for a cold run are about 0.5% above base.
- The Zen 5 unkernel run used a private `/tmp`, because the runner writes there and the shared one is over quota.

## Reproducing

```
export CLEVER_BIN=/Users/betterclever/projects/clever/worktrees/cleverlang-032-switch/.lake/build/bin/clever
tools/verify_all_proofs.sh src/ir_specialize_laws.clvr
JIT_OUT=out/new tools/build_jit_bin.sh
python3 tests/conformance/run_jit_diff.py --jit-test out/new/jit_test --fuzz 2000 --seed 21
python3 tests/conformance/run_jit_x86_64_diff.py --fuzz 2000 --seed 21     # on x86_64
tools/build_unkernel.sh && python3 tests/conformance/test_unkernel.py
```
