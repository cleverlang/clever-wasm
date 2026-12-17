# Unified Tier 2: final engineering report

Status: **draft, written while Batch B is still in progress.** This report covers the tree at
`8d63c14` (Phases 1–4 Batch A) plus three Phase-5 audit commits on `wt-c3-wasm-phase5`. The
Batch-B benchmark numbers belong in the [placeholder](#batch-b-benchmarks-placeholder) at the end.
Until they arrive, this report makes no claim about steady-state speed.

## Summary

- **One native compiler.** Both stack compilers ("Tier 1") are gone: the scalar, vector,
  explicit-SIMD and wide-arithmetic retry paths on ARM64 and x86-64. Every function that compiles
  natively goes through the SSA pipeline. The checked interpreter boundary remains for execution
  limits and unsupported features. Commit `1280db6`: 28 files, +250 / −22,215 lines.
- **Smaller.** Against the last tree that still had Tier 1 (`e3d586e`), the stripped `clever-wasm`
  runner is 29.1% smaller, the ARM64 JIT's `.text` 38.2% smaller and the x86-64 JIT's `.text`
  46.4% smaller. `JitState` went from 149 fields to 68 (69 after Batch A).
- **Correct.** 1349/1349 laws proven, spec suite 0 failures, 298/298 wasm.fyi checks, 0
  disagreements in every differential suite, and Linux and Omarchy pass end to end on ARM64.
- **The audit found two regressions and fixed both.**
  1. Batch A moved the ARM64 call-depth word into x29 and the stack limit into x25. The kwemu
     host-JIT bridge clobbered both registers when it called back into Wasm. Omarchy failed 0/9
     (`ret_from_fork ended (trap 6)`). After the fix it passes 9/9.
  2. One law was stale after Batch A widened the signature table, and the solver refuted it.
     The law is restated and every certificate is refreshed.

## 1. Tier-1 retirement (Phase 3, `1280db6`)

| | `63f973a` (merge base) | `e3d586e` (last with Tier 1) | `1280db6` (retired) | `8d63c14` (+ Batch A) |
|---|---:|---:|---:|---:|
| `out/clever-wasm`, stripped | 1,757,928 B | 1,989,224 B | 1,377,992 B (**−30.7%**) | 1,411,032 B (**−29.1%**) |
| `out/unkernel_host`, stripped | 2,489,944 B | 2,754,296 B | 2,076,968 B (−24.6%) | 2,110,008 B (−23.4%) |
| `out/jit_bench`, stripped | 1,952,712 B | 2,217,016 B | 1,539,720 B (−30.6%) | 1,572,744 B (−29.1%) |
| ARM64 JIT `cw_jit.o` `.text` | 1,429,104 B | 1,693,552 B | 1,015,740 B (−40.0%) | 1,046,176 B (−38.2%) |
| ARM64 JIT generated C | 716,105 lines | 860,499 | 561,381 | 578,793 |
| x86-64 JIT `.text` (clang `-O3 -march=znver4`) | 2,358,557 B | 2,962,797 B | 1,588,327 B (**−46.4%**) | 1,644,903 B (−44.5%) |
| x86-64 JIT generated C | 799,792 lines | 1,018,103 | 609,600 | 630,099 |
| `JitState` fields (`src/arm64_state.clvr`) | 141 | 149 | **68** | 69 (`stackCharge`) |
| Linux 7.3.8 native code (`unkernel.wasm`) | | 20.77 MiB | 20.77 MiB | 18.88 MiB (−9.1%) |

The percentages compare with `e3d586e`. Everything was built on the same M5 Max with CleverLang
0.3.2 (`cleverlang-032-switch`) and Apple clang, `-O3 -mcpu=native`. The x86-64 objects were
cross-compiled on that machine. `63f973a` is smaller than `e3d586e` because Phases 1–2 added code
(SSA arenas, regions, vectorizer) before Phase 3 removed the stack compilers. From the merge base
to `8d63c14`: 62 files, +10,216 / −23,936 lines.

`1280db6` records that the ten named gates passed on the starting tree, on both corpora and both
targets, before the removal. It also records that machine code and entry metadata compare byte
for byte on all 304 modules per architecture across the removal. The proof suite kept the pure
encodings and reference schedules that the laws still reference.

## 2. The SSA pipeline, Phases 1–4

The passes, grouped by subject, with the commits that introduced them (`63f973a..8d63c14`):

**Capacity and partitioning (Phase 1)**
- *Widened SSA arenas* (`0ee2005`): IR instructions 24,576 → 65,534, blocks 4,095 → 8,191,
  admitted bytecode 32,768 → 98,304, edges 8,192 → 32,768 and GVN table 16,384 → 65,536. Value
  IDs are separate from allocation positions (U16 operands, 32-bit positions). The brief quotes
  the arena as "120 KiB"; this report does not re-measure that figure.
- *One stack and control-flow analysis before lowering* (`b60c553`).
- *Bounded multi-region SSA* (`d124746`, `5fa46e9`): oversized functions are partitioned into
  bounded SSA graphs that share one native activation. Late code-generation failures are retried
  per region. This is how the Linux kernel's largest functions compile natively (the brief cites
  a 104K-instruction mega-function, not re-measured here). Measured: 15,849/15,849 kernel
  functions are native.
