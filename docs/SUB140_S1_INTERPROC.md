# Sub-140 µs Track S1: whole-module call_indirect facts

Branch `wt-s1-interproc`, based on `fd9e424` (Unified Tier-2-only). Measured 17 December 2026. The track asked for three interprocedural passes: `sret` return-slot promotion, `call_indirect` devirtualization and inlining, and constant-argument specialization. Each had to improve both the public and the balanced (`ocorp`) corpus. Only one part of the second pass survived measurement, and it does not move either geomean beyond noise. The other two passes were not built; the reasons and the data behind them are below.

## Result

Interleaved A/B runs of `fd9e424` and this branch (wasm.fyi, 5 launches x 10 iterations per run, steady-state median per workload, geomean over 152 workloads, 152/152 checksums in every run):

| Suite | fd9e424 | this branch | Δ | W/L | Changed images | Δ on changed |
|---|---:|---:|---:|---:|---:|---:|
| Zen 5 public, 6 ABBA rounds, core 3 | 225.98 µs | 225.86 µs | −0.05% | 90/61 | 13 | −0.47% (6/7) |
| Zen 5 balanced (`ocorp`), 4 ABBA rounds, core 3 | 232.90 µs | 232.91 µs | +0.00% | 81/70 | 13 | −0.14% (5/8) |
| M5 Max public, 3 ABBA rounds, load 4.8–8.2 | 172.58 µs | 171.86 µs | −0.41% | 97/54 | 13 | −0.01% (7/6) |
| M5 Max balanced (`ocorp`), 3 ABBA rounds, load 3.6–4.6 | 174.30 µs | 174.76 µs | +0.26% | 65/86 | 13 | −0.20% (9/4) |

Neither corpus improves beyond noise on either CPU. Thirteen of 152 images change in each corpus; the other 139 compile to identical code, and their spread (Zen 5 ±2.2%, M5 up to ±16% under load) is the noise floor. The consistent gains are the one-slot callbacks inlined into loops: yyjson-twitter-parse −3.4%, cjson-twitter-roundtrip −2.2%, toojpeg-encode −1.6% (Zen 5 public), yyjson-geojson-query −4.3% (Zen 5 balanced). The one consistent loss is balanced yyjson-twitter-parse, +2.6% on Zen 5, which gains 3.4% on public with a different build of the same library.

The same builds against other engines, one 5x10 run each in the same session:

| | this branch | V8 (`v8-default`) | JSC (`jsc-default`) |
|---|---:|---:|---:|
| Zen 5 public | 225.86 µs | 336.92 µs (−32.96%, 135/17) | not installed |
| Zen 5 balanced | 233.16 µs | 364.73 µs (−36.07%, 131/21) | not installed |
| M5 Max public, load ~4 | 170.49 µs | 310.40 µs (−45.08%, 143/9) | 249.00 µs (−31.53%, 144/8) |
| M5 Max balanced, load ~4 | 180.39 µs | 327.75 µs (−44.96%, 133/19) | 247.59 µs (−27.14%, 124/28) |

The percentages are this branch's time relative to the other engine, with this branch's wins and losses. These V8 numbers use the `v8-default` node adapter and are higher than the V8 TurboFan columns in `docs/UNIFIED_T2.md`; compare them only within this table.

bench_latest has no `call_indirect` in any workload, so its code is identical by construction. Two alternating runs per build on M5 (load 12–16) matched every expected result, and differences were within the run-to-run spread (fib 521.5/730.8 µs for `fd9e424` against 516.3/747.7 µs).

`ipDevirtConst` changes no image in either corpus (checked against a build without the hook: 152/152 identical on both). It fires on the adversarial `const_loop` test, which shrinks from 1053 to 943 words with the same result.

Measurement notes. From about 12:00 on Zen 5 another session (`cw-sub140-s4`) benchmarked with wasm.fyi's default `--pin-cpu 0`, the same core this track used; a public run took 39 s instead of 21 s. The final Zen 5 runs above are pinned to core 3 (its own physical core, siblings 3,7). Two earlier Zen 5 results overlapped that period and are left out: a full balanced run of the first-small-slot variant (51 s per run instead of 26 s) and one balanced subset run. The M5 ran under load from other sessions throughout.

## What changed

New files, with five one-line hooks in existing files:

- `src/ir_interproc.clvr`. `ipScanModule` runs once per module on both backends (after `jScanModule` on ARM64, after `xModuleFacts` on x86_64). It decides whether table zero is immutable: no function imports (a host call could re-enter and write the table), no `table.set`, no `table.init`/`copy`/`grow`/`fill`/`size`/`elem.drop` in any body (also those the interpreter runs), no `call_indirect` through a second table, and the plain table-zero layout. If so, it records up to three `(slot, function)` pairs per canonical signature in `JitState.ipSlots` and counts the rest. Any doubt leaves every count at zero, and then nothing below fires.
- Guarded inlining (`irLower` in `src/ir_build.clvr`, helpers `ipGuardEntry`, `ipEmitFallback`). A `call_indirect` inside a loop whose signature has exactly one slot in an immutable table, when that slot's body has at most 48 bytecode words and the normal inliner accepts it, becomes `if (idx == slot) { inlined body } else { call_indirect }`. Because the signature has one slot, every call that does not trap enters the body; the miss path is the unchanged checked call and runs only to raise the out-of-bounds, null or signature trap, in the interpreter's order. Both backends already turned such sites into a compare and a direct call (`devirtIdx`, `X_UNIQUE`); the gain is the inlining.
- Constant-index devirtualization (`ipDevirtConst`, hooked at the start of `irOptimizeFunc`). After SSA, a `call_indirect` whose index is a constant equal to a recorded slot of its own signature becomes the direct `call`.
- `irDiscover` marks `call_indirect` sites inside loops hot, as it already did for `call`.
- `src/ir_interproc_laws.clvr`: 23 laws, all `proof by bv`. They cover the packed facts, the table-writer opcode set, the reference trap order (out of bounds, then null, then signature), equality of one guard with the checked call for every index, the miss path keeping out-of-bounds first, a second slot still calling its own function on the miss path, the constant-index rewrite, the one-slot inline rule, the descriptor span, the call-info and retarget fields, the index variable's slot and consecutive call results.
- `tests/conformance/run_jit_diff.py`: two adversarial groups. `guarded_dispatch` drives one-, two- and three-slot signatures (i32, i64 and a four-result `f32 i64 f64 i32` signature) from loops with index patterns that hit every slot, null slot 0, a wrong-signature slot, index 16 (one past the table), `0xFFFFFFFF` and `0x80000000`, partway through loops that have already written memory, plus a non-inlinable slot that dispatches again, recursion through the table, and constant indices. `mutable_dispatch` writes the table with `table.set` inside the loop that dispatches through it.
- `jit/unkernel_net.c` defines `_GNU_SOURCE` on Linux when the build has not, as `unkernel_smp.c` does. `tools/build_unkernel.sh` failed on Linux/x86_64 without it (`getaddrinfo` and `clock_gettime` undeclared under `-std=c11`); the failure predates this branch.

## What was tried and removed

Each variant ran on Zen 5 in interleaved order against `fd9e424` on the public workloads whose image it changed (wasm.fyi 5 launches x 10 iterations per run, 3–6 rounds).

| Variant | Changed-subset geomean | Why it went |
|---|---:|---|
| Guarded inlining of any slot (any size) plus compare-and-call chains for 2–3-slot signatures, hot and cold sites | full public +0.15% (77/75) | zig-json-twitter-parse +7.9%, zig-json-twitter-serialize +4.8%, tinyexpr-formula-eval +11.9% |
| Guarded inlining only, any size | +0.59% | tinyexpr +12.3% (a cold-path 2-slot site), zig-json-serialize +5.4% (`Io.Writer.fixedDrain`, 152 instructions, inlined into a hot loop that rarely drains) |
| Chains only at hot sites | +0.50% | zig-json-parse +6.8%, zig-json-serialize +5.6%, miniz-deflate +3.3% |
| Inlining only at hot sites, any size | +0.36% | zig-json-serialize +4.9% |
| Inlining at hot sites, body ≤ 48 words, first small slot of 1–3 | −0.11% (26/17); full public −0.05% (91/59) | lua's VM function (1,573 Wasm instructions) has 26 hot sites of a 3-slot signature; the first small slot (31 instructions) is not the one they call, so each site pays a compare and the function grows |
| Same, plus chains | −0.02% | zig-json-parse +4.2% |

The compare-and-call chain replaces one indirect branch, which the CPU predicts well from its history, with up to three data-dependent conditional branches and duplicated argument moves. It lost wherever the target alternated. Inlining the first of several slots guesses the target without any profile; the one-slot rule removes the guess.

## What was not built, and why

**`sret` return-slot promotion.** The pass would return one or two fields in registers to callers whose pointer argument only receives fixed-offset stores. The stores themselves cannot go: the slot is ordinary linear memory (usually the shadow stack below `__stack_pointer`), it is observable (the differential suite compares all memory bit for bit), and no analysis here proves it dead. What remains is replacing the caller's reload with the returned register, at the price of a register move in the callee. On both CPUs that reload is a store-to-load forward of a value written a few instructions earlier. A dynamic profile of all 152 public workloads under V8 (every function entry counted, one invocation each) found 275,731 calls to functions of that shape. 62,254 of them go to callees of more than 220 Wasm instructions, which the inliner never takes (its hot limit is 220 bytecode words); the inliner can remove the slot traffic of the rest at hot sites. The largest share is tinygo-flate-decompress: 21,072 calls in a 213 µs run, where the caller branches on the reloaded field. The upper bound, one forwarded load (about 1 ns) on the critical path of every call, is 21 µs or 10% of that run; the branch is predicted, so the load is mostly off the critical path, and the real saving is smaller. It was not measured. The change would alter the call ABI of both backends, including the shared entry thunks and the cache format, for one workload with a large share of such calls; this track did not take that on.

