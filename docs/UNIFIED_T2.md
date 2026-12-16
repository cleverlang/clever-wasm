# WasmIR regression analysis

The Wave 4 section at the top is the current state. The sections after it record Wave 3, Wave 2 and the earlier branches. Wave 4 is level with 79e6525 on both Zen 5 suites and missed both timing targets (215 µs public, 230 µs ocorp). Its gains are on branch-bound kernels: bench_latest crc32 runs 2.5–3.1× faster on ARM64 and 4.0× faster on Zen 5, and quicksort 2.6–2.8× faster on ARM64.

## Wave 4 at `ca5f54c` (branch `wt-claude3-wave4-ir`, on `79e6525`)

| Suite (official wasm.fyi, isolated adapters, CPU 0) | 79e6525 | ca5f54c | Δ | W/L | V8 TurboFan | Wasmtime |
|---|---:|---:|---:|---:|---:|---:|
| Zen 5 public 5x10 | 233.70 | **233.64** | −0.03% | 80/72 | 345.66 (−32.41%, 137/15) | 295.89 (−21.04%, 140/12) |
| Zen 5 balanced (`ocorp`) 3x5 | 248.39 | **248.91** | +0.21% | 82/70 | 428.35 (−41.89%, 140/12) | 299.28 (−16.83%, 137/15) |

All four engines ran in one session on 2026-12-16 with **152/152** checksums on both corpora. Other sessions raised the load average from 0.6 to 8 during the balanced run. Compile time fell 0.9% on public (4777 -> 4736 µs) and rose 0.3% on balanced (6151 -> 6172 µs). Every public workload moved by less than 9% in either direction. The largest balanced outliers are bimodal and do not reproduce. base64-jwt-codec (+49.8%) runs at 1122 µs with both builds when pinned under `jit_bench`, and the earlier A/B runs caught 79e6525 itself at 1563 and 1715 µs. gemver (+19.2%) and trisolv (+19.9%) moved the other way in those A/B runs.

bench_latest (`bench_latest/run.py --engines clever-jit`, min of three launches, 25 calls each, M5 Max, load 11–14, two alternating runs per build, every result exact):

| Workload | 79e6525 | ca5f54c | |
|---|---:|---:|---:|
| crc32 | 342.2, 343.5 µs | 110.4, 134.5 µs | 2.5–3.1× |
| quicksort | 118.4, 135.9 µs | 41.6, 52.7 µs | 2.6–2.8× |
| bsearch | 79.6, 108.4 µs | 68.4, 97.4 µs | identical code |
| others | | | identical code, within noise |

Zen 5, `jit_bench` pinned to CPU 4, 200 calls, three runs: crc32 427.7–431.4 -> 106.4–108.0 µs (4.0×), quicksort 131.7–135.5 -> 121.2–125.6 µs (−8%). bsearch, fib and sieve are unchanged.

Changes:

