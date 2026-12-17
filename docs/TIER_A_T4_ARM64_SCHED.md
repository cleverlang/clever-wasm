# Tier A Track T4: ARM64 loop latches, exits, flag branches and FP compare chains

Branch `wt-t4-arm64-sched-loop`, on `70537e6`. Measured 2026-12-17 on M5 Max.

New code is in `src/ir_arm64_sched.clvr` and its laws are in `src/ir_arm64_sched_laws.clvr`. The changes are ARM64-only: x86_64 machine code is byte-identical for all 305 modules checked (Public, Balanced `ocorp` and the new adversarial module). Five changes are in this branch:

1. **Latch first** (`armLatchFirst`). This matches the x86_64 `irxLatchFirst`. Back-edge phi copies run before a single conditional branch closes the loop, instead of `b.!cc exit; copies; b header`.
2. **Out-of-line loop-exit copies** (`armExitStub`). A loop-leaving edge that needs copies sends them to a stub after the function, so the hot in-loop path no longer branches over them.
3. **Loop operand constants** (`armPinLoopConstants`). In leaf functions, a non-encodable CMP/ADD/SUB/logical constant used inside a loop is pinned in an idle x8–x14 register. It is then not rematerialized on every iteration.
4. **Branch on the flags of a materialized compare** (`armFlagBranch`). `cmp; cset rN, cc; cbnz rN` becomes `cmp; cset rN, cc; b.cc`, which takes the CSET off the branch's dependency chain. The 0/1 value is still written for its other uses.
5. **FP compare chains** (`armFpCcmp`). f32/f64 compares can now be leaves of and/or chains on ARM64. `a >= b && c < d` lowers to `fcmp; fccmp; b.mi` instead of `fcmp; cset; fcmp; cset; tst; b.ne`.

**Status of the measurements.** During this track the Mac was heavily shared: load average 10–67 from other sessions, and wall times up to 2× normal. Whole-suite geomeans could not separate effects below about 1% from noise. Every run that was taken is reported below, and a clean paired Public + Balanced measurement is deferred to the combined T1–T5 merge. The repeatable result is zig-csv-columnar, 9–24% faster on both corpora in every run, from the exit stub. Compile time is neutral and unkernel cold JIT is unchanged.

The brief also listed loop-carried load/store forwarding and scalar promotion, integer MADD/addressing tightening, latency-aware local scheduling, and hot-loop alignment. None of these was built. The last section explains why, from the diagnosis.

## Diagnosis

Ten slow workloads were profiled with a sampling profiler over `jit_bench` (`sample`, 2.3k samples each). The hot loops were compared with V8 13 TurboFan (`node --print-wasm-code`, liftoff off, tier-up forced). sha256 from `bench_latest` was also checked.

| Workload | Hot code | What V8 does differently | Addressed here |
|---|---|---|---|
| zig-csv-columnar | 1 function, a 5-block/3-branch byte loop | Unrolls 4×: about 1.25 taken branches per byte against our 3. The exit edge with copies (`mov w12,#1; b exit`) was inline, so the hot continuation branched over it. | Exit stub: 3 → 2 taken branches per byte. The rest needs multi-block unrolling (the loop is over the 4-block/2-branch limit of the shared `irUnrollLoops`). |
| nussinov | 2 functions, max/compare loops | Same instruction mix; V8's latch is `cmp; b.ne header` | Latch first fires on both hot loops. |
| sha256 (`bench_latest`) | Round loop with 8 rotating phis | V8 unrolls | Latch first is correctly *rejected*: the exit block reads the old phi registers (`b_final = a_old`), so moving the copies above the branch would change the result. |
| utf-as-encode | Scalar loop | Unrolled 3×; per-iteration code is comparable | No layout gap left. |
| zig-uri-parse | Bitset scan | V8 unrolls the bitset loop | Not addressed (unrolling, shared code). |
| earcut-triangulate | `pointInTriangle`-style f64 tests (66%) | `fcmp; fccmp` chains | FCCMP chains and flag branches: 44 FCCMPs in the module. |
| heat-3d, adi | Stencil and tridiagonal f64 loops | The same `add wN, base, #off; ldr d, [x27, wN, uxtw]` pairs. The samples sit on stores behind FDIV/FMUL chains. | Nothing found: a load after a store to another array can't be forwarded without an alias check, and V8 reloads too. |
| kurbo-bezier-flatten | f64 spill/reload pairs | Fewer spills | Rare (at most 9 sites), so no pass. |
| jsmn-twitter-scan | Tokenizer dispatch | Similar shape | No single hot pattern. |
| aho-corasick-scanner | Call-heavy DFA, bimodal timing | — | Not addressed (known bimodal, per Track S2). |

