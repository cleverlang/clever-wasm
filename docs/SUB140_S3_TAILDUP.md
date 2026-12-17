# Sub-140 µs track S3: dispatch tail duplication and the branch-or-select model

Branch `wt-s3-taildup`, on `fd9e424` (unified Tier-2-only, 164.5 µs). Commits:

| Commit | Change |
|---|---|
| `c2d5c94` | Duplicate indirect dispatch into its back edges and form switches |
| `a5fac75` | Prove tail duplication, switch formation and the select model |
| `346436b` | Test dispatch duplication and switch formation against the interpreter |
| `18b94bd` | Keep branches the module hints as branches |

The new logic is in `src/ir_taildup.clvr` and its laws are in `src/ir_taildup_laws.clvr`. Existing files have only these hooks:

- `ir_opt.clvr`: one call that forms switches, and one `irShouldIfConvert` condition in each of `irIfConvert`'s two select paths.
- `ir_arm64.clvr` and `ir_x86_64.clvr`: the table record, the shared-table jump, the call at each emitted JMP, and `irMarkTailDup` after layout.
- `vm_layout.clvr`, `vm_compile.clvr` and `ir_build.clvr`: the branch-hint cursor and the hint field.

## Result

The track gives a small gain on both suites and both CPUs. It does not get near 140 µs: across all 152 workloads of each suite the effect is about −0.1% to −0.3%. The large wins are on interpreter-style dispatch loops, plus one branch-bound microkernel.

Paired runs time only the workloads whose code changes: 21 on ARM64, plus md4c-gfm-tables and md4c-markdown-html, which change only on x86-64 balanced. Every other workload compiles to byte-identical code on both CPUs.

| Run | Changed-code geomean | W/L | Whole-suite effect (152) |
|---|---:|---:|---:|
| Zen 5 public, 7 rounds, CPU 3 pinned, load 1.2–2.6 | **0.9915** | 14/7 | −0.12% |
| Zen 5 balanced (`ocorp`), same | **0.9918** (+ md4c pair 0.996) | 10/13 | −0.12% |
| M5 Max public, 7 rounds, load 5.5–6.1 | **0.9783** | 11/10 | −0.30% |
| M5 Max balanced (`ocorp`), load 6.1–8.2 | **0.9837** | 14/7 | −0.23% |

Every checksum matches (paired runs check results). The whole-suite effect is the changed-code log-sum spread over 152 workloads; unchanged workloads count as 1.0. In the same runs compile time rose 0.7–1.3% on the changed workloads.

Per-workload, Zen 5 (pinned, 7 rounds):

| Workload | Public | Balanced |
|---|---:|---:|
| moonbit-bytecode-vm | **−13.6%** | +1.1% |
| zig-json-twitter-parse | −2.5% | −6.8% |
| tinygo-json-twitter-parse | −0.8% | **−8.3%** |
| tinygo-url-parse | +3.1% | −6.9% |
| lua-json-parser | −2.8% | +1.7% |
| csv-sales-aggregate | −1.7% | +0.5% |
| cjson-twitter-roundtrip | +0.5% | +2.3% |
| pulldown-cmark-html | +2.3% (code identical) | +0.6% |
| others | within ±1.5% | within ±2.2% |

M5 Max: public moonbit-bytecode-vm −36.5% (1.16 ms → 0.74 ms), balanced moonbit −2.4%. The 7-round M5 run showed three outliers: tinygo-json-twitter-parse balanced +13.4%, tinygo-http-headers public +10.7% and lua-json-parser public +6.2%. Their code changes by 64 bytes (tinygo) or +0.65% (lua). A 15-round rerun at load 3.8–4.1 measured all five suspects within ±2.4%: tinygo-json −2.1% / −1.2%, tinygo-http +2.4% / −2.1%, lua-json −1.4% / −4.4%, brotli +0.4% / +0.3%, ed25519 −0.7% / −0.4% (public / balanced).

Known loss: balanced moonbit-bytecode-vm on Zen 5. It measured +1.1% here, +1.6% in a 5-round run, and 748.3 → 760.2 µs (+1.6%) in 8 pinned rounds. The same module gains 13.6% in public and gains on M5 in both suites. The cause was not diagnosed. Turning the pass off per input would need a profile, which the JIT does not have, so the loss stays.

Microkernels (min of launches):

