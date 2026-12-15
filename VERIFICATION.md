# Verification & Safety

Every release build of `clever-wasm` clears mechanical, formal, and differential gates across both **ARM64 (Apple Silicon)** and **x86_64 (AMD Zen 5)** with zero failures.

---

## Gate Summary

| Gate | Scope | Result |
|---|---|---|
| **Zero-Trap Compilation** (`--require-noabort`) | `src/jit_api.clvr` (ARM64) & `src/jit_x86_64_api.clvr` (x86_64) | **PASS** — `0` trap sites (`0` Flow instructions), `@noabort(strict)` |
| **Zero `unsafe` & Zero Heap** (`tools/jit_gate.py`) | CleverLang sources + linked C | **PASS** — `unsafe=0`, `heap=0`, `__builtin_trap/abort/exit/malloc/calloc/realloc/free = 0` |
| **Formal Proofs (Empty Cache)** | `src/jit_laws.clvr` (102) + `src/jit_x86_64_laws.clvr` (18) + `src/laws.clvr` (128) | **248 / 248 PROVEN** (`0` failed, `0` vacuous) |
| **ARM64 Differential Conformance** (`--fuzz 1000`) | Bit-exact status, results, memory, globals vs verified interpreter | **59,181 / 59,181 PASS** (`0` disagreements) |
| **x86_64 Differential Conformance** (`--fuzz 1000`) | Bit-exact status, results, memory, globals vs verified interpreter | **59,181 / 59,181 PASS** (`0` disagreements) |
| **Freestanding C11 Audit** | `clang -std=c11 -ffreestanding -nostdlib -fno-builtin -O2 -Wall -Wextra -Werror -c dist/clever_wasm.c` | **PASS** — `0` warnings, `0` undefined symbols |
| **Validation & Execution Conformance** | 389 valid & adversarial `.wasm` modules vs `wabt` & V8 + interpreter + AOT-C | **100% PASS** (`385/385` vs `wabt`, `385/385` vs V8, `94/94` interp, `27/27` AOT-C) |
| **Wasm-in-Wasm Self-Host** (`tests/wasm/test.mjs`) | `dist/clever_wasm.wasm` (`0` imports) validating itself & running guest Wasm | **PASS** |
| **ASan + UBSan Fuzzing** (`tests/fuzz/fuzz_wasm.c`) | 300,000 mutated, structured, and random `.wasm` inputs | **PASS** — `0` crashes, `0` sanitizer errors, `0` leaks |
| **Mutation Testing** (`tests/mutants.json`) | 30 planted validator & runtime security bypasses | **30 / 30 KILLED (100%)** |

---

## Differential Conformance Breakdown (Per Architecture)

Run identically on both Apple M5 Max (ARM64) and AMD EPYC Zen 5 (x86_64) (`--fuzz 1000 --seed 21`):

| Suite | Calls | Agreements | Disagreements |
|---|---:|---:|---:|
| Conformance | 64 | 64 | **0** |
| Adversarial (traps, call depth 256, value stack 4096, OOB, edge cases) | 6,453 | 6,453 | **0** |
| Opcode & operand matrix | 48,664 | 48,664 | **0** |
| Differential fuzzing (1,000 modules) | 4,000 | 4,000 | **0** |
| **Per-arch Total** | **59,181** | **59,181** | **0** |
| **Combined (ARM64 + x86_64)** | **118,362** | **118,362** | **0** |

---

## Wasm 3.0 `multi-memory` + `memory64`

Interpreter-backed support for any number of memories (up to `16` per instance, `256` per validated module) and 64-bit memories,
in the validator, loader and fuel-metered interpreter. Single-i32-memory modules keep the exact pre-3.0 bytecode and `vmBuf`
layout and are JIT-compiled natively as before; "extended" modules (more than one memory, or any `i64` memory) lower every memory
instruction to `OP_MEMX`, run in the verified interpreter, and are refused by both JITs (`ERR_UNSUPPORTED_RUNTIME`, so the host
falls back) and by AOT-C. See `src/wasm3_mem.clvr` (helpers and decoders) and `src/vm_mem.clvr` (layout and execution).

