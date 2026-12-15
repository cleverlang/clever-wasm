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
| **Validation & Execution Conformance** | 362 valid & adversarial `.wasm` modules vs `wabt` & V8 + interpreter + AOT-C | **100% PASS** (`359/359` vs `wabt`, `357/357` vs V8, `64/64` interp, `27/27` AOT-C) |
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