- If-conversion of CRC-style latch diamonds (`irSelectableDiamond`, `irIfConvert`). bench_latest's crc32 step `if (crc & 1) crc = (crc >> 1) ^ P else crc = crc >> 1` is a loop-carried value chosen by a data-dependent bit, so the branch mispredicts about half the time. Latch duplication (`irDuplicateLatches`) copied the short latch into both arms before if-conversion ran, leaving a branch that if-conversion could no longer see. It now leaves that latch alone when its two predecessors are the arms of one branch, each arm computes one to three trap-free integer operations, and together they write one local. The branch block and every later clone of it (`irCloneTestedBlock`, so unrolled copies too) are recorded in `IrState.selects`. `irIfConvert` gives only those diamonds, and only with one join phi, a budget of three operations per arm. A floating-point operation or a nested select counts as three there. All other diamonds keep the old one-instruction rule unchanged. Both architectures now compile the step to `cmov`/`csel`. `ir_select_diamond_eager` and `ir_select_crc_step` prove the eager select equal to the branch.
- Shared loop headers (`irSplitSharedHeaders`). Two wasm `loop`s that begin at the same offset (quicksort's partition loop and its `while (a[i] < p) i++`) share one IR header. That header has the inner loop's unconditional latch and the outer loop's conditional back edge, so neither rotation nor `irSmallLoopCopies` applied. The inner loop then ran `cmp; jg out; add; jmp back` on x86 (two taken branches per iteration), and on ARM64 it ran `add; csel; b.lt` with the select on the induction variable. Before SSA the entries and the conditional back edges now enter through a new empty block, so a two-block scan loop with header and latch cost of at most 14 gets one entry and one latch and is unrolled four times. A first version split every shared header. That let url-normalize-parse's largest function pass the x86 spill gate, and its spilling Tier-2 code ran 7.2% slower than Tier 1, so the split is limited to loops the unroller copies. No suite workload changes code from it.
- Self-inlining (`irCheckInline`). A recursive function that contains a loop no longer inlines itself at a call outside every loop. quicksort inlined both of its recursive calls. On x86 that spilled `i` to the stack inside the hot scan loop. On ARM64 the spill gate rejected Tier 2, so quicksort ran Tier 1 (the `csel` loops in its disassembly were Tier-1 code). A call inside a loop still inlines: moonbit-json-twitter-parse's tree walk saves one call per iteration, and excluding it measured +7.1% there. Five public workloads and one balanced workload change code (lua ×3, tinyexpr, wasmparser). Officially the public ones moved −2.4% to +0.3%, and balanced tinyexpr-formula-eval moved +4.8%. A 5-round A/B measured that balanced change at −0.9%.
- x86 spill reuse (`irxSpillHeld`). A value spilled at its definition is read from the register that stored it while the emitter is still at that position. Block labels and the start of a function reset the record. `ir_spill_reuse_widths` covers the 32/64-bit read of a full-width store and `ir_spill_record_layout` the three new work-arena words. csv-sales-aggregate's hot loop lost its `mov [rsp+0x20],r11; mov r10d,[rsp+0x20]` pairs. An A/B at load 11 measured −1.00% balanced (85/67) and +0.08% public (76/76) over 143–144 changed images.

Measured and not kept:

- A general three-operation budget for in-loop diamonds with one join phi changed 19 public and 22 balanced workloads: +0.69% (9/9) and +0.44% (10/9) in 5-round A/B runs on those workloads. The loss came from predictable branches. With two join phis moonbit-markdown-lexer lost 32.2%: three dependent `cmov`s and a loop bound pushed to the stack. Without operation weights, tinyexpr's libm `asin` speculated `vdivsd` on every call. Counting constants as free also widened the old rule and changed lodepng and stb-image-resize, so the old rule now counts exactly as before.
- Skipping latch duplication for bsearch's two-value diamond (`lo`, `hi`) made ARM64 bsearch branchless. It ran a steady 91 µs against 66.6–82.5 µs (min of launches) for the branchy code, because `ir_arm64` materializes the shared condition with `cset` and then `cmp #0` before each `csel`. Zen 5 gained 19% (229 -> 185 µs), but one merged local is now required so that ARM64 does not lose. Fusing one compare into several selects in the ARM64 emitter would recover the Zen 5 gain.
- Keeping hoisted loop constants that are read twice or more in registers on ARM64 (`irKeepConst`) did not change crc32's or quicksort's time, so it was not kept. The `mov #37; mov #13` pairs in the unrolled init loop are rematerialized constants and cost two cheap moves per copy.

Requested passes:

- Inlining and size limits. The inliner already takes multi-block and looping callees (220 bytecodes, 96 blocks, depth 4, budget 1156). Raising `IR_MAX_BC` to 40960 (with `IR_MAX_PATCHES` 4096 and the arena shifted) only moves yyjson's 35K-bytecode parser from "too long" to failing inside IR construction on the instruction and block limits. The arena has 8192 free words before `JW_SLOW`, so a real increase needs wider IR fields and a new `ir_arena_bounds_disjoint`. A sampling profiler put 3.0 public and 2.7 balanced workload-equivalents of time in functions rejected for size, 11.6 public in functions IR construction rejects (mostly polybench bodies that Tier 1 vectorizes with AVX2 by design), and 6.1 public / 4.0 balanced in functions the spill gate rejects.
- Alias analysis and redundant loads. `irStoreLoadForward` already forwards across stores through one base with disjoint offsets in extended basic blocks and both arms of a branch, and Wave 3 hoists loads past disjoint stores. What remains is forwarding through joins. No profile pointed at it.
- Compare chains. Dense chains with a span under 64 are rare: 3 `or` chains and 3 branch chains in public and none in balanced. LLVM already emits about 635 public and 562 balanced `1 << x & mask` tests. They compile to `shlx; and; jcc`, which Zen 5 macro-fuses. `bt` does not fuse with `jcc`, so it saves no uops, and it was not added.
- Rematerialization. Constants are already rematerialized. In a balanced spill profile weighted by loop depth, constant, `MEM_OFF` and `GGET` spills are 0.23 and base+imm values 1.44 of 19.4 workload-equivalents. Loads and parameters are 4.5 and phis 4.7, so remat would address little.
- Unrolling. Small self-loops and two-to-four-block loops already unroll four times (`irUnrollLoops`, `irSmallLoopCopies`). The new header split lets quicksort's scan loops use it.

Other findings checked:

- Self tail calls. Across the 152 modules of each suite, 828 direct self calls, and 1 of them in tail position (as-btree-index). LLVM-built code has already turned them into loops. A jump would also need the call-depth accounting at the back edge to keep Wasm's exhaustion trap, and ARM64's epilogue (outside `ir_*`) subtracts rather than restores the depth. Not implemented.
- Call-depth and value-stack counters. x86 Tier 2 checks and bumps `[r15+0x198]` and `[r15+0x1a0]` with two RMW adds and restores them from callee-saved copies. Store-to-load forwarding covers the next call's compare. Packing both into one word changes the context layout that Tier 1, the runtime and the ARM64 emitter share, so it was left to their owners.
- Repeated address shifts. Tier-2 GVN already shares `i << 2` between quicksort's loads and stores on x86 (`mov edx,[r14+rax]` reuses the compare's index). The repeated `lsl w16,w19,#2` came from ARM64 Tier-1 code.