Two patterns showed up across many workloads, beyond the named ones:

- **Materialized compares tested by CBZ.** A compare whose 0/1 value has another use is not fused into its branch. It lowered to `cmp; cset; cbnz`. Before this branch, public code had 1,821 such pairs and Balanced had 7,593.
- **FP and/or conditions as integer arithmetic.** f32/f64 compares were excluded from compare chains, so an FP `&&` cost two CSETs, a TST and a branch.

Load forwarding, scalar promotion and scheduling had no target in these profiles:

- The redundant loads found (heat-3d, adi) sit behind possibly aliasing stores.
- M5's out-of-order core hides the local reorderings that were tried by hand on nussinov.
- Integer address arithmetic already folds into `[x27, wN, uxtw]` and `[xN, #imm]` forms, which match V8's.

## Design

### Latch first

`irTerm` reaches the latch case when a BR_IF's fall-through block leaves the loop and the back edge needs copies. Before this branch, ARM64 emitted `b.!cc exit; copies; b header`: two branches on the hot path, one of them taken. `armLatchFirst` emits `copies; b.cc header` instead. The exit path then also runs the copies, which is harmless when all of these hold:

- the fall-through block comes after the latch and the back edge goes up (`irBlockStart(back) <= irBlockStart(b) < irBlockStart(fall)`);
- the fall-through block is not cold;
- the loop is innermost (`armInnermost`: no block laid out from the header to the latch is deeper in loops);
- the exit edge needs no copies of its own, and the back edge needs 1–8;
- no copy destination is the register the branch reads (CBZ/TBZ) or a copy scratch register (x15–x17) (`armCopySafeForBranch`);
- no copy destination is live at the start of the exit block (`armCopiesLiveAt`).

`armCopiesLiveAt` asks the same question as x86_64's `irxHomeLiveAt`. It also counts the spill slot of a value with no register or one saved across calls. It is cheaper in three ways:

- it makes one pass for all destinations instead of one per destination;
- it skips blocks that start after the exit, since no value there can be live at the exit's start;
- it rejects most values from their allocation word alone, before reading their live interval.

The restriction to innermost loops comes from compile time. The first version also handled outer latches, and its liveness scans cost 4–7% of compile time on the largest modules (sqlparser-query-ast, wasmparser-module-walk). An outer latch runs once per inner-loop trip, so the branch it saves is worth little. A faster check that assumed allocator non-overlap at the loop header was tried and rejected: compared with the exact scan, it changed code in 33 public and 34 Balanced workloads, so that assumption does not hold for these homes.

Copies never write NZCV (ORR/MOVZ/MOVK/FMOV/LDR/STR/STP), so a B.cond after them still reads the latch compare's flags.

### Exit stub

When the fall-through edge stays in the loop and the taken edge leaves it, and both need copies, ARM64 emitted `b.!cc skip; exit copies; b exit; skip: loop copies`. `armExitStub` emits `b.cc stub; loop copies`, and the stub (`exit copies; b exit`) goes after the function body. It uses the stub table `irTerm` already used when only the taken edge had copies (128 entries; when the table is full, the inline form is kept).

### Loop operand constants

`armPinLoopConstants` runs after `irPinLeafConstants`, in leaf functions with loops. A REMAT constant that is defined outside a loop, used inside it, and needs a register at its use (CMP, ADD or SUB with an immediate that is not encodable, or AND/ORR/EOR with a non-bitmask) gets the lowest free x8–x14 register. The pass updates `ir.usedCallerGpr`. It changes code in 9 public workloads. On csv and nussinov x8–x14 are all taken, so it does not apply there.

