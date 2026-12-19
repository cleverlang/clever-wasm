# Native multi-memory, memory64, 1-byte pages and threads atomics (ARM64 + x86_64)

Wasm 3.0 JIT track W3-3. Until this change both JITs refused every module in the extended memory
layout (several memories, an i64 memory, or 1-byte pages) and every `0xFE` atomic, so all of them ran
in the verified interpreter. Now both back ends compile them to native code with the interpreter's
exact checks, proved equal in `src/jit_w3_mem_laws.clvr`. Standard single-i32-memory modules compile
to byte-identical machine code.

| | before | after |
| --- | --- | --- |
| spec `multi-memory`: modules JIT-compiled / calls native | 16 / 64, 9 / 654 | **64 / 64, 654 / 654** |
| spec `memory64`: modules JIT-compiled / calls native | 85 / 260, 5492 / 7990 | **211 / 260, 7019 / 7990** (the other 49 modules use 64-bit *tables*) |
| wasm.fyi features `multi-memory`, `memory64`, `custom-page-sizes`, `threads` | interpreter | **native** (6/6, 5/5, 5/5, 5/5 probe functions) |
| `0xFE` atomics (every load, store, RMW, cmpxchg, wait, notify, fence) | interpreter | **native**, LSE or LL/SC on ARM64 |
| 152 wasm.fyi workloads + 424 libsodium modules | | **byte-identical code** on both architectures |

## How it works

**Memory model.** A module in the extended layout (`MEM_EXT_LAYOUT`, src/vm_mem.clvr) splits the host's
`mem` into one slot per memory. Memory *k* starts at byte `MX_BASE(k)`, has `MX_PAGES(k)` pages of
2^lg bytes (lg = 16, or 0 for 1-byte pages) and never grows past `MX_CAP(k)`. The loader guarantees
Σ cap << lg ≤ mem.len. Single i32 memories with 1-byte pages now use this layout too, so they are
native as well. The image is shared by every instance of a module, so native code loads pages, cap
and base from the instance's own vmBuf words. Address type, page size, shared flag and memory index
are fixed per module and baked into the code.

**Checks.** For every access, both emitters compute what `mxEaOk` computes:

```
ea  = addr + offset          ADDS / ADD            carry traps (i64 memories; an i32 sum cannot carry)
cur = min(pages, cap) << lg  CMP+CSEL / CMP+CMOVA, LSL / SHL (skipped for 1-byte pages)
width <= cur                 SUBS t, cur, #width   borrow traps
ea <= cur - width            CMP ea, t             higher traps
phys = base(k) + ea          (memory 0 has base 0)
```

Atomics check alignment of the wrapped sum first (`TST ea, #(2^lg - 1)`, trap 14
`TRAP_UNALIGNED_ATOMIC`). They keep the carry (`CSET` / `SBB`) until after that check, then check
bounds (trap 4), in the interpreter's `vmAtomic` order. A memory64 cmpxchg or wait whose offset does
not fit the 32-bit immediate is split into `IR_MX_EA` (add, alignment, carry) plus the access at offset 0.
`w3m_atomic_split_exact` proves the split traps exactly as the single access would.

**Instructions.**

| | ARM64 | x86_64 |
| --- | --- | --- |
| atomic load | `LDARB` / `LDARH` / `LDAR` W / X | `MOVZX` / `MOV` (x86-TSO) |
| atomic store | `STLRB` / `STLRH` / `STLR` | `XCHG` at the width (sequentially consistent) |
| add, sub, xchg | LSE `LDADDAL` (sub: `NEG` first), `SWPAL`; else `LDAXR` / op / `STLXR` / `CBNZ` loop | `LOCK XADD` (sub: `NEG` first), `XCHG` |
| and, or, xor | LSE `LDCLRAL` (of `~v`), `LDSETAL`, `LDEORAL`; else the LL/SC loop | `LOCK CMPXCHG` loop (old value returned) |
| cmpxchg | LSE `CASAL[B/H]`; else `LDAXR` / `CMP …, UXTB/UXTH` / `STLXR`, `CLREX` on mismatch | `LOCK CMPXCHG` at the width |
| fence | `DMB ISH` | `MFENCE` |
| wait / notify | inline: bounds, alignment, then `LDAR` + compare | the same with `MOV` |