Verification at `ca5f54c`:

- `clever c --freestanding --require-noabort` passes for `jit_api.clvr`, `jit_x86_64_api.clvr` and `api.clvr` with the 0.3.2 worktree build (`cleverlang-032-switch`) and with the 0.3.1 build (`cleverlang-031-flow-switch`). `clever checks` reports 0 sites on all three. The generated C has no FMA, heap or abort calls. No `unsafe` outside comments in `src/*.clvr`.
- Zen 5: `run_jit_x86_64_diff.py --fuzz 300` agreed on 76,183 calls and `run_jit_x86_64_loop_diff.py` on 85,894, with 0 disagreements.
- M5: `run_jit_diff.py --fuzz 1000` agreed on 68,057 calls.
- `src/ir_laws.clvr`: 80 laws (76 + 4 new) proven in the Clever kernel, and `clever laws --vacuity` reports no vacuous guard. `src/ir_x86_64_laws.clvr` is unchanged, and its vacuity check passes.
- unkernel was not rerun.

## Wave 3 at `cef89b0` (branch `wt-claude3-sub180`, on `c423c83`)

| Suite (official wasm.fyi, isolated adapters, CPU 0) | c423c83 | cef89b0 | Δ | W/L | V8 TurboFan | Wasmtime |
|---|---:|---:|---:|---:|---:|---:|
| Zen 5 public 5x10 | 236.24 | **235.16** | −0.46% | 71/81 | 339.12 (−30.65%, 133/19) | 294.18 (−20.06%, 139/13) |
| Zen 5 balanced (`ocorp`) 3x5 | 251.63 | **248.89** | −1.09% | 89/63 | 555.42 (−55.19%, 145/7) | 472.87 (−47.37%, 152/0) |

All four engines ran in one session on 2026-12-16 with **152/152** checksums on both corpora. The c423c83 numbers reproduce Wave 2 (236.01 / 251.79). Other sessions' fuzzers raised the load average from 2 to 10 during the balanced run. CleverWASM's own numbers held, but the V8 and Wasmtime balanced columns (Wave 2: 261.56 / 326.44) are inflated and should not be compared with earlier runs. Compile time fell 1.5% on public (4777 -> 4705 µs) and 1.0% on balanced (6135 -> 6074 µs).

