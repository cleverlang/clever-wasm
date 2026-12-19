# Integration, 2026-12-19

**Status: not finished.** The full ARM64 gate has not passed on the final sources yet, the certificates are older than the last
two source commits, and main has not been fast-forwarded. Section 5 lists what is left.

Four branches merged into main `6f637ec`, each with `--no-ff`, and checked after each merge.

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
| law files, no certificate cache | 34 of 35 files at `5078f70`, see below | 35 files, 1,761 laws at `5078f70` |
| JIT against interpreter (`run_jit_diff.py`, `run_jit_x86_64_diff.py`) | 121,731 agree (`b90176f`) | 133,457 agree |
| memories and atomics (`test_w3_mem_jit.py`) | 13,932 agree, half of them without LSE | 6,966 agree |
| `run_regressions.py`: 12 modules, both tiers | 5,610 calls, 0 failed | 5,610 calls, 0 failed |
| `wasm_smith_fuzz.py`, `CW_JIT_THREADS=1`, 12,000 modules | 0 findings (V8: 138,776 calls agree) | 0 findings (V8: 137,043, Wasmtime: 156,976) |
| the same with raw NaNs, 10,000 modules | 0 findings | 0 findings |
| compare-fusion, Csmith and NaN repros, every export | both tiers agree, as does Wasmtime | the same |
| 175 limit repros | 169 agree with Wasmtime, 6 as in SCORP_CORRECTNESS | the same |
| `stack_limits.c` | 616 calls, 0 failed | 616 calls, 0 failed |
| 152 public wasm.fyi workloads, results as published | 152 of 152 | 152 of 152 |
| JIT gate (`tools/build_jit.sh`) | **open**, see section 5 | ARM64 only |

- Each merge passed its own ARM64 gate before the next was accepted. The gate of merge 2 had two stress modules time out while the
  Mac slept; both pass when run again.
- Calls that run native, by suite: `core` 17,137 of 17,147, `memory64` all 7,990, `multi-memory` all 654, `exceptions` all 86,
  `gc` 586 of 611, `stack-switching` all 40, `legacy-exceptions` 11 of 78.
- The spec converter skips what it skipped on the branches: 1,005 assertions in `core`, 518 in `simd`, 358 in the others.
- Laws: on ARM64 one law of 1,761, `w3m_slot_access_in_mem`, ran into the solver's 60 s limit on the loaded machine. It is now two
  laws that take seconds (`5dcb983`). `1ed25e7` adds five. The changed files prove: `ir_laws` 111, `jit_w3_mem_laws` 33.
- Run on the final sources (`1ed25e7`): all x86_64 rows except the laws, the raw-NaN fuzz and `stack_limits.c`, and the 152
  workloads on ARM64. The other ARM64 rows are from `b90176f`, before the two last source commits.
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
| ARM64 calls (`1ed25e7`) | 0.999 | none confirmed; `moonbit-markdown-lexer` 1.128 in one run, not repeated |
| ARM64 compile (`1ed25e7`) | 1.026 to 1.05 | **open**: small modules, up to 1.19 in one run |

- The x86_64 call regressions arrive with merge 1. SCORP_CORRECTNESS traces `md4c` to code placement.
- ARM64 compile: the Wasm 3.0 tracks lengthened the opcode predicates that every pass evaluates. Bit sets (`1ed25e7`) took back 3%
  of the instructions. A wall-clock cost of 3 to 5% is left. Side by side it appears with merge 1 (1.035) and does not grow after
  it, but the two copies of main differ by 2% in that run. Its cause is not known.

## 4. Still interpreted, still refused

- Modules with declared function supertypes, as a whole (`FEAT_FUNCSUB`).
- Functions with a legacy `try`, and those with tags whose payload has a `v128` or more than 8 values. Their callees are native.
- `v128` accesses in modules with several memories, a 64-bit memory or 1-byte pages.
- Code inside a continuation whose function is interpreted stays interpreted until the continuation ends.
- Refused, as before: 32,768 or more functions, a first table of more than 65,536 entries, a `br_table` with more than 65,535
  targets.

## 5. Left to do

1. `tools/build_jit.sh` on ARM64 at the final sources. Earlier runs stopped on a full disk and on the law above, not on a test.
2. Regenerate all `*.proofs.json` (older than `5dcb983` and `1ed25e7`).
3. Repeat the ARM64 spec suites and fuzz at the final sources.
4. Find the ARM64 compile cost, or accept it.
5. Fast-forward main from `6f637ec`.
6. Then merge `fix/deterministic-jit` (`a4c6aca`, merges cleanly at `1ed25e7`); regressions, the 152 workloads, the determinism test
   with 1, 4 and 8 threads, receipts; fast-forward main again.