- LSE is detected once per process (`hw.optional.arm.FEAT_LSE` / `HWCAP_ATOMICS`) and passed in
  `JW_ARM_LSE`. `CW_JIT_NO_LSE=1` forces the ARMv8.0 loops. The LL/SC loops need up to three temporaries
  beyond x15 / x17. When x9..x14 hold live values, they are saved to `CwJitCtx.reserved[4..6]` around
  the loop.
- The unkernel's on-disk image cache now tells `+lse` from non-LSE images, as it already did for `+sha3`.

**wait / notify.** The threads proposal's agent model has a single agent per instance in this runtime:
nothing can start a second thread on a module's memory. A host call would only reach the interpreter's
verified single-agent semantics (`atomicWaitResult`), so the native code computes them inline: notify
wakes 0, wait returns 1 "not-equal", 2 "timed-out" for a finite timeout, and traps 17
`TRAP_WAIT_DEADLOCK` for an infinite wait on an equal value. A wait on unshared memory traps 16.
The futex table in `jit/unkernel_smp.c` serves only the multi-threaded unkernel, which rewrites its
atomics into host calls before any JIT sees them.

**Bulk memory and grow.** `memory.copy` (between any two memories, with the narrower index type for n),
`memory.fill` and `memory.init` range-check each side with `ADDS` / `CMP` (`checkRangeBounds`, carry
included). They then run their native copy and fill loops (the NEON / AVX bulk bodies, a byte loop for
`init`). `memory.grow` calls the host helper `h_growx(delta, ctx, k)` (`CwJitCtx.reserved[3]`). It runs only the
verified page bookkeeping (`vmMemXGrow`: max, slot capacity, zeroing new bytes), because every
extended-layout memory is mapped read-write up front. `memory.size` is a load.

**Hosts.** For an extended-layout module, `cw_jit_load` (ARM64) and `restore_guard` (x86_64) keep all
of `mem` read-write; the guard region past `mem` stays. The sparse zero-backed loaders fall back to the
plain load for such modules. `cw_jit_reset` zeroes each memory's live range instead of the whole
reservation (4 GiB in the CLI). The guard-page fast path of single-i32-memory modules is unchanged.

**IR.** Opcodes 100..110 of the track's reserved range 100..119 (`src/ir_types.clvr`): `IR_MX_LOAD`,
`IR_MX_STORE`, `IR_MX_SIZE`, `IR_AT_LOAD`, `IR_AT_STORE`, `IR_AT_RMW`, `IR_AT_CMPXCHG`, `IR_AT_WAIT`,
`IR_AT_NOTIFY`, `IR_AT_FENCE`, `IR_MX_EA`. The extended-layout grow / copy / fill / init reuse
`IR_MEM_GROW` / `IR_MEM_COPY` / `IR_MEM_FILL` / `IR_MEM_INIT`, marked by bit 31 (`W3M_EXT`) of the
immediate. Code: `src/jit_w3_mem.clvr` (analysis, lowering, type inference, ARM64), and
`src/jit_w3_mem_x86_64.clvr`. The edits to the shared JIT files are hooks only.

**Not covered.**

- v128 loads and stores in an extended-layout module keep their function in the interpreter
  (`w3mSimdOk`).
- Modules with 64-bit tables, GC, exceptions or stack switching stay interpreter-only
  (`FEAT_INTERP_ONLY`).
- The AOT-C backend still refuses multi-memory / memory64 modules.

## Proofs

`src/jit_w3_mem_laws.clvr`: **33/33 proven** (bv, CaDiCaL + LRAT re-checked by the Clever kernel), 0
failed, 0 vacuous. The certificate is `src/jit_w3_mem_laws.proofs.json`. The native check sequences are stated as
arithmetic (`w3mNative*`) and proved equal to the shipped interpreter checks and to U128 arithmetic:

- effective address and bounds: `w3m_access_i64_exact`, `w3m_access_i32_exact`, `w3m_access_exact_u128`,
  `w3m_access_carry_traps`, `w3m_access_no_wrap` (= `mxEaOk`, = `addr + off + width <= cur` over U128)
- size and slot safety: `w3m_cur_exact` (= `mxCurOf`, now shared by `mxCurBytes`), `w3m_cur_page_sizes`,
  `w3m_cur_within_slot`, `w3m_access_end_exact`, `w3m_slot_end_in_mem`, `w3m_legacy_atomic_limit`
- atomics: `w3m_align_mask_exact` (= `atomicAligned`), `w3m_atomic_trap_order_i64` / `_i32` (alignment,
  then bounds, as `vmAtomic`), `w3m_atomic_split_exact`
- sub-word RMW and cmpxchg: `w3m_rmw_w32_exact` (W-register RMW on the zero-extended value, low bytes
  stored = `atomicRmwNew` at every width), `w3m_rmw_sub_neg`, `w3m_rmw_and_clr`, `w3m_cmpxchg_exact`
  (`CMP …, UXTB/UXTH` = `atomicCmpxchgNew`), `w3m_wait_exact` (= `atomicWaitResult`)
- bulk ranges: `w3m_range_exact` (= `checkRangeBounds`), `w3m_range_exact_u128`
- encodings: `w3m_enc_arm_acquire_release`, `w3m_enc_arm_lse`, `w3m_enc_arm_checks` (constants checked
  against `clang -march=armv8.1-a` + `objdump`), `w3m_enc_arm_fields`, `w3m_enc_arm_lse_groups`,
  `w3m_enc_x86`, `w3m_x86_atomic_load_width`
- IR: `w3m_desc_roundtrip`, `w3m_init_pack_roundtrip`, `w3m_ir_range`, `w3m_ir_ops_reserved`

`tools/prove_jit_laws.sh` now includes the file. Every other law file still proves (counts below).

## Receipts

The `CLEVER_BIN` is `cleverlang-032-switch`, with `CLEVER_TV=strict`. ARM64 is Apple M5 Max (FEAT_LSE). x86_64
is AMD EPYC 9B45 Zen 5 (`clevergcp`, scratch in `/dev/shm`).

**Safety.** `clever c src/jit_api.clvr`, `src/jit_x86_64_api.clvr` and `src/api.clvr` all build with
`--require-noabort`. `tools/jit_gate.py safety` reports ok: 0 trap sites, 0 `unsafe`, 0 heap, 0 FMA. The
new files are attributed to the ARM64 JIT (`jit_w3_mem.clvr`, 31 functions) and the x86_64 JIT
(`jit_w3_mem_x86_64.clvr`, 13; `jit_w3_mem.clvr`, 12).

**Spec suites** (`run_wasm3_spec.py --suites multi-memory,memory64`, gate PASS on both hosts):

| suite | .wast | pass | fail | skip | interp≠JIT | calls (native) | modules (JIT) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `multi-memory` (ARM64, x86_64) | 41 | 691 | 0 | 159 | 0 | 654 (654) | 64 (64) |
| `memory64` (ARM64, x86_64) | 26 | 8506 | 0 | 119 | 0 | 7990 (7019) | 260 (211) |

The 49 memory64 modules that are not compiled all declare 64-bit tables: `table64`, `table_copy64`,
`table_init64`, `table_grow64`, `table_*64`, `call_indirect64`, `table_copy_mixed`, and 4 `memory64-imports`
modules that export an i64 table. Skips are cross-module linking and text-format cases. All of these were skipped before this change too.

**Native differential suite** `tests/conformance/test_w3_mem_jit.py` (new). Each call runs on fresh
interpreter and JIT instances with `--require-native`. It compares status, results, every memory's bytes and
descriptor words, and globals. The status must also match an independent Python model (0, 4, 14, 16, 17).