M5 Max: the ARM64 output is unchanged (the shared LICM change never fires there). All 80 public workloads that `jit_bench` can run standalone produce byte-identical ARM64 images at c423c83 and cef89b0. One ABBA pass over them measured +0.51% (35/39), which is the noise floor at load 9–17, with every checksum equal. The ARM64 gate change tried in this wave was dropped (see below).

Changes:

- x86 Tier-2 spill gate (`irCompileFnX64`). The old gate rejected any function needing more stack slots than Tier 1's frame, and any spill at all in a loop-free function with calls. It was the largest Tier-1 fallback reason: a sampling profiler attributed 16.8 workload-equivalents of public time and 11.2 of balanced time to functions it rejected. The new gate weighs spill loads and stores by loop depth (`irxWeight`) against the weighted instruction count. It admits a loop body while spill traffic stays under 3/10 of its work and a loop-free body under 3/4. The 3/10 loop limit removed the ciborium-cbor-roundtrip loss of a plain threshold (+36% down to level). A spilling loop-free body whose weighted work is more than a quarter calls stays in Tier 1. That cut the balanced tinyexpr-formula-eval loss from +18.6% to +6.5%, which is still its largest loss there. Most public losses are 1–4% and come from shifted placement, so public wins 71 of 152 workloads while its geomean improves. Official public results: zig-ed25519-verify −19.6% (balanced −48.3%), moonbit-expr-eval −15.8%, tinygo-base64-codec −15.5%, serde-json-twitter-serialize −9.8%, pulldown-cmark-html −8.2% (balanced −10.0%).
- Guarded LICM (`irNaturalLoop`, `irLoadClear`). A loop-invariant load is hoisted past the loop's stores when the loop has no calls and every store goes through the load's own address value at offsets outside the load's bytes. `ir_licm_disjoint_offsets` proves the offset test for wasm's non-wrapping `zext(base) + offset` addressing. A hand-written struct loop gets its header load hoisted, but no function in either corpus matches: x86 images were byte-identical across all 304 workloads with and without the change. In real code, in-loop stores use a different address value from the load (a recomputed pointer), or the loop calls.

The remaining regressions are code placement. moonbit-bytecode-vm (+23.8% public) runs byte-identical Tier-2 code for its dispatch function; it moved from 0x18e0 to 0x3c00 because earlier functions entered Tier 2. utf-as-encode (+7.9%) changes only in a cold allocator helper (f0, now Tier 2), which shifts the hot loop from offset 32 to offset 0 of a 64-byte line. In both cases the slow copy has its loop header on a 64-byte boundary.

Tried and dropped:

- 64-byte alignment of every Tier-2 entry made layout independent of earlier functions but did not help on average: −0.06% public / −0.36% balanced on c423c83. It moved individual results by ±10–33% (zig-csv-columnar balanced +33%, lz4-compress-text balanced −11%) and left moonbit-bytecode-vm at +26%.
- A balanced range tree for `br_table` with five or fewer target runs: tinygo-url-parse +7%, moonbit-bytecode-vm +4%, no consistent gains.
- Keeping Tier 1 when inlined callees push Tier 2 past Tier 1's frame cost most of the wins: moonbit-expr-eval, pulldown-cmark, serde-json and moonbit-bst-map all spill only after inlining.
- ARM64: allowing loop-free spilling bodies in `irCompileFnArm64` changed 8 M5 workloads and measured −0.28% (4/4) in 5 ABBA rounds, so it was not kept. The earlier pulldown-cmark-html −10% on M5 was noise: its ARM64 image did not change.

Not attempted: raising the Tier-2 size limits. yyjson (35 KB) and wasmparser (75 KB) bodies exceed `IR_MAX_BC`. Above that, the 16-bit IR operand fields and the fixed work-arena layout limit growth, and `ir_arena_bounds_disjoint` proves that layout. Polybench and zig-sparse-cg run in Tier 1 by design, because Tier 1 vectorizes their loops with AVX2.

Open items:

- Zen 5 placement sensitivity: a principled fix has to model the op cache and the loop-stream detector, not just pad entries or headers.
- `jit_test` with `--seed 21` disagrees on 3 fuzz calls in memory contents on ARM64. c423c83 does too, built with CleverLang 0.3.2 or 0.3.1. The default seed agrees on all 68,057 calls.
- The Wave 2 open items about pulldown-cmark size limits, spill-at-definition stores and ARM64 `__multi3` still apply.