### Branch on flags

`armFlagBranch` runs on the branch word that `irBranchWord` returns. Suppose the value the branch tests is a compare, eqz or compare chain that:

- lowers to flags plus a final CSET;
- is in this block, not fused and not dead;
- is the last instruction of the block that emits code.

In that case, `armFlagWord` checks the actual previous code word. If it is a `CSET rN, cc` (CSINC from ZR with a real condition) and the branch is a CBZ/CBNZ, or a TBZ/TBNZ of bit 0, testing rN, the branch becomes `B.cc` or `B.!cc`. "The value the branch tests" means the condition itself, or the first operand of a fused eqz, compare-with-zero or AND-with-constant (the forms `irBranchWord` lowers to CBZ/TBZ).

### FP compare chains

`irClaimChains` takes a new `fpLeaves` argument, `!ir.targetX86`. With it, FP compares (0x5B–0x66) become chain leaves on ARM64. The first leaf lowers through `irCompare` (FCMP). Every later FP leaf lowers through `armFpCcmp` to FCCMP (the quiet form) with the same gate and `irCcmpNzcv` fallback flags that CCMP uses. FCMP and FCCMP set NZCV = 0011 for an unordered pair. Under 0011 every condition `jitFpCondFor` uses (EQ, NE, MI, GT, LS, GE) gives the Wasm result: only `ne` holds. x86_64 passes `false` and keeps its old chains.

## Laws

`tools/verify_all_proofs.sh src/ir_arm64_sched_laws.clvr`: **40/40 proven (bv 40), 0 failed, 0 vacuous, 0 guard-never-true.** The shared files the hooks touch still prove: `src/ir_laws.clvr` 99/99 and `src/jit_laws.clvr` 148/148.

| Group | Laws |
|---|---|
| The register a branch reads, and inversion | `t4_branch_reg_cbz`, `t4_branch_reg_tbz`, `t4_branch_reg_bcond`, `t4_invert_keeps_reg`, `t4_invert_bcond_negates`, `t4_invert_cbz_negates`, `t4_invert_tbz_negates`, `t4_cbz_reads_its_register`, `t4_copy_safe_for_branch` |
| Copies keep NZCV, never branch, and touch only frame/context memory | `t4_flag_model_sees_compares`, `t4_mov_keeps_flags`, `t4_movwide_keeps_flags`, `t4_orr_imm_keeps_flags`, `t4_fmov_keeps_flags`, `t4_slot_access_keeps_flags`, `t4_pair_spill_keeps_flags`, `t4_copy_access_base` |
| Latch first: equivalence and branch sense; the guard is necessary | `t4_latch_first_equiv`, `t4_latch_first_needs_guard`, `t4_latch_first_sense` |
| Exit stub: both paths, branch sense, stub table, patch | `t4_exit_stub_paths`, `t4_exit_stub_sense`, `t4_stub_slots`, `t4_stub_patch` |
| Operand constants: encodability, CMN rewrite, MOVZ/MOVK, register pool | `t4_add_imm_field`, `t4_needs_reg_constants`, `t4_cmn_neg_flags32`, `t4_cmn_neg_flags64`, `t4_pinned_imm32`, `t4_pin_register_pool` |
| Flag branch: CSET decoding, decision equivalence, exact words, exactly when it fires | `t4_cset_field`, `t4_cset_field_only_cset`, `t4_flag_word_equiv`, `t4_flag_word_guard`, `t4_flag_word_exact`, `t4_flag_word_keeps_others` |
| FCCMP: encoding, Wasm semantics of FP and mixed chains with NaN, composition with the flag branch | `t4_fccmp_encoding`, `t4_fccmp_chain_wasm`, `t4_fccmp_after_int`, `t4_fccmp_cset_branch` |

Some laws to note:

- `t4_flag_word_equiv` holds over all 64-bit words: whenever the rewrite changes a branch, the new B.cond is taken exactly when the old CBZ/TBZ was, given the value the CSET wrote.
- `t4_flag_word_guard` is an iff: the rewrite fires exactly for a CSET of the tested register followed by a zero test or a bit-0 test.
- `t4_fccmp_chain_wasm` covers every pair of f32/f64 compare opcodes and every pair of IEEE relations (less, equal, greater, unordered), for both `and` and `or`. In each case the final condition is the Wasm result.

## Correctness

| Check | Result |
|---|---|
| `run_jit_diff.py --fuzz 2000 --seed 21` | 109,045 calls, 0 disagreements |
| `--seed 7` | 109,045 calls, 0 disagreements |
| `--seed 1234` | 109,045 calls, 0 disagreements |
| New adversarial group `arm64_sched` | 2,352 calls, all native, 0 disagreements |
| Public / Balanced results (`expected` checksums) | 152/152 and 152/152 in every benchmark launch |
| x86_64 code + metadata, base vs branch | byte-identical, 305/305 modules |
| `clever c --freestanding --require-noabort` | 0 failed obligations for `src/jit_api.clvr`, `src/jit_x86_64_api.clvr` and `src/api.clvr` |
| `tools/jit_gate.py safety` | 91 sources (27 proof-only): unsafe=0, heap=0. 0 trap sites in every program. Generated C: 0 `fma`/`fmaf`/`__builtin_fma`, `FP_CONTRACT OFF`. The gate still exits 1 on the same nine "attribution failed / in none of the checked programs" lines (`ir_avx`, `ir_neon`, `jit_simd128_*`, `jit_stack`, `jit_wide_arith`) that `70537e6` prints. They predate this branch. |
| `tools/build_unkernel.sh` + `tests/conformance/test_unkernel.py` | 19/19 passed. Cold `ARM64 JIT` of unkernel.wasm (`--no-cache`, 6 alternating runs per build, load average 15–40): base min 2,423 ms / median 2,805 ms, branch min 2,308 ms / median 2,740 ms |

The `arm64_sched` group (`adv_arm64_sched` in `tests/conformance/run_jit_diff.py`) covers:

- swap and rotate loops whose latch copies stay live at the exit;
- TBZ, CBZ and i64 latches;
- early exits with copies on both edges;
- non-encodable CMP/ADD/AND/ORR constants in a leaf loop;
- compares whose 0/1 value flows to the next iteration and to the exit, tested directly and through eqz, `ne 0`, `eq 0`, `and 1`, `and 2` and `lt_s 0`, over i32, i64, integer chains and mixed FP chains;
- thirty f32/f64 and/or chains, used in branches, in values and selects, and in loop conditions, over quiet and signalling NaNs, ±0, ±inf and subnormals.

Its module has 44 flag-branch rewrites and 57 FCCMPs, and it shrinks from 5,032 to 4,800 words.

## Measurements

All on M5 Max. The base is `70537e6`. The final build is the committed one. "v4" is an earlier build with the same five changes, from before latch first was limited to innermost loops and before the flag branch covered fused zero/bit tests.

### Adapter ABBA (`aabba.py`, A/B interleaved per workload, every result checked)

| Run | Load | Public | Balanced `ocorp` |
|---|---:|---:|---:|
| v4, 3 rounds | ~10 | −0.48% (85/152); changed −0.59% (n=137), unchanged +0.47% | −0.95% (90/152); changed −0.76% (n=141), unchanged −3.37% |
| final, 4 rounds | 20–30 | −0.59% (80/152); changed −0.52% (n=131), unchanged −1.03% | −0.18% (77/152); changed −0.11% (n=142), unchanged −1.19% |
| final, 8 rounds, 14 diagnosed workloads | ~25 | −3.90% (8/14) | −1.31% (6/14) |

The unchanged workloads move 0.5–3.4% from noise alone.

zig-csv-columnar improved in every run: −4.2%, −17.4% and −23.5% on public, and −9.4%, −20.0% and −20.1% on Balanced. earcut-triangulate moved −3.7%, −5.4% and +5.6% on public, and −6.1%, −4.8% and −9.7% on Balanced. Nothing else moved consistently.