| | memories | pages | atomics | total |
| --- | ---: | ---: | ---: | ---: |
| ARM64, LSE | 2997 / 2997 | 24 / 24 | 3945 / 3945 | |
| ARM64, `CW_JIT_NO_LSE=1` (LDAXR/STLXR) | 2997 / 2997 | 24 / 24 | 3945 / 3945 | **13932 / 13932** |
| x86_64 | 2997 / 2997 | 24 / 24 | 3945 / 3945 | **6966 / 6966** |

`jit_test` now compares all of `mem` and every memory descriptor for extended-layout modules (before
this change, only memory 0's pages). As a mutation check, dropping the slot base of memory 1 on ARM64
gives 458 failures.

**Other suites.**

- `test_wasm3_eh_threads.py`: 16046 / 16046 checks, including V8 cross-checks and JIT 986 / 986 with 930
  native roots. Under `CW_JIT_NO_LSE=1` without V8: 8546 / 8546.
- `test_wasm3.py` (wide arithmetic, custom pages, hints, SIMD, relaxed SIMD; interpreter = JIT = AOT-C =
  oracle): 27370 / 27370 on ARM64 and on x86_64. Every 1-byte-page module is now native. The only
  exception is the one whose data segment traps at instantiation, so it never runs.
- `run_jit_diff.py` x86_64 `--fuzz 200 --seed 33`: 120846 / 120846. Its multi-memory / memory64
  conformance cases are now `wasm3_native` (30 / 30 compiled and native), not `wasm3_fallback` refusals.
- `tools/verify_wasm_fyi_25.py --bin out/clever-wasm`: 25/25 features and 298/298 checks on darwin/arm64 and
  linux/amd64 (docs/WASM_FYI_25_OF_25.md updated). While writing this, it caught a real regression:
  extended-layout memory 0 with 1-byte pages showed the WASI host 20 pages instead of 20 bytes. Fixed
  by recording `W3X_SMALL_PAGES` in the extended layout as well.

**Zero steady-state regression on standard modules.** Every one of the 152 wasm.fyi workloads and 424
libsodium modules (`wasm-lime1`, all builds) was compiled by HEAD (`147067f`) and by this tree. Each
image's code and metadata are **byte-identical** on ARM64 and on x86_64. Nothing on the call hot path
changed. The x86 fast-call guard check is untouched, and the ARM64 feature probe now runs once per
process instead of once per compile. Timed on the Zen 5 host, pinned to CPU 3 at load average below 1. The
script runs each workload's `main` / `run` 15 times, 4 alternating base/new rounds, and takes the median of each.
Over 147 of the 150 workloads (the 152 also include 2 host-call benchmarks; 3 workloads have no `main` / `run` or finish in under 2 µs) the geomean new/base is **0.9987** (min 0.843, max 1.063).
The two extremes, re-run 6× alternating with 25 iterations each, have medians of 168.8 vs 168.2 µs
(kissfft-real-stft) and 98.6 vs 99.8 µs (moonbit-markdown-lexer). That is noise on identical code.

**Gate.** `tools/build_jit.sh --no-bench --fuzz 200 --stress 100` → **`build_jit: ok`, exit 0** (1037 s, darwin/arm64).
`--require-noabort` builds ok; safety ok; `prove_jit_laws` ok, including `jit_w3_mem_laws` 33/33. The
differential run (seed 21) gives 120846 / 120846, with `wasm3_native` 30 / 30 native, and
`run_jit_stress` gives 100 modules, 13152 calls and 0 findings.

**Proofs, every law file.** `tools/verify_all_proofs.sh`: **1697/1697 laws proven in 32 files** (bv 1668, other 29), 0 failed, 0
vacuous, 0 guard-never-true, rc=0. Each certificate was checked against HEAD's tree and this one. Through the
shared definitions it edits (`irHasA` / `irHasB` / `irHasC` in `src/ir_types.clvr` among them), this change alters the law keys of `src/ir_laws` (100 laws) and
`src/fortress_1000_laws` (379). Both certificates are regenerated and committed with
`src/jit_w3_mem_laws.proofs.json`. The keys of `jit_laws`, `jit_x86_64_laws`, `formal_fortress_laws`
and `webgpu_laws` are identical with and without this change. Their committed certificates were
already out of date at `147067f`, so they are left for their owners.