- *Bounded backward liveness to recover physical homes in large graphs* (`577e49d`).

**Allocation, layout and calls (Phases 1–2)**
- Spill homes on disjoint paths, call-spanning homes ranked by reuse, loop spills priced by use
  depth, invariant operands rebuilt on demand, the x86 spill-cost bailout retired
  (`9904e20`, `5e242a3`, `904cce4`, `0718e46`).
- *Cold-call splitting*: loop exits and trap paths leave the hot layout, external homes are
  reserved in short cold blocks, and only the registers needed after each cold call are saved
  (`fbeee08`). A shared checked entry serves direct leaves (`bc10890`, `c0f103d`).
- ARM64 entry alignment and loop placement (`c4426b3`, `4684837`). Bounded straight-line
  inlining (`02bd257`, `02cb639`).
- Typed jump slots for dense immutable `call_indirect` on x86-64 (`f447334`). 64-slot calls and
  typed host imports on both targets (`5670a12`).

**Vectorization (Phase 2)**
- *Loop vectorizer* in shared IR, lowered to NEON, AVX2 or masked AVX-512: guarded SIMD prefixes
  and ordered reductions (`90b582d`), counted-loop internal exits (`32b21a6`), strided inputs and
  ordered partial sums (`75cdf91`), short counted prefixes (`9ca5f54`, `dcea37b`), rotated memory
  loops and runtime-stride unrolling (`e364bf6`), directional byte-copy loops (`e25664c`, `bab52ab`,
  `37d9294`, proofs in `67df8f7`).
- *SLP*: closed SSA store groups packed into native vectors with precise scalar exits
  (`60ef076`, `src/ir_slp.clvr`).
- *SIMD128 and relaxed SIMD in SSA*, with vector phis and full-width spill copies (`5cfe8c1`,
  `324fc7d`, `cd9d010`).
- *Wide arithmetic in SSA*: carry chains and full products paired on ARM64 and x86-64 (`109356a`,
  `372699f`, `6c5faa5`, `90a5458`).
- AVX-512DQ range selection for rounded FP at observable uses (`f0c4eb0`). Compact VEX encodings
  (`e8af04b`).

**Native register ABI (Phase 4 Batch A, `8d63c14`)**
- *Register-packed stack budget*: x29 (ARM64) / RBP (x86-64) holds the logical call depth in the
  low 12 bits and the value-stack base above it. x25 / R13 holds `SP − 12288` at entry. Ordinary
  entries pass with one `cmp sp, x25`. Every native frame is charged at least 16 bytes per call
  and 1 byte per outstanding value, so SP alone never selects a trap. Deep frames take a cold
  exact check (`src/jit_stack.clvr`).
- *Shadow-stack SROA* (`src/ir_shadow.clvr`): shadow-frame fields derived from `global.get 0`
  are forwarded through SSA joins. An i32 addition is never folded into the non-wrapping memarg.
- *Guarded invariant load hoisting / loop versioning* (`src/ir_guarded.clvr`): disjoint heap
  loops are versioned before SSA construction.
- 19 new laws (`src/ir_abi_memory_laws.clvr`).

## 3. Phase-5 audit: what was wrong, and the fixes

### 3.1 kwemu bridge vs the register budget (commit `2b76242`)

`tests/conformance/test_omarchy.py` failed **0/9** at `8d63c14`. Every boot ended in
`clever-unkernel: ret_from_fork ended (trap 6 on CPU n)`, where trap 6 is
`TRAP_CALL_STACK_OVERFLOW`. Bisection:

| Build | Omarchy headless boot |
|---|---|
| `1280db6` | boots |
| `8d63c14` | trap 6, 3 of 3 runs |
| `8d63c14` with `--no-kwemu-jit` | boots |
| `8d63c14` + fix | boots, 3 of 3. `CW_KWEMU_OPT=off` (tier 1 only) also boots |

