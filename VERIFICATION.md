# Verification & Safety

Every release build of `clever-wasm` must clear all six mechanical, formal, and differential gates with zero failures.

---

## Gate Summary

| Gate | Scope | Result |
|---|---|---|
| **Zero-Trap Compilation** (`--require-noabort`) | `src/jit_arm64.clvr` (120 fns), `src/jit_cfg.clvr` (2 fns), `src/jit_api.clvr` (5 fns) | **PASS** — `0` trap sites, `5/5` `@noabort(strict)` exports |
| **Zero `unsafe` & Zero Heap** (`tools/jit_gate.py`) | CleverLang sources + linked `cw_jit.c` / `cw_interp.c` | **PASS** — `unsafe=0`, `heap=0`, `__builtin_trap/abort/exit/malloc/calloc/realloc/free = 0` |
| **Formal Proofs (Empty Cache)** (`src/jit_laws.clvr` + `src/laws.clvr`) | Machine-checked bit-vector SAT/LRAT + Lean 4.34 standard-axiom proofs | **230 / 230 PROVEN** (`102/102` JIT + `128/128` VM; `0` failed, `0` vacuous) |
| **JIT Differential Conformance** (`tests/conformance/run_jit_diff.py --fuzz 1000`) | Bit-exact status, return values, linear memory, and globals vs verified interpreter | **59,181 / 59,181 PASS** (`0` disagreements) |
| **Freestanding C11 Audit** | `clang -std=c11 -ffreestanding -nostdlib -fno-builtin -O2 -Wall -Wextra -Werror -c dist/clever_wasm.c` | **PASS** — `0` warnings, `0` undefined symbols |
| **Validation & Execution Conformance** (`tests/conformance/run_conformance.py`) | 362 valid & adversarial `.wasm` modules vs `wabt` & Node V8 + interpreter + AOT-C | **100% PASS** (`359/359` vs `wabt`, `357/357` vs V8, `64/64` interp, `27/27` AOT-C) |
| **Wasm-in-Wasm Self-Host** (`tests/wasm/test.mjs`) | `dist/clever_wasm.wasm` (`0` imports) validating itself & running guest Wasm | **PASS** |
| **ASan + UBSan Fuzzing** (`tests/fuzz/fuzz_wasm.c`) | 300,000 mutated, structured, and random `.wasm` inputs | **PASS** — `0` crashes, `0` sanitizer errors, `0` leaks |
| **Mutation Testing** (`tests/mutants.json`) | 30 planted validator & runtime security bypasses | **30 / 30 KILLED (100%)** |

---

## Differential Conformance Breakdown

`python3 tests/conformance/run_jit_diff.py --fuzz 1000 --seed 21`:

| Suite | Calls | Agreements | Disagreements |
|---|---:|---:|---:|
| Conformance | 64 | 64 | **0** |
| Adversarial (traps, call depth 256, value stack 4096, OOB, edge cases) | 6,453 | 6,453 | **0** |
| Opcode & operand matrix | 48,664 | 48,664 | **0** |
| Differential fuzzing (1,000 modules) | 4,000 | 4,000 | **0** |
| **Total** | **59,181** | **59,181** | **0** |

---

## Reproduce All Gates

```sh
# Full 6-stage JIT safety, empty-cache proof, and differential conformance gate
tools/build_jit.sh --no-bench --fuzz 1000

# Freestanding C11 & Wasm-in-Wasm conformance suites
clang -std=c11 -ffreestanding -nostdlib -fno-builtin -O2 -Wall -Wextra -Werror -c dist/clever_wasm.c -o /tmp/cw.o
node tests/wasm/test.mjs
python3 tests/conformance/run_conformance.py
```
