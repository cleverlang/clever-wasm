# Integration, 2026-12-19

Four branches merged into main `6f637ec`, each with `--no-ff`. The spec suites ran before each merge was committed; the full checks
of merges 2 and 3 finished while the next merge was under way.

| # | Branch | Merge | What it brings |
| --- | --- | --- | --- |
| 1 | `fix/scorp-correctness` | `a0813dd` | compare-fusion miscompile, host NaN bits on both tiers, engine limits for real programs, native stack limit ([SCORP_CORRECTNESS](SCORP_CORRECTNESS.md)) |
| 2 | `wt-w3-2-tailcall-funcref` | `7a0220b` | native tail calls, typed function references, every table instruction, 64-bit tables ([WASM3_JIT_CALLS_TABLES](WASM3_JIT_CALLS_TABLES.md)) |
| 3 | `wt-w3-3-mem64-atomics` | `4aeb0d7` | native multi-memory, memory64, 1-byte pages, threads atomics ([WASM3_JIT_MEM64_ATOMICS](WASM3_JIT_MEM64_ATOMICS.md)) |
| 4 | `wt-w3-4-gc-cont-comp` | `b90176f` | native gc and stack switching, component tag section ([WASM3_JIT_GC_CONT](WASM3_JIT_GC_CONT.md)) |

## 1. Conflicts

Every conflict in the sources was resolved to the union of both sides. The merge messages list them one by one. The ones
that matter to later work:

**Numbers two branches had both taken.**

| Resource | Now |
| --- | --- |
| IR opcodes | 60..65 exceptions, 80..90 calls and tables, 100..110 memories and atomics, 120..125 gc and continuations |
| `CwJitCtx.reserved[]` | 3..16 exceptions, 17 `memory.grow` helper (ctx + 336), 18 gc helper (ctx + 344), 19 / 23 / 24 ARM64 LL/SC saves, 20..24 bridge, 25 stack limit |
| `W3X_*` header slots | 24 `W3X_CONT_HIT` (was 29, the tag table), 25 `W3X_CLEAN` (new) |
| `FEAT_INTERP_ONLY` | `0x40`: only declared function supertypes keep a whole module interpreted |

**Limits.** The larger value everywhere, and the code that assumed the smaller one follows: canonical type indices use 12
bits, the control-stack mask covers 4,096 frames.

**Places where two branches meet without a textual conflict.** No branch could test these, so each has a new test that both
tiers run.

- `call_ref` and `call_indirect` through another table, inside a `try_table`: their exceptions skipped the function's own
  handlers (`w3_cross_calls.wast`).
- Memory growth, bulk operations and atomics inside `try_table` regions and below the re-entry bridge
  (`w3_cross_memory.wast`).
- Exceptions out of a `resume`; interpreted code in a continuation that would enter native code; an interpreted allocation
  below native frames that finds the gc heap full; references of finished calls that kept objects alive
  (`w3_cross_gc.wast`, `w3_cross_cont.wast`). WASM3_JIT_GC_CONT.md has the design.

**Certificates.** No `*.proofs.json` was merged by hand. All 35 were regenerated from the merged sources (`5078f70`).

## 2. Verification

| Check | ARM64 (M5 Max) | x86_64 (EPYC 9B45) |
| --- | --- | --- |
| spec suites (12), both tiers on every assertion | 0 failures, 0 differences | 0 failures, 0 differences |
| law files, no certificate cache | 35 files, 1,767 laws | 35 files, 1,761 laws at `5078f70` |
| JIT against interpreter (`run_jit_diff.py`, `run_jit_x86_64_diff.py`) | 124,931 agree | 133,457 agree |
| memories and atomics (`test_w3_mem_jit.py`) | 13,932 agree, half of them without LSE | 6,966 agree |
| `run_regressions.py`: 12 modules, both tiers | 5,610 calls, 0 failed | 5,610 calls, 0 failed |
| `wasm_smith_fuzz.py`, `CW_JIT_THREADS=1`, 12,000 modules | 0 findings (V8: 138,776 calls agree) | 0 findings (V8: 137,043, Wasmtime: 156,976) |
| the same with raw NaNs, 10,000 modules | 0 findings | 0 findings |
| compare-fusion, Csmith and NaN repros, every export | both tiers agree, as does Wasmtime | the same |
| 175 limit repros | 169 agree with Wasmtime, 6 as in SCORP_CORRECTNESS | the same |
| `stack_limits.c` | 616 calls, 0 failed | 616 calls, 0 failed |
| 152 public wasm.fyi workloads, results as published | 152 of 152 | 152 of 152 |
| JIT gate (`tools/build_jit.sh`) | passes, all stages, 867 s | ARM64 only |

- Each merge commit passed an ARM64 check of its own (every law, spec suites, differential, stress, regressions), except that two
  stress modules timed out at merge 2. Run again, both pass in under a second.
- Calls that run native, by suite: `core` 17,137 of 17,147, `memory64` all 7,990, `multi-memory` all 654, `exceptions` all 86,
  `gc` 586 of 611, `stack-switching` all 40, `legacy-exceptions` 11 of 78.
- The spec converter skips what it skipped on the branches: 1,005 assertions in `core`, 518 in `simd`, 358 in the others.
- Laws: `w3m_slot_access_in_mem` ran into the solver's 60 s limit whenever the machine was busy, which fails the gate. It is now two
  laws that take seconds (`5dcb983`). `1ed25e7` adds five.