### Official wasm.fyi runner (5×10, ABBA/BAAB rounds)

At this load, per-run geomeans of the same build ranged from 168 to 305 µs, so medians follow the interference. Because interference only adds time, the per-workload minimum over runs is also given.

| Run | Steady, median of runs | Steady, min of runs | Compile, min of runs |
|---|---:|---:|---:|
| Public, v4, 4 rounds | −0.05% (75/152) | −0.18% (93/152) | +1.03% |
| Public, final, 6 rounds | +6.30% (23/152) | −0.24% (88/152) | +0.09% |

The Balanced official runs were stopped at a load average of 67, and a second public/Balanced pass was cancelled. Both are left to the merge measurement.

### Compile time

The direct compile harness (`clever_wasm_jit_compile_cpu` on each public module, the sum of per-module minimums over alternating runs) found that the first version cost +6.9%. 4–7% of the compile time of sqlparser-query-ast and wasmparser-module-walk went to the latch-first liveness scans. After the one-pass check, block pruning and the innermost-loop limit (see Design), the scan is 1.4% of wasmparser's compile time. With the one-pass check and pruning but before the innermost limit, the whole corpus measured −0.76% (sum) / −0.20% (geomean) in one run and +2.54% / −0.04% in another, at load average 20 or more. The official runner's minimum compile time above is +0.09%. Unkernel cold `ARM64 JIT`: see Correctness.

### bench_latest

`bench_latest/run.py --rounds 5 --iters 41 --warmup-ms 100 --engines clever-jit --no-write`, three alternating launches per build, every result exact. Eight of the ten modules compile to byte-identical code. crc32 and memscan differ only in one entry guard per call (`cset; cbnz` → `b.ls`), and their hot loops are identical, so no difference is expected. The measured spread (−19% to +7%, including identical modules) is load drift. sha256's round loop is unchanged because latch first is rejected there, as the diagnosis explains.

## What was not built, and why

- **Loop-carried load/store forwarding and scalar promotion.** The repeated loads in the profiled stencils (heat-3d, adi, jacobi) follow stores to a different array. Without an alias check that is not a valid rewrite, and V8 reloads there too. A versioned (alias-checked) promotion would reuse the `irGuardedLoop` machinery in shared `ir_guarded.clvr`, which is outside this track's file ownership.
- **Latency-aware local scheduling.** Not built, and no reordering was measured. This is a judgment from the profiles, not a result. The hot samples sit on stores waiting on FDIV/FMUL chains (adi, heat-3d) and on taken branches and CSET-to-branch dependencies (csv, nussinov, earcut). A wide out-of-order core like M5 already overlaps independent work inside a basic block, so a list scheduler would mostly reorder what the hardware reorders anyway. The two dependencies that the hardware cannot remove (CSET to branch, and branches over copies) are what the flag branch, latch first and exit stub remove.
- **MADD and addressing-mode tightening.** Already in place at the base: a fused multiply child lowers to MADD/MSUB/SMADDL/UMADDL in `irIntBinary` (`src/ir_arm64.clvr`), and memory operands use `[x27, wN, uxtw]` and `[xN, #imm]`. In the stencil loops (heat-3d), V8 uses the same one-add-plus-register-offset form per access. FP FMA is never formed (strict IEEE-754).
- **Hot-loop alignment.** Already in place at the base: loop headers get NOPs up to 32 bytes (multi-block loops) or 16 bytes (single-block loops) in `irEmitArm64`. Hot-loop placement is covered by the layout's deeper-successor preference plus the exit stub here, which takes exit copies out of the loop body. A trial build that aligned multi-block loop headers to 64 bytes changed code in 147 public workloads. Against the final build it measured −0.13% geomean with 67 wins and 85 losses (adapter ABBA, 3 rounds), and it grows code, so it was dropped.
- **Multi-block unrolling.** This is the remaining gap on zig-csv-columnar, zig-uri-parse and sha256, where V8 unrolls 3–4×. It belongs in shared `ir_opt.clvr` (`irUnrollLoops`/`irSmallLoopCopies`), which x86_64 also uses.
