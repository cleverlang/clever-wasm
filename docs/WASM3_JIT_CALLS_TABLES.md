# Wasm 3.0 native calls and tables (Track W3-2)

Both JITs (ARM64 and x86_64) now compile, natively and without interpreter fallback:

| Feature | Instructions |
| --- | --- |
| Tail calls | `return_call`, `return_call_indirect` (any table, 32- or 64-bit), `return_call_ref` |
| Typed function references | `call_ref`, `ref.as_non_null`, `br_on_null`, `br_on_non_null`, `ref.eq`, non-defaultable / ref-typed locals |
| Every table | `call_indirect` through any table, `table.get` / `table.set` of any table, `table.size`, `table.grow`, `table.fill`, `table.copy`, `table.init`, `elem.drop` |
| 64-bit tables | modules with `table i64` are no longer interpreter-only (`FEAT_TABLE64` left `FEAT_INTERP_ONLY`) |

A tail call is a true tail call: the frame is torn down before a branch to the callee, so the native
stack stays O(1) over any chain of tail calls, including chains that pass through imports or
interpreted functions. A 1,000,000-deep mutual recursion through each tail-call form runs natively on
both architectures (`tests/conformance/wast/w3_tail_calls.wast`).

## Design

**Where the code is.** `src/jit_w3_calls.clvr` (both JITs: bytecode analysis, SSA lowering, type
constraints), `src/jit_w3_calls_arm64.clvr`, `src/jit_w3_calls_x86_64.clvr` (instruction selection),
`src/jit_w3_calls_laws.clvr` (+ `.proofs.json`). The shared files keep one-line hooks:
`src/jit_cfg.clvr` (one analysis branch, any table for `table.get` / `table.set`), `src/ir_build.clvr`
(lowering branch, self-tail loop, ref-typed locals), `src/ir_arm64.clvr` / `src/ir_x86_64.clvr`
(dispatch), `src/ir_types.clvr` (opcodes), `src/x86_64_emit.clvr` (dispatch-table layout),
`src/vm_gc.clvr` (`call_ref` records its canonical type in the unused immediate word),
`src/vm_types.clvr` (`FEAT_INTERP_ONLY`).

**IR opcodes 80..99** (reserved for this track; 80..90 used):

| Op | | Kind |
| --- | --- | --- |
| 80 `IR_TCALL` | `return_call f` | call; its block returns the results |
| 81 `IR_TCALL_REF` | tail call of function index A | call |
| 82 `IR_CALL_REF` | call of function index A | call |
| 83 `IR_FUNC_OF` | checked function of table element A | inline (traps 8 / 9 / 8 / 10) |
| 84 `IR_AS_NON_NULL` | A, trap 18 if null | inline |
| 85 `IR_TABLE_SIZE` | | inline |
| 86 `IR_TABLE_GROW` | | call-like, inline loop |
| 87..89 `IR_TABLE_FILL` / `_COPY` / `_INIT` | | call-like, inline loop |
| 90 `IR_ELEM_DROP` | | inline store |

`return_call_indirect` and `call_indirect` through another table (or a 64-bit table zero) lower to
`IR_FUNC_OF` followed by `IR_TCALL_REF` / `IR_CALL_REF`; `return_call_ref` / `call_ref` pass the
reference itself, which is the function index (null is all ones).