**Constant-argument cloning.** The proposed clones (callee ≤ 180 bytecodes, at most two per callee) overlap the inliner, which inlines hot callees up to 220 words and then propagates the constants. A clone pays only at sites the inliner skips: calls outside loops, where integer-only callees face a smaller budget (128 words on x86_64; 72 words on ARM64 unless the callee makes no direct calls) and calls past the per-function budget. The profile shows many calls of that kind (lua-table-sort makes 234,208 calls to callees of 72–220 instructions in one run), but it does not record which of them pass constants. This track did not build or measure the clones; the question stays open. `ipDevirtConst` is the specialization that was built: a constant table index becomes a direct call. It fires on no corpus workload.

**`call_indirect` sites with 4+ slots per signature.** The hottest dispatch sites in the corpora (lua, aho-corasick, stb-image-resize, sqlparser) have four or more slots of their signature, so no guard covers them without a profile. Two- and three-slot sites (md4c, meshoptimizer, zig-json, quick-xml) lost with chains, as above.

## Verification

- **Laws.** `tools/verify_all_proofs.sh src/ir_interproc_laws.clvr`: 23/23 proven (bv 23), 0 failed, 0 vacuous, 0 guard-never-true. The record is `src/ir_interproc_laws.proofs.json`. All 24 law files (`tools/verify_all_proofs.sh`): 1402/1403 proven, 0 vacuous. The one failure, `af_summary_above_patch_area` in `fortress_1000_laws.clvr`, concerns `jSummary` and `JW_WORDS`, which this branch does not touch; the same law alone fails at `fd9e424`. Its committed `src/fortress_1000_laws.proofs.json` still records it as proven.
- **Strict builds.** With CleverLang 0.3.2 (`cleverlang-032-switch`), `clever c --freestanding --require-noabort` passes for `jit_api.clvr`, `jit_x86_64_api.clvr` and `api.clvr`, and `clever checks` reports 0 sites, static cost 0, on all three. The generated C has no `fma`, `malloc`/`calloc`/`realloc`/`free` or `abort` calls. `unsafe` does not appear in the new or changed CleverLang files. The new pass allocates nothing: its facts live in a fixed `Array<U32, 2048>` in `JitState`.
- **ARM64 differential** (`tests/conformance/run_jit_diff.py`, bit-exact status, results, memory and globals against the verified interpreter), final build: `--fuzz 2000` with seeds 21, 4 and 2, 91,902/91,902 calls agreeing each. The adversarial suite alone: 35,144/35,144, including `guarded_dispatch` and `mutable_dispatch`. Earlier variants of the branch also passed seeds 21, 1, 2 and 3.
- **x86_64 differential** on Zen 5 (`run_jit_x86_64_diff.py`, which reuses every adversarial group), final build: `--fuzz 2000` with seeds 21 and 5, 102,828/102,828 each, 0 known or new disagreements.
- **Earlier failure found by the new test.** The first version wrote each call result to its variable right after the result's projection. Both backends read result k at instruction `call + k`, so the four-result signature returned an f64 register as its f32 result. The projections are now emitted consecutively, then the writes; `ip_results_consecutive` records the layout.
- **unkernel, ARM64** (M5): `tools/build_unkernel.sh` builds; `tests/conformance/test_unkernel.py` passes 19/19 with cold engine ready 2678 ms. Three alternating cold starts with empty caches: `fd9e424` 2506, 2536, 2637 ms; this branch 2527, 2742, 2537 ms.
- **unkernel, x86_64** (Zen 5): builds after the `_GNU_SOURCE` fix; 18/19 pass with cold engine ready 2886 ms. The failing case, `no_cache_and_copied_code`, writes its `--no-cache` files to the hard-coded `/tmp`, which is over quota on that shared host (`cannot store the compiled kernel: Disk quota exceeded`).

## Reproducing

```
export CLEVER_BIN=/Users/betterclever/projects/clever/worktrees/cleverlang-032-switch/.lake/build/bin/clever
tools/verify_all_proofs.sh src/ir_interproc_laws.clvr
JIT_OUT=out/new tools/build_jit_bin.sh
python3 tests/conformance/run_jit_diff.py --jit-test out/new/jit_test --fuzz 2000 --seed 21
python3 tests/conformance/run_jit_x86_64_diff.py --fuzz 2000 --seed 21     # on x86_64
JIT_OUT=out/new tools/build_unkernel.sh && python3 tests/conformance/test_unkernel.py --bin out/new/unkernel_host
./bin/wasmfyi run -e clever-wasm-jit -c public --launches 5 --max-launches 5 --target-err 0 --iters 10 --no-save --json --pin-cpu 3
```