Cause: `jit/unkernel_kwemu_jit.c` compiles kwemu's regions to host code that calls Wasm functions
through `call_indirect` (`blr x16`). Before Batch A those registers meant nothing to Wasm code.
After it, both tiers broke the contract:

- **Tier 1** kept its stub's return address in x29 across `blr x16`. The callee read a code
  address as its depth word, and its low 12 bits were usually above 1024. Tier 1 also assigned
  locals to x19..x26, so x25 (the SP limit) could hold a local during the call.
- **Tier 2** (`jit/unkernel_kwemu_opt.c`) keeps the host address of `struct x` in x29 for the
  whole region, and x25 was in its allocation pool.

The fix:

- **Tier 1**: functions that call skip x25 (homes are x19..x24 and x26, then x9..x15). The stub's
  return address moves below the frame, and x29 is loaded from frame slot 0, the depth word the
  function was entered with, before every call.
- **Tier 2**: x25 leaves the pool, and `write_call` parks `struct x` in a new frame slot while
  x29 carries the entry depth word.

The kwemu region itself is not counted as a logical frame. That matches the behaviour before
Batch A, when the depth lived in the context and kwemu never touched it.

Also checked and found unaffected: the native atomics stubs (`jit/unkernel_smp.c`, which use only
x0–x2, x16 and x17) and direct ARM64 SFI mode (`jit/unkernel_arm64_sfi.c`, which saves
x19–x30 and never calls Wasm). On Linux/x86-64 the kwemu bridge is off (caps=0).

### 3.2 Stale law (commit `4644f67`)

`af_summary_above_patch_area` (`src/fortress_1000_laws.clvr`) still bounded the per-function
summaries by `JW_WORDS + 1536`. Batch A widened the signature table to five 512-word columns and
moved `JW_SUMMARY` to `JW_TYPES_END = JW_WORDS + 2560`, so the solver refuted the old bound. The
law now uses `JW_TYPES_END`, which also tightens its lower bound from `JW_WORDS` to the end of
the type table. The committed certificates are refreshed from this run. Several still described
pre-retirement sources, and `webgpu_laws` had 22 laws on record against 39 in the source. A
certificate is added for `aot_c_laws`, which had none.

### 3.3 Other updates

- `dist/clever_wasm.c` regenerated (`de9bf4c`); details in the receipts below.
- `docs/WASM_FYI_25_OF_25.md`: the "Runs as" column now records the darwin/arm64 measurement at
  `8d63c14`. `simd` and `relaxed-simd` are native (7/7 each). `wasi-p2` is native (4/4).
  `bulk-memory` 5 → 9 of 10, `reference-types` 2 → 4 of 9, `typed-function-references`
  2 → 3 of 8. Interpreter-only features drop from 10 to 8.

### 3.4 Left for follow-up

- On both architectures, `jit/unkernel_host.c` still saves `CTX_DEPTH` / `CTX_VFP` per fiber.
  The comment "x86-64 code counts call depth in the context" predates Batch A. Both are harmless,
  because every fiber enters through a trampoline that zeroes the budget register, but they are
  now dead code. They should be removed together with an x86-64 run of the unkernel suites.
- README.md and VERIFICATION.md still quote 300 laws. The suite has 1349 in 22 files.
- No x86-64 hardware was available for this audit. On x86-64 only the generated C is checked:
  0 check sites with `--require-noabort`, and a clean cross-compile.

## 4. Verification receipts

M5 Max (darwin/arm64), CleverLang 0.3.2. The machine was shared with other jobs (load average
11–18) except where a quieter figure is noted.