**Tail call, ARM64.** One parallel copy puts the arguments in their ABI homes (x0..x7, d0..d7, then
the context's argument slots) and the callee index in x16. The frame pop (`jFrame`) restores the
preserved registers, LR and x29 (whose bits are the call depth and the value-stack base this function
was entered with) and returns SP to its entry value. Then `b callee` or `br x16` (through the function
table) enters the callee's checked entry. The callee sees the call depth and value-stack base of the
function it replaces, exactly the interpreter's frame reuse, and returns to that function's caller.

**Tail call, x86_64.** The same parallel copy (callee index in r11), then the frame restore (callee-saved
pops, the depth budget in rbp stepped back, RSP at this function's return address), then `jmp` to the
callee's typed entry or `jmp r10` through the function-indexed typed dispatch table.

**Self tail call.** `return_call` of the function itself is a loop: the arguments are rebound in
parallel, the other locals reset to zero (ref locals to null by the function's `OP_REF_LOCALS`), and
control goes back to the body. Functions whose bytecode is too large for one SSA graph (region mode)
keep their tail calls in the interpreter.

**Calls through a function index.** `call_ref` checks `index < nFuncs` (TRAP_NULL_REF, 18, otherwise:
the null reference is all ones) and calls through the function table. A table element is checked in
the interpreter's order: bounds (8), null (9), function range (8), exact canonical signature (10).
The value-stack and call-depth budgets step around the call as for `call_indirect`.

**Tables.** Table zero keeps its fixed slots and length in the context. Any other table reads its
descriptor (base, length, capacity) at run time. `table.fill` / `copy` / `init` check both ranges before
any slot changes and copy like `memmove`; `table.grow` grows by up to the capacity and `VM_TABLE_CAP`.

## Receipts

### Formal verification

`src/jit_w3_calls_laws.clvr`: **18 / 18 proven by `bv`** (CaDiCaL refutation, LRAT re-checked by the
Clever kernel), **0 failed, 0 vacuous**; certificates in `src/jit_w3_calls_laws.proofs.json`.

| Law | Statement |
| --- | --- |
| `w3c_range_check_is_interpreter` | the emitted range check equals `checkRangeBounds` |
| `w3c_index32_compare` | W-register and 64-bit compares of a zero-extended index agree |
| `w3c_range_covers_slots` | every slot written is inside the checked range |
| `w3c_grow_is_interpreter`, `w3c_grow_fits` | `table.grow`'s success test is the interpreter's and never wraps |
| `w3c_null_test`, `w3c_ref_check_excludes_null` | `ADDS #1` / `CMP -1` test null; `index < nFuncs` excludes null |
| `w3c_nonnull_flag`, `w3c_ref_eq` | `br_on_null` / `br_on_non_null` / `ref.eq` lowerings |
| `w3c_codes` | trap codes and flags are the interpreter's |
| `w3c_func_of_imm`, `w3c_call_info`, `w3c_func_word_offset`, `w3c_slot_address` | packings and addresses round-trip |
| `w3a_indexed_transfers` | the A64 pre/post-indexed transfers move by exactly +8 / -8 |
| `w3c_ir_range`, `w3c_ir_calls`, `w3c_tail_ownership` | opcodes stay in 80..99; call and operand classification |

Because the shared IR predicates changed (`irIsCall`, `irHasA`, ...), every law file was re-proved
with `tools/verify_all_proofs.sh`: **32 files, 1,683 / 1,683 laws proven, 0 failed, 0 vacuous,
0 guard-never-true**; the refreshed certificates are committed. `tools/prove_jit_laws.sh` (the gate's
step 3) now also proves `src/jit_w3_calls_laws.clvr`.

### Safety gate

`python3 tools/jit_gate.py safety`: **ok**. `src/jit_w3_calls.clvr` (both JITs), `src/jit_w3_calls_arm64.clvr`
and `src/jit_w3_calls_x86_64.clvr` are registered programs: unsafe 0, heap 0, trap sites 0; the generated
C has 0 trap / abort / exit / malloc / free / fma calls.

`tools/build_jit.sh --no-bench --fuzz 200 --stress 100`: **`build_jit: ok`, exit 0** (1,157 s): noabort
builds, safety, proofs (`jit_laws` 148/148, `laws` 128/128, every `wasm3*_laws`, `jit_w3_calls_laws`
18/18), differential conformance and stress below.

### Spec testsuite (`tests/conformance/run_wasm3_spec.py`, every suite)

Every suite, both architectures (ARM64: Apple M5 Max, macOS; x86_64: AMD EPYC 9B45, Linux), final
code. The gate (0 failures, 0 unconverted files, 0 interpreter/JIT disagreements) passes on both, with
identical counts. "calls (native)" counts assertion calls whose function ran as JIT code.

| Suite | pass | fail | interp≠JIT | calls (native), before | calls (native), after | modules JIT-compiled, before → after |
|---|---:|---:|---:|---:|---:|---:|
| `core` | 20243 | 0 | 0 | 17147 (16867) | 17147 (**17134**) | 1064 → 1064 |
| `typed-funcrefs` | 1340 | 0 | 0 | 797 (626) | 797 (**786**) | 165 → 165 |
| `bulk-memory` | 7369 | 0 | 0 | 7029 (6276) | 7029 (**7028**) | 180 → 180 |
| `memory64` | 8506 | 0 | 0 | 7990 (5492) | 7990 (**6462**) | 85 → **133** |
| `clever-wasm` (incl. the two new files) | 211 | 0 | 0 | — | 188 (123) | — |
| `multi-memory`, `simd`, `relaxed-simd`, `exceptions`, `legacy-exceptions`, `gc`, `stack-switching` | all | 0 | 0 | unchanged | unchanged | unchanged |

"Before" is HEAD (`147067f`) on the same machine. New test files:

| File | Calls | Native | What |
| --- | ---: | ---: | --- |
| `tests/conformance/wast/w3_tail_calls.wast` | 24 | 22 | 1,000,000-deep mutual recursion via `return_call`, `return_call_indirect` (table 0 and a second table), `return_call_ref`; a `call_ref` loop; 20 mixed i64/f64 arguments 1,000,000 deep (stack arguments); self tail loop with local reset; a frame with spills; tail call to an import; native ↔ interpreted chain; every trap (uninitialized / undefined element, signature mismatch, null reference) |
| `tests/conformance/wast/w3_tables.wast` | 101 | 101 | four tables incl. `(ref null $t)`; size, grow, get/set, `call_indirect` on tables 1 and 3, init, `elem.drop`, fill, overlapping copy both directions, cross-table copy; `ref.as_non_null`, `br_on_null`, `br_on_non_null`; 64-bit tables |

The two interpreted calls in `w3_tail_calls.wast` are the test's deliberately interpreted function (it
uses atomics) at the far end of the native ↔ interpreted chain. The remaining non-native calls in the
suites are outside this track: `type-rec` and a GC element segment (GC modules), `br_table` "large",
`func` "large-sig" and `call` "return-from-long-argument-list" (signature limits).

### Differential and stress testing

- x86_64 JIT vs interpreter over every function of the spec suites
  (`tests/conformance/run_jit_x86_64_diff.py`): **132,572 / 132,572 calls agree, 0 disagreements**.
- ARM64 JIT vs interpreter (`tools/build_jit.sh` step 4, conformance + adversarial + fuzz 200):
  **120,846 / 120,846 calls agree, 0 disagreements**.
- `run_jit_stress` (step 4, 100 modules in serial, parallel, lazy and fast modes): **13,152 calls,
  0 findings**.
- **O(1) stack.** `w3_tail_calls.wast` passes with the native stack limited to 1 MiB
  (`ulimit -s 1024`; JIT code runs on the main thread). A 1,000,000-deep chain would need at least
  16 MiB if any frame stayed behind.

### `wasm.fyi` 152 workloads

**Byte-identical code on both architectures.** Each of the 152 modules was compiled by HEAD (`147067f`)
and by this branch, one compile thread (`CW_JIT_THREADS=1`, which makes the image deterministic), and
the whole code image plus every function's entry offset and flags compared:

| | identical images | different | functions native (HEAD / branch) |
| --- | ---: | ---: | ---: |
| ARM64 (M5 Max) | **152 / 152** | 0 | 9183 / 9183 of 9286 |
| x86_64 (EPYC 9B45) | **152 / 152** | 0 | 9286 / 9286 of 9286 |

The steady state of these workloads therefore cannot change: they run the same instructions. (None of
them uses a tail call, a typed reference or a table other than table zero.)

**Timing (ARM64, M5 Max, P-core pinned: `taskpolicy -B` and `taskpolicy -t 0 -l 0`).** HEAD and branch
builds of the wasm.fyi adapter (`adapters/wasm-fyi`), driven over adapter protocol v1: per workload,
4 interleaved rounds (A B, B A, A B, B A), each a fresh process, compile, instantiate, 3 warm-up calls and
15 timed samples; the median sample per round, the median over rounds per engine.

| | workloads | correct results | steady GM, HEAD | steady GM, branch | branch / HEAD |
| --- | ---: | ---: | ---: | ---: | ---: |
| ARM64 | 152 | 152 / 152 | 152.43 µs | 152.04 µs | **0.9974** |

The machine was shared during the run (load average about 15 to 20), so single workloads moved by up
to -21% / +3% in both directions. With identical code, that spread is noise, not a change.

## Limits

- Functions large enough for region mode keep tail calls and calls through references in the
  interpreter (the whole function falls back; the rest of the module stays native).
- Modules with GC types, declared function subtypes, legacy exceptions or continuations remain
  interpreter-only, as before; the remaining fallbacks in the spec suites (`type-rec`, a GC element
  segment in `table_init.wast`, `br_table` "large", `func` "large-sig", `call`
  "return-from-long-argument-list") predate this track.

## Reproduce

```sh
export CLEVER_BIN=/path/to/clever   # CleverLang 0.3.2
JIT_REBUILD=1 tools/build_jit_bin.sh
python3 tests/conformance/run_wasm3_spec.py                      # every suite, ARM64
tools/build_jit.sh --no-bench --fuzz 200 --stress 100
$CLEVER_BIN prove src/jit_w3_calls_laws.clvr -o src/jit_w3_calls_laws.proofs.json
$CLEVER_BIN laws src/jit_w3_calls_laws.clvr --vacuity
# x86_64 (Linux): emit with CLVR=$CLEVER_BIN tools/build_jit_x86_64.sh emit, then on the host
tools/build_jit_x86_64.sh cc && python3 tests/conformance/run_wasm3_spec.py
python3 tests/conformance/run_jit_x86_64_diff.py --known tests/conformance/known_x86_64_ea71cb2.txt
```