| Gate | Command | Result |
|---|---|---|
| **Zero-trap compilation** | `clever c src/api.clvr --require-noabort` and `src/jit_api.clvr` (CleverLang 0.3.1 `flow-switch` build; prints `clever 0.3.0`, sha256 in `META.txt`) | **PASS** — `0` sites / `0` Flow instructions on both TUs; linked C byte-identical to the `--require-noabort` output |
| **Zero `unsafe`, zero heap** | `tools/jit_gate.py safety` | **PASS** — `0` / `0` over every `src/*.clvr`, no trap/abort/exit/allocator call in generated C |
| **Formal proofs** | `clever prove src/wasm3_mem64_laws.clvr` (empty cache) + `clever laws --vacuity` + `clever test` | **19 / 19 PROVEN** (`proof by bv`, CaDiCaL + LRAT kernel check), `0` failed, `0` vacuous, `19/19` tested |
| **Official spec suite** | `python3 tests/conformance/run_wasm3_spec.py` (WebAssembly/spec `c92c47a`, `wast2json` 1.0.42) | **`multi-memory` 626 pass / 0 fail / 142 skipped**, **`memory64` 6,169 pass / 0 fail / 1,169 skipped** (+173 out-of-scope `table64`), `core` 17,966 pass (209 fail, identical at the parent commit); `0` interpreter/JIT disagreements |
| **Differential (ARM64)** | `python3 tests/conformance/run_jit_diff.py --fuzz 100 --seed 21` | **57,820 / 57,820** (`0` disagreements; `30` new Wasm 3.0 calls verify JIT refusal + bit-exact host fallback) |
| **Validation & execution vs wabt / V8** | `python3 tests/conformance/run_conformance.py` | **385/385** vs wabt 1.0.42, **385/385** vs Node 24 V8, **94/94** execution vs V8 (`+27` validation, `+30` execution cases for multi-memory / memory64) |
| **Mutation testing** | `tests/mutants.json` | `skip-multi-memory` (obsolete in Wasm 3.0) replaced by `skip-memarg-memidx-bound`, `skip-memarg-offset-range`, `skip-mem64-carry-check`; `skip-reserved-byte-memsize` (the byte is a memidx in 3.0) → `skip-memidx-bound-size-grow-fill`; `skip-alignment-check` retargeted: **5 / 5 KILLED** (`mutants.log`) |

**Spec-suite A/B against the parent commit (same harness, same spec checkout):** `multi-memory` 12 → 626 pass (614 → 0 in-scope failures),
`memory64` 4,721 → 6,169 pass (1,448 → 0), `core` unchanged (17,966 / 209). The `core` failures are pre-existing typed-function-reference
cases (`br_table`, `call_ref`, `return_call_ref`, `select`, `unreached-valid`).

**Skips are not passes.** The largest skip bucket is cross-module linking (`register` + imports of another
module's memories), which is part of the multi-memory proposal and is not scored here; the per-reason counts are in `spec_suite.md`.

**x86_64.** `src/jit_x86_64_api.clvr` does not compile at the parent commit with this compiler (pre-existing: `JitState` has no field
`fpCallerEnd`). The x86_64 refusal guard was therefore checked on a scratch copy with that one field added to `JitState`:
`clever check` ok (634 functions), `clever c --require-noabort` rc=0, `clever checks` 0 sites. It has not been run: only the ARM64
refusal and fallback are exercised (the 30 `wasm3_fallback` calls).

**Reproducing `run_conformance.py`.** `dist/clever_wasm.{c,h,wasm}` are release artifacts and are not regenerated here, so build the
CLI from the current sources: `clever c src/api.clvr --freestanding --require-noabort -o out/conf/cw.c && clever header src/api.clvr
-o out/conf/clever_wasm.h`, compile `tests/conformance/cw_cli.c` (include path rewritten to `out/conf/clever_wasm.h`) with
`out/conf/cw.c`, and pass `--cli` to the runner.

**What the runner does not score** (each bucketed with its reason in `out/spec/wasm3_spec.md`): text-format `assert_malformed`,
cross-module linking (`register` + imports from other modules, and assertions on an exporter a skipped importer could have written),
`assert_unlinkable`, `get` actions, table/global imports, and `table64` (the table half of the memory64 proposal, not implemented).
`spectest.memory` imports are bound to a fresh instance of its type (i32, 1..2 pages). `wast2json --enable-all` is deliberately not
used: it turns on wabt's non-standard compact-import encoding.

### `src/wasm3_mem64_laws.clvr` (19 laws, all `proof by bv`)

| § | Laws |
|---|---|
| memarg flags | `w3_memarg_flags_split_exact`, `w3_memarg_flags_malformed_exact`, `w3_memarg_legacy_compat`, `w3_memarg_idx_select`, `w3_memarg_offset_range_exact` |
| 64-bit effective address | `w3_mx_ea_exact_u128`, `w3_mx_ea_carry_rejected`, `w3_mx_ea_no_wrap`, `w3_mx_ea_i32_legacy_equiv`, `w3_mx_addr_type_exact` |
| multi-memory isolation | `w3_mx_slot_isolation`, `w3_mx_idx_bound_exact`, `w3_mx_meta_in_table`, `w3_mx_meta_disjoint` |
| grow / limits / types | `w3_mx_grow_exact`, `w3_mx_grow_fail_value`, `w3_mem_limits_flag_exact`, `w3_mem_limits_i32_legacy_equiv`, `w3_mem64_limit_exact` |

Every law is stated over the helper the validator / loader / interpreter actually calls (`mxEaOk`, `mxGrowOk`, `mxMetaWord`,
`decodeMemArg`'s `memarg*` predicates, `memLimitsOk`, ...) against an independent U128 / bit-position model.