Verification at `cef89b0`:

- `clever c --freestanding --require-noabort` passes for `jit_api.clvr` and `jit_x86_64_api.clvr`, and `clever checks` reports 0 sites on both. `unsafe` in `src/*.clvr` appears only in comments, unchanged from c423c83. The change adds no FMA and no heap use.
- Zen 5: `run_jit_x86_64_diff.py --fuzz 300` agreed on 76,183 calls and `run_jit_x86_64_loop_diff.py` on 85,894 calls, with 0 disagreements.
- M5: `run_jit_diff.py --fuzz 1000` agreed on 68,057 calls (default seed).
- `src/ir_laws.clvr` proves in the Clever kernel (76 laws, including the new `ir_licm_disjoint_offsets`), and `clever laws --vacuity` reports no vacuous guard.
- unkernel was not rerun. The ARM64 images are byte-identical to c423c83, and the x86 change only moves functions between tiers, which the differential suites cover.

## Wave 2 at `613413e` (branch `wt-claude3-sub185`, on `cc23747`)

| Suite (official wasm.fyi, isolated adapters, CPU 0) | cc23747 | 613413e | Δ | W/L | V8 TurboFan | Wasmtime |
|---|---:|---:|---:|---:|---:|---:|
| Zen 5 public 5x10 | 242.34 | **236.01** | −2.61% | 108/43 | 298.91 (−21.04%, 118/34) | 294.13 (−19.76%, 136/16) |
| Zen 5 balanced (`ocorp`) 3x5 | 260.35 | **251.79** | −3.29% | 112/40 | 261.56 (−3.74%, 97/55) | 326.44 (−22.87%, 134/18) |

All four engines ran in one session, one after another, with **152/152** checksums on both corpora; the cc23747 numbers reproduce the earlier 241.87 / 260.20. V8 TurboFan measured 298.91 on public in this run against 254.42 earlier; the V8 column is reported as measured. Compile time moved +0.7% on public (4772 -> 4807 µs) and −0.2% on balanced (6241 -> 6231 µs). Median peak RSS fell slightly (7.95 -> 7.81 and 6.79 -> 6.76 MiB).

Changes, in commit order:

- `f0b2112` phi coalescing weighs each copy by its edge's loop depth and never trades a hotter copy for a colder one. This was the cause of the moonbit-bytecode-vm regression: `b6e5be8` recoloured without weights and moved back-edge copies into the dispatch loop.
- `6d04f87` orders compares with the constant on the right and fuses both polarities of the signed range check (`0 <=s x ? x >=s N : 1`) into one unsigned compare (ocorp moonbit: 7 `cmovs` -> 0).
- `c390e7f` rotates loops with one to four latches whatever the entry shape, gives the rotated body its own preheader, and repeats rotation after a CFG repair. Latch duplication now covers two to four predecessors.
- `28f9f94` stops the live-out walk at blocks the definition does not dominate. The walk used to run through the rest of the function, run out of budget and report a rotated loop's increment live, which put a copy back on the latch.
- `2568b4e` skips the nonnegative fixed point in functions with no signed compare it could fold (−1.2% compile time, identical code).
- `7b1adf0` recognizes 64x64-bit products assembled from 32-bit halves (compiler-rt `__multi3`, LLVM's MULHU expansion): the low word becomes the i64 mul, the high word a new `IR_MULHU` pseudo-op lowered to UMULH / MULX. `ir_mul_halves_carry` and `ir_mul_half_product_bound` prove the carry chain; the remaining step is the distributive identity. zig-ed25519-verify −21% public / −16% ocorp.
- ARM64 (`0cd9bd7`, `be66946`): GPR copies use the 64-bit MOV that Apple cores eliminate at rename. A W-register MOV costs a cycle on every loop-carried copy, which was the tinygo-sha256-hmac regression (−11.5% on M5, level with 73b86de). Latches without copies branch straight back.
- x86_64 (`4c2b4d3`, `ba8b607`, `dd616ba`, `3958435`): compare plus ADC/SBB for `x ± (unsigned compare)`; width-free extend/wrap; NaN self-compares on PF only; spilled left operands loaded straight into the result; `br_if` on and/or of two compares branches leaf by leaf; latch copies before a single back-edge `jcc`; ALU flags reused for a zero test. num-bigint-rsa-modpow −36% public.
- `613413e` lowers FP `select(a < b, a, b)` and its mirrored forms to MINSS/MAXSS even when the compare also feeds another select. A one-arm FP select branches once (as-raytracer-bvh −23%).

The regressions this document listed, against cc23747:

| Workload | Public | ocorp |
|---|---:|---:|
| moonbit-bytecode-vm | −14.7% | −54.3% |
| tinygo-sha256-hmac | −1.3% | +3.1% |
| md4c-gfm-tables | −6.2% | −3.1% |
| floyd-warshall | −9.1% | −1.3% |
| tinygo-json-twitter-parse | +0.5% | −7.0% |
| jsmn-twitter-scan | +1.0% | −2.2% |

Code placement still decides several results on Zen 5. moonbit-bytecode-vm, httparse, lz4-compress-text and zig-csv-columnar ran byte-identical hot loops shifted by 16–80 bytes at 7–27% different speeds. zig-csv-columnar (+20% public) changed only in `__multi3`, which moved its hot loop off a 64-byte boundary. Aligning loop headers to 64 bytes where the padding is dead measured the same overall (public −1.19% vs −1.20%), and also aligning fall-through headers lost 0.3%, so both were dropped.

Open items:

- pulldown-cmark-html (−17% vs V8) runs its three hottest functions in Tier 1. Two exceed the Tier-2 bytecode and instruction limits (32 KB and 49 KB bodies). The third (226 bytes) has calls but no loops, so `irCompileFnX64` allows it no spill slots.
- Read-only header loads in loops that store (target 2) need a runtime non-overlap guard. A static scan counted about 16.6k of 108k in-loop loads with invariant addresses.
- Loops that spill a value at its definition but read the slot only on the exit path (`mov [rsp+X], r` every iteration): 17 of 524 small loops in a five-module sample.
- `jcc next; jmp exit` remains in about 0.5% of conditional branches.
- moonbit-bst-map is 14% slower on M5 and has not been bisected among the shared loop changes and the ARM64 MOV change.
- ARM64 Tier 2 apparently does not compile `__multi3`; the reason has not been checked.

Verification at `613413e`:

- Strict no-abort builds pass for `jit_api`, `jit_x86_64_api` and `api`: 0 trap sites, 0 `unsafe` in `src/ir_*`, `src/arm64_*`, `src/x86_64_*`, and no FMA, heap or abort calls in the generated C. `jit_gate.py safety` reports an attribution failure for `ir_x86_64.clvr` and `ir_x86_64_laws.clvr`, which are not part of the ARM64 translation unit. Its source glob predates them.
- The ARM64 differential suite (`--fuzz 1000`) agreed on 68,057 calls. The Zen 5 suites agreed on 76,583 and 85,894 calls. Both include the new `mul_halves` adversarial group (733 calls).
- All 290 laws prove with no vacuous guards: 75 shared IR, 36 x86 IR, 122 ARM64 JIT and 57 x86 JIT.
- unkernel passed 19/19 on M5. On Zen 5 it passed 18/19 and booted, ran `uname -a` and powered off with exit code 0. The `--no-cache` case failed only because it writes to a hard-coded `/tmp`, whose tmpfs quota another session had exhausted.
- M5 Max ran under load 12–14 from other sessions, so it got reversed pairs rather than a full suite run. `jit_bench` compared `613413e` with cc23747 in ABBA order, twice, on the 69 public workloads it can run standalone: −2.61% geomean, 49/20. The best results were moonbit-markdown-lexer −20%, rstar-spatial-knn −17%, zig-qoi-raster −14%, zig-chacha20-poly1305 −14% and tinygo-sha256-hmac −12%. Six-round rechecks of the losses left moonbit-bst-map +14%, aho-corasick-scanner +6% (Tier-1 code, placement-sensitive) and sqlparser-query-ast +4.5%. The serde-json and tinygo-json losses from the two-round pass were noise (±0.3%). zig-ed25519-verify is level on M5. Its ARM64 image shrank by one word, so `__multi3` is evidently not compiled by ARM64 Tier 2, and `mulhu` does not reach it there.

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