| Gate | Command | Result |
|---|---|---|
| Formal proofs | `tools/verify_all_proofs.sh` | **1349/1349** laws in 22 files (bv 1332, other/Lean 17), **0** failed, **0** vacuous, **0** guard-never-true. The first pass found the stale law of §3.2 (1348/1349). `src/fortress_1000_laws.clvr` was then re-run through the script: 379/379. |
| No-abort / unsafe / heap | `clever checks` on `api.clvr`, `jit_api.clvr`, `jit_x86_64_api.clvr` | **0** sites each. **0** `unsafe` outside comments in `src/*.clvr`. **0** malloc/calloc/realloc/free/abort/fma calls in any generated TU. |
| Freestanding C | `clever c --freestanding --require-noabort src/api.clvr` → `dist/clever_wasm.c` | Deterministic. `-std=c11 -O2 -Wall -Wextra -Werror` clean hosted and with `-ffreestanding -nostdlib -fno-builtin`. **0** undefined symbols, **0** `brk`/`udf`/`hlt`. `__TEXT` 475,520 B. `clever_wasm.h` unchanged. |
| Wasm 3.0 spec | `tests/conformance/run_wasm3_spec.py` (spec `c92c47a`, wasm-tools 1.264.0) | **63,583** official assertions pass, **0** fail, 0 unconverted, **0** interpreter≠JIT. Counting the typed-funcrefs subset and the local suite: 65,006 pass / 2,028 skip across 12 suites. simd: 24,335/24,335 calls native. |
| wasm.fyi | `tools/verify_wasm_fyi_25.py` | **25/25** features, **298/298** checks, under `--jit` and `--interp` |
| SIMD128 + relaxed SIMD | `tests/conformance/test_jit_simd128_diff.py` | 44,234 calls / 742,170 cases, **0** disagreements, 44,234 native |
| Wide arithmetic | `tests/conformance/test_jit_wide_arith.py` | 103,680 calls, **0** disagreements |
| Wasm 3.0 features | `tests/conformance/test_wasm3.py` | 27,370 calls: interpreter = JIT = AOT-C = oracle |
| AOT-C | `tests/conformance/test_aot_c.py` | **ALL PASSED**: text 1061, traps 4917, guard 67, threads 9, imports 9, ubsan 2011, wasm3 4×27,370 |
| ARM64 JIT differential | `tests/conformance/run_jit_diff.py --fuzz 5000 --seed 17` | 99,845 calls, **0** disagreements |
| wasm-smith | `tools/wasm_smith_fuzz.py --arch arm64 --count 5000` | 5,000 modules, **0** findings. 55,854 calls also compared with V8. |
| kwemu tiers | `tests/fuzz/kwemu_diff.mjs` (8 seeds, SMP kernel) | 388,800 cases, **0** wrong in tier 1 or tier 2 |
| unkernel | `tests/conformance/test_unkernel.py --require` | **19/19** |
| unkernel network | `tests/conformance/test_unkernel_net.py` | **17/17** |
| CleverBox Linux | `desktop/test_linux.py` | **17/17** |
| Omarchy | `tests/conformance/test_omarchy.py --require` | **9/9** after §3.1 (0/9 before). Desktop in 25.2 s, pointer 55 fps, snapshot restore 0.75 ms. |

### Linux 7.3.8 cold and warm start (`out/unkernel_host unkernel.wasm --cmd true`)

| | `e3d586e` | `1280db6` | `8d63c14` + fix |
|---|---:|---:|---:|
| Native functions | 15,849/15,849 | 15,849/15,849 | **15,849/15,849 (100.00%)** |
| ARM64 JIT, cold (3 runs, load ≈3.5) | 2077–2085 ms | 2039–2047 ms | **2060–2063 ms** |
| Engine ready, cold (3 runs, load ≈3.5) | 2497–2622 ms | 2456–2467 ms | **2463–2576 ms** |
| Engine ready, cold (5 runs, load ≈13) | | | 3041–3369 ms (median 3219) |
| Warm code-cache map | | | **0.33–0.45 ms** (load ≈3.5). 0.73–0.80 ms at load ≈13. |
| Warm engine ready | | | 0.42–1.43 ms |
| Warm boot to prompt | | | 29.8–30.9 ms |
| Peak RSS, cold / warm | | | 177.0 / 41.8 MiB |

The cold start is under the 3.5 s target on every standalone run. Under the test suite's own
parallel load (load ≈18), `test_unkernel` recorded `cold_engine_ready_ms` of 4373.65 on the first
run and 3515.63 on the second. The suite does not gate on this number.

## Batch-B benchmarks (placeholder)

**TO BE FILLED when `c2-wasm-finish-b` lands.** Nothing below is measured.

| Suite | Machine | Protocol | cleverWASM | V8 TurboFan | Wasmtime | Δ vs `79e6525` |
|---|---|---|---:|---:|---:|---:|
| wasm.fyi public | Apple M5 Max | 5×10, isolated adapters | _TBD_ | _TBD_ | _TBD_ | _TBD_ |
| wasm.fyi public | AMD EPYC Zen 5 | 5×10, CPU 0 | _TBD_ | _TBD_ | _TBD_ | _TBD_ |
| wasm.fyi balanced (`ocorp`) | AMD EPYC Zen 5 | 5×10, CPU 0 | _TBD_ | _TBD_ | _TBD_ | _TBD_ |

Batch B must also re-run, on its final commit: `tools/verify_all_proofs.sh`, `run_wasm3_spec.py`,
`verify_wasm_fyi_25.py`, `test_omarchy.py` (which needs `tools/build_cleverbox.sh lib` to be
rebuilt first, since the desktop cases use `out/cleverbox/cleverbox-linux`), and the x86-64 suites
on Zen 5.