| Kernel | M5 base → HEAD | Zen 5 base → HEAD |
|---|---:|---:|
| escape scan `i += c == '\\' ? 2 : 1` | 26.4 → 15.0 ms (−43%) | 19.0 → 11.4 ms (−40%) |
| eq/ne compare ladder (switch formation) | 1.04 → 0.56 ms | |
| binary search (stays `csel`/`cmov`) | unchanged | unchanged |

`bench_latest` (fib, sieve, sha256, crc32, quicksort, memscan, bsearch, chacha20, matmul_i32, json_scan) compiles to byte-identical code on ARM64 and x86-64. crc32's CRC-step select, min/max, abs, clamp and bsearch stay selects.

Code size: public moonbit-bytecode-vm grows +2.85% on ARM64 and +3.34% on x86-64, and balanced +2.37% / +3.36%. zig-json grows about 1.6%, lua ×3 +0.6–1.1%, and everything else under 0.9%. Cold unkernel ARM64 JIT (15849/15849 functions native) took base 2154–2156 ms and HEAD 2166–2183 ms, three alternating runs each at load 3.6. That is +0.5–1.3%, well under the 4.0 s limit. Native code went from 18.94 to 18.95 MiB.

## 1. Indirect-dispatch tail duplication

An interpreter loop has one `br_table` that every handler jumps back to. Its indirect branch has one BTB entry for all opcodes, so it predicts poorly. Copying the dispatch into each handler's back edge gives every handler its own indirect branch, whose history predicts the next opcode.

The copy happens at the machine level after layout (`irMarkTailDup`, `irTailDupAt`). At the end of a JMP predecessor, after its phi moves, the emitter replays the dispatch chain instead of jumping to it. SSA, liveness and register assignment are unchanged, and the CFG stays reducible, because each copy ends in jumps to the original successors.

- **Chain** (`itdChain`, `itdNext`). Up to 4 blocks with cost ≤ 12 (instructions plus exit-edge phi moves), ending in an indirect `br_table` (`itdIndirect`: ≥ 6 entries, > 5 runs, ≥ 3 distinct targets). Members are JMP blocks, BR_IF blocks with one cold side (no phis on that side), and loop tests. A loop-test member has one side that leaves its loop and one side that stays in a loop with the same innermost header. Loop tests let top-tested VM loops (`while (pc < n) switch (code[pc])`) be duplicated.
- **Anchor and sites.** The anchor is the first chain member that is a loop header. A copy site is a hot JMP predecessor that the anchor dominates. 4 ≤ K ≤ 96 sites; above 96, the first 96 in layout order get copies (`IRB_TDSITE`). Lua's main loop has about 150 back edges in the balanced build.
- **Stream headers.** A chain whose header compares a running pointer against a parameter in a memory-bounded loop (`ir.minBytes ≠ 0`, CMP 0x49 of BINOP and PARAM) is a stream scan, not a dispatcher, and is left alone (`itdStreamHeader`).
- **Shared tables** (`armSharedTable`, `irxSharedTable`). A copy placed after the original jumps through the original jump table: it rebounds the index, then `ADR`/`lea` to the table, a halfword or word load, add, and `br`/`jmp`. A copy placed before the original gets its own table, and the budget counts that table. The budget is `ITD_BUDGET` = 6144 words per function, at `2·cost + 8` per copy plus `(entries + 1) / 2` for an unshared table. Shared tables cut lua's growth from +5% to +0.63%.
- **Switch formation** (`irFormSwitches`, `itsChain`). A ladder of at least 4 i32 equality tests on one key (`eq`, `ne`, `eqz`, bare truth) becomes a `br_table` on `key − lo`. Conditions: span < 256 and < 4 × cases, at most 64 cases, the chain stops at a repeated constant, and every case's phi inputs agree. The tail duplicator then handles the new table like any other.

## 2. Branch or select (`irShouldIfConvert`)

Audit of the converters before this change:

- `irIfConvert` converts two-return diamonds with ≤ 2 pure ops per arm, and triangles or diamonds with ≤ 1 op (≤ 3 for the select-hinted CRC latch, `irSelectableDiamond`).
- `armMergeDiamond` merges in-loop latch diamonds with ≤ 4 pure ops.

Neither asked whether the branch was predictable. A `csel` costs a data dependence on the condition, and a predictable branch costs nothing. The model keeps the branch in two cases:

1. **Loop-invariant condition.** The branch block is in a loop and the condition is defined outside it.
2. **Rare event on a loop-carried value.** The condition is an equality against a constant, an `eqz`, or a bare loaded value, where loaded means a load in the loop reached through ≤ 3 UNOP/COPY steps (AND-masked values excluded). In addition, a join phi is loop-carried: either the join is the innermost header, or the phi feeds a header phi directly or through one BINOP/UNOP.

   Escape checks, sentinel and error tests mostly go one way, and a select would put the load's latency on the loop-carried chain. The escape scan above is this case.

Ordering compares (`lt`/`gt`/…) and bit tests stay selects: min/max, clamp, bsearch and CRC steps are data-dependent and mispredict. Both converters and the two-return select call the model. Cold arms were already laid out of line (`IRB_COLD`), and tail duplication only copies onto hot edges.

**Branch hints.** `metadata.code.branch_hint` was honored only by the AOT C backend. The bytecode lowering now reads a well-formed section with a cursor in `CompileState` (`bhNoteSection`, `bhBeginFunction`, `bhAt`). It stores the hint in the unused aux3 field of the `br_if`/`if` word (1 unlikely, 2 likely), and the IR builder keeps it as the BR_IF terminator's extra field. `irShouldIfConvert` keeps any hinted branch a branch. A malformed section is ignored as a whole. A pass that rebuilds a branch drops the hint, and the static model then decides.

No corpus module carries the section, so corpus code is identical with and without this commit on both CPUs. wabt 1.0.42 parses the annotation but drops it, so the tests assemble hinted modules byte by byte.

## Verification

- `--require-noabort` for `src/jit_api.clvr`, `src/jit_x86_64_api.clvr` and `src/api.clvr` with CleverLang 0.3.2 (`cleverlang-032-switch`).
- `tools/jit_gate.py safety`: 0 trap sites, 0 unsafe and 0 heap in every touched file and every program. The generated C has no FMA, `abort`, `malloc` or `__builtin_trap`.
  - The gate's summary still says FAILED for seven files it cannot attribute to a program (`ir_avx`, `ir_neon`, `jit_simd128_*`, `jit_stack`, `jit_wide_arith`). `fd9e424` fails identically.
- `tools/verify_all_proofs.sh src/ir_taildup_laws.clvr`: 21/21 proven by bv, 0 failed, 0 vacuous, 0 guard-never-true. `tools/prove_jit_laws.sh`: ok, no `sorryAx`. The laws cover:
  - switch indexing: i32 subtraction, signed order, range with overflow guard, injectivity, test forms, table = chain, density bounds;
  - the shared-table jump: ADR reach, halfword and word entry targets, neighbouring entries, the default branch, the bounds test, and the x86 rel32 target;
  - the budget arithmetic;
  - the select model: the ARM select is trap-free, select = branch with phi arguments in either order, and ordering compares stay selects;
  - hint encoding: invisible to the interpreter and CFG scan, round-trips exactly.
- ARM64 `run_jit_diff.py --fuzz 2000 --seed 21`: 91,945 calls (conformance 64/64, adversarial 35,187, fuzz 8,000), 0 disagreements. Seeds 7 and 1234 (fuzz 700): 0.
- x86-64 on Zen 5, `run_jit_x86_64_diff.py --fuzz 2000`, seeds 21 and 7: 102,871 calls each, 0 disagreements.
- New adversarial groups, run on both CPUs:
  - `dispatch`: a 12-way VM with trap/return/exit arms, a VM with a cold pc check, a DFA transition table, a two-fetch dispatcher, eq/ne/eqz ladders, negative/duplicate constants, a sparse table, an i64 key, and copies padded with 450 locals.
  - `branch_hints`: hinted and plain min diamonds, a hinted escape loop and latch, a hint on a non-branch.
  - `branch_hints_malformed`.
- `tools/build_unkernel.sh` builds, and the kernel boots to a shell (`uname -a` → Linux 7.3.8+, `BOOT_OK`).

## Limits and notes

- Benchmarks shared their hosts. Zen 5 ran beside another session's job on CPU 0, with this run pinned to CPU 3. Load on the M5 ranged from 3.6 to 8.2 during the final runs.
- Copies stop once a function's budget (6144 words) is used. A site that layout places before the dispatch block pays for an unshared table.
- The JIT still ignores hints in passes other than the if-converters: block layout and the tail duplicator's hot/cold test use their own heuristics.