- All of this ran on the final sources (`1ed25e7`), except the raw-NaN fuzz, the repros on ARM64, `stack_limits.c`, the real programs
  and the x86_64 laws: those ran on merge 4 (`b90176f`), before the last two source commits.
- Real programs (`diff.py`; JIT, interpreter, V8, Wasmtime), ARM64: 672 modules, no wrong result. 585 agree on every engine, 79
  export nothing to call, and the other 8 are the ones SCORP_CORRECTNESS lists. x86_64: 656 modules, the same classes, no wrong result.
- The 150 PolyBench programs that import WASI, with those imports stubbed, JIT on x86_64: 145 return what Wasmtime returns, the
  five `floyd-warshall` exceed the CPU limit, as before.

## 3. Speed against main (`6f637ec`)

Persistent processes, alternating batches, best sample of each, a second copy of main as control. Below 1 is faster.

| | geomean | more than 3% slower |
| --- | ---: | --- |
| x86_64 calls (`b90176f`) | 0.980 | `md4c-markdown-html` 1.057, `md4c-gfm-tables` 1.056, `url-normalize-parse` 1.039 |
| x86_64 compile (`b90176f`) | 1.012 | eight, at most 1.05 (`as-btree-index`) |
| ARM64 calls (`1ed25e7`) | 0.999 | `moonbit-bytecode-vm`, 1.04 (copies of one build differ by 1.03) |
| ARM64 compile (`1ed25e7`) | 1.004 | none confirmed: two copies of the same build differ by 3% on average here |

- The x86_64 call regressions arrive with merge 1. SCORP_CORRECTNESS traces `md4c` to code placement.
- ARM64 compile: the Wasm 3.0 tracks lengthened the opcode predicates that every pass evaluates. Bit sets (`1ed25e7`) took back 3% of
  the instructions.
- A first comparison showed ARM64 compiles 5% slower, small modules 15%, and a few calls 5 to 15%. That was the harness: two copies of
  main took turns with one merged build, so main's code was more often still cached. The ARM64 numbers above use two copies of each
  build in balanced order; the call geomean is from the first harness, which can only have favoured main.

## 4. Still interpreted, still refused

- Modules with declared function supertypes, as a whole (`FEAT_FUNCSUB`).
- Functions with a legacy `try`, and those with tags whose payload has a `v128` or more than 8 values. Their callees are native.
- `v128` accesses in modules with several memories, a 64-bit memory or 1-byte pages.
- Code inside a continuation whose function is interpreted stays interpreted until the continuation ends.
- Refused, as before: 32,768 or more functions, a first table of more than 65,536 entries, a `br_table` with more than 65,535
  targets.

## 5. Fifth merge: `fix/deterministic-jit` (`94da9e7`)

It came in after main had moved to `280ce91`. The compiled code no longer depends on the number of threads or on timing
([DETERMINISTIC_JIT](DETERMINISTIC_JIT.md)). Only certificates conflicted; they were regenerated.

**A miscompile, fixed in `5488877`.** The x86_64 fuzz after this merge found it, but main `6f637ec` already had it:
`i64.rem_u` by 2^32 to 2^63 returned the dividend when the result had no register. `spill_div.wasm` holds the regression:
59 of its 2,816 calls were wrong before. ARM64 is not affected.

| | ARM64 | x86_64 (Zen 5) |
| --- | --- | --- |
| gate (`tools/build_jit.sh`), at the merge | passes, all stages | ARM64 only |
| determinism, 1, 4 and 8 threads, 30 compilations each | 175 modules, all equal | |
| spec suites (12), both tiers | 0 failures | 0 failures |
| JIT against interpreter | 124,931 agree, at the merge | 133,457 agree |
| `test_w3_mem_jit.py` | 13,932 agree | 6,966 agree |
| `run_regressions.py`: 13 modules, both tiers | 8,426 calls, 0 failed | 8,426 calls, 0 failed |
| fuzz, one thread | 12,000 modules, 0 findings | 24,000 modules, 0 wrong results |
| fuzz, raw NaNs | 10,000 modules, 0 findings | 10,000 modules, 0 findings |
| 152 wasm.fyi workloads | 152 correct | 152 correct, at the merge |
| law files, no certificate cache | | 35 files, 1,769 laws |

- Rows without a note ran with the fix. It changes only `src/ir_x86_64.clvr`, which no ARM64 build contains.
- The x86_64 fuzz reported one module more: Wasmtime's script format cannot express "a non-null exnref". The fuzzer now counts
  such calls as not compared.
- The laws ran on x86_64 because the Mac was too busy for the solver's 60 s limit. `source_sha256` in the certificates
  depends on the machine and the path; the laws and their keys do not.

**Speed, x86_64, against main `6f637ec`:** calls 0.982, compile 1.000. More than 3% slower: `md4c-markdown-html` 1.051,
`meshoptimizer-vertex-cache` 1.048, `toml-manifest-parse` 1.048, `url-normalize-parse` 1.034, `zig-chacha20-poly1305` 1.031.

**Not measured:** ARM64 speed after this merge. The Mac had a load of 300 from other work. DETERMINISTIC_JIT measured the calls at
1.000 against merge 4. Compile time with 4 and 8 threads is still open there.
