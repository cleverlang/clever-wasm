# `clever-wasm` — Design & Verification Architecture

`clever-wasm` is a **sans-I/O, zero-heap, zero-trap, formally verified WebAssembly 2.0 binary parser, strict type/stack validator, deterministic fuel-metered bytecode interpreter, and AOT-to-C11 compiler** written in CleverLang.

A single CleverLang source tree (`src/`) compiles into two self-contained, zero-trust-boundary artifacts:
1. **`dist/clever_wasm.c` + `dist/clever_wasm.h`**: Freestanding C11 (`clang -ffreestanding -nostdlib -fno-builtin`), zero libc/heap calls, zero trap tokens (`__builtin_trap`, `abort`, etc.), and zero hardware trap instructions (`brk`/`udf`/`ud2`) in the compiled `.o`.
2. **`dist/clever_wasm.wasm`**: Zero-import, zero-reachable-`unreachable` WebAssembly module capable of validating (including self-validating its own binary!) and executing untrusted guest `.wasm` modules inside a host WebAssembly engine.

---

## 1. Module Architecture (`src/`)

| File | Responsibility | Key Properties |
|---|---|---|
| `src/types.clvr` | Wasm 2.0 constants, structured trap/error codes, section rank monotonicity, alignment `2^align <= width`, memory/table limits, overflow-free `U64` memory bounds, strict RFC 3629 UTF-8 validator | Pure word-level predicates verified by `proof by bv`; zero heap |
| `src/leb128.clvr` | Strict Wasm 2.0 LEB128 decoders (`u32`, `i32`, `s33`, `i64`, `u64`) + word-level encoders/decoders for roundtrip bijection proofs | Enforces max byte lengths (`5` / `10`) and canonical terminal-byte bit masks |
| `src/ops.clvr` | Total `i32` / `i64` arithmetic, bitwise, masked shifts, rotates, bit counts (`clz`/`ctz`/`popcnt`), comparisons, sign extensions, little-endian memory loads/stores | Zero host UB: signed division implemented over unsigned magnitudes; `INT_MIN / -1` returns `TRAP_INT_OVERFLOW`; `INT_MIN % -1` returns `0` |
| `src/validator.clvr` | Full Wasm 2.0 binary decoder & Appendix A control-flow / operand-stack type validator | Fixed ~14 KiB stack `ValState` (zero heap); handles polymorphic `Unknown` unreachable stack, multi-value blocks (`0x40`, valtype, `s33` typeidx), `br_table` target compatibility, duplicate export detection, `ref.func` declaration tracking, DataCount/Data consistency, bulk memory & table ops |
| `src/vm.clvr` | Two-stage compiled-bytecode deterministic fuel-metered interpreter | Mandatory `validateModule` gate before load; lowers Wasm into 2-word flat bytecode with pre-resolved `if`/`else`/`br`/`br_if`/`br_table` targets; canonicalized structural type IDs for `call_indirect`; caller-owned flat workspace (`vmBuf`) and linear memory (`mem`) |
| `src/wasm3_mem.clvr` | Wasm 3.0 `multi-memory` + `memory64` helpers & decoders: memarg flags (bit 6 = memidx), `u64` offsets, `i32`/`i64` limits (`2^16` / `2^48` pages), carry-checked 64-bit effective address, grow predicate, memory-table addressing | Shared by validator, loader, interpreter and AOT; every predicate proven in `src/wasm3_mem64_laws.clvr` |
| `src/vm_mem.clvr` | Extended-memory runtime: memory scan, partition of `mem` into disjoint per-memory slots (memory 0 at byte 0, its pages still in `HDR_MEM_PAGES`), active data segments, `OP_MEMX` loads/stores/size/grow/fill/copy/init | Used only by modules with more than one memory or an `i64` memory; both JITs and AOT-C refuse such modules, single-i32-memory modules keep the legacy bytecode |
| `src/aot_c.clvr` | Zero-heap Wasm-to-C11 AOT compiler | Validates input module first; lowers stack ops to register-promotable C locals (`uint64_t s0..s31`), structured C `goto` labels, overflow-free memory checks, and zero-UB div/rem/rotate helpers |
| `src/api.clvr` | Public C11 & Wasm FFI boundary (`11` exports) | 100% `@noabort(strict)` |
| `src/laws.clvr` | Formal specification & machine-checked proofs (`128` laws) | Verified by Clever's bit-vector LRAT kernel + Lean 4.34 kernel; `0` vacuous laws |

---

## 2. Safety & Totality Guarantees (`@noabort(strict)`)

Every exported function and every reachable internal helper is annotated `@noabort(strict)` and compiled with `clever c --freestanding --require-noabort`:

- **Zero runtime traps**: Every array/slice index, integer arithmetic operation, shift count, division, and loop termination measure (`decreases (...)`) is statically proven safe by Clever's compiler. No `__builtin_trap()`, `abort()`, or `ud2`/`brk` instruction survives in the generated C or `.o`.
- **Zero heap allocation**: All state lives either in bounded stack records (`ValState` ~14 KiB) or caller-supplied slices (`vmBuf: &mut Slice<U64>`, `mem: &mut Slice<U8>`, `outC: &mut Slice<U8>`). Untrusted guest modules cannot trigger OOM or heap corruption in the host.
- **Guaranteed termination on untrusted guest code**:
  - Parser/validator loops decrease strictly on input cursor (`bodyEnd - p`, `buf.len - pos`), verified statically via `decreases`.
  - VM execution loop carries `while (fuel > 0u64) decreases (fuel)`, decrementing `fuel` deterministically on every instruction and returning `TRAP_OUT_OF_FUEL (5)` when exhausted.
- **Overflow-free linear memory bounds**:
  - Guest `base: U32` and `offset: U32` are widened to `U64` before addition (`ea = base.toU64() +% offset.toU64() <= 2^33 - 2`), preventing classic 32-bit address wraparound attacks (`0xFFFFFFF0 + 16 -> 0`).
  - Access width `width` is checked via `width <= memBytes && ea <= memBytes -% width`, proven equivalent to exact mathematical `base + offset + width <= memBytes` over `U128` (`mem_bounds_exact_u128`).
  - `memory64`: `addr` and `offset` are full `U64`; `mxEaOk` first rejects any carry out of 64 bits (`addr <= 2^64 - 1 - offset`), then checks `width <= cur && addr + offset <= cur - width` — proven exact over `U128` (`w3_mx_ea_exact_u128`), carry-rejecting (`w3_mx_ea_carry_rejected`), and identical to the legacy check on `i32` memories (`w3_mx_ea_i32_legacy_equiv`). Per-memory slots never alias (`w3_mx_slot_isolation`).

---

## 3. Compiled-Bytecode VM Layout (`vmBuf`)

The interpreter operates entirely inside a caller-owned `U64` workspace (`vmBuf`, minimum `VM_MIN_WORDS` = `712,224` words; `2,097,152` words / 16 MiB is what the JIT hosts use). It is address space: in a buffer mapped lazily, a small module touches a handful of pages. The code, table, SIMD and GC areas follow the fixed part and grow with the module: `clever_wasm_load` returns `22` (`ERR_WORKSPACE_TOO_SMALL`) when they do not fit, and the caller retries with a larger buffer. The constants are in `src/vm_layout.clvr`:

```text
[     0 ..     32)  Header (magic, counts, mem pages/max, start func, fuel remaining)
[    32 ..     64)  Wasm 3.0 extension header (W3X_*)
[    64 ..   3104)  Globals (up to 3040 x 64-bit)
[  3104 ..  68640)  Function table 0 (up to 65536 funcref entries; VM_NULL_REF sentinel)
[ 68640 .. 134176)  Function descriptors (up to 32768: codeStart|codeEnd, canonType|nParams|nLocals|nRes)
[134176 .. 138272)  Canonical type IDs (up to 4096; structural equivalence for call_indirect)
[138272 .. 142880)  Native-callee bitmap (one bit per function), then runtime type descriptors (one word per type), ending at 142880
[142880 .. 159264)  Export table (up to 8192: nameOff|nameLen, kind|idx)
[159264 .. 417312)  Unified local + operand value stack (258048 words; zero-copy call frames)
[417312 .. 450080)  Call frame stack (up to 16382 nested calls)
[450080 .. 712224)  Pre-resolved br_table entries (targetPc | arity<<32 | targetHeight<<48)
[712224 ..    len)  Compiled flat bytecode (2 U64 words / instruction: packed meta + 64-bit imm)
```

On `call` / `call_indirect`, the callee's frame pointer is set directly to `sp - nParams`, so caller arguments on the operand stack become the callee's parameter locals in place with zero copying.

---

## 4. Structured Error & Trap Codes

| Code | Constant | Meaning |
|---:|---|---|
| `0` | `WASM_OK` | Success (valid module / clean execution) |
| `1` | `TRAP_UNREACHABLE` | Executed `unreachable` instruction |
| `2` | `TRAP_DIV_BY_ZERO` | Integer division or remainder by zero |
| `3` | `TRAP_INT_OVERFLOW` | Signed division overflow (`INT32_MIN / -1` or `INT64_MIN / -1`) |
| `4` | `TRAP_MEM_OOB` | Linear memory load/store/copy/fill or active data segment out of bounds |
| `5` | `TRAP_OUT_OF_FUEL` | Deterministic instruction fuel exhausted |
| `6` | `TRAP_CALL_STACK_OVERFLOW` | Exceeded 256 nested calls |
| `7` | `TRAP_VALUE_STACK_OVERFLOW` | Exceeded 4096 value stack slots |
| `8` | `TRAP_INDIRECT_CALL_OOB` | `call_indirect` table index out of bounds |
| `9` | `TRAP_INDIRECT_CALL_NULL` | `call_indirect` target slot uninitialized (`ref.null`) |
| `10` | `TRAP_INDIRECT_CALL_TYPE` | `call_indirect` runtime signature mismatch |
| `11` | `TRAP_TABLE_OOB` | Active element segment out of table bounds |
| `12` | `TRAP_UNCAUGHT_EXN` | Wasm 3.0 `throw` / `throw_ref` escaped the outermost frame |
| `13` | `TRAP_NULL_EXNREF` | `throw_ref` of a null `exnref` |
| `14` | `TRAP_UNALIGNED_ATOMIC` | `0xFE` atomic access at a non-naturally-aligned effective address |
| `15` | `TRAP_EXN_STORE_FULL` | More than 256 simultaneously live exceptions (fixed-capacity exception store) |
| `16` | `TRAP_WAIT_UNSHARED` | `memory.atomic.wait32/64` on a non-shared memory |
| `17` | `TRAP_WAIT_DEADLOCK` | Infinite `memory.atomic.wait` on an equal value (no other agent can notify) |
| `20..26` | `ERR_*` | Loader/API errors (export not found, arg count, workspace/buffer too small, unsupported runtime op) |
| `100..150` | `ERR_*` | Strict Wasm 3.0 binary/type/stack validation errors (`148` tag index, `149` bad tag, `150` bad catch clause) |

Wasm 3.0 exception handling and `threads` atomics are specified in [`WASM3_EH_THREADS.md`](WASM3_EH_THREADS.md).

---

## 5. Formal Verification & Testing Layers

1. **Formal Proofs (`src/laws.clvr`)**: Over 120 laws checked by Clever's bit-vector SAT/LRAT kernel (`proof by bv`) and Lean 4.34 (`proof by lean:`), covering LEB128 roundtrips & overlong rejection, `U128`-exact linear memory bounds, all `i32`/`i64` arithmetic/shift/rotate/div/rem invariants, stack/fuel bounds, bytecode packing, and validator soundness (valtypes, `2^align <= width`, section ordering, limits, UTF-8). Audited for zero vacuity via `clever laws --vacuity`. Wasm 3.0 exceptions and `threads` atomics add 36 `proof by bv` laws in `src/wasm3_eh_threads_laws.clvr` (atomic alignment, sub-word RMW wrapping, `cmpxchg` exactness, `wait` results, `exnref` encoding, `try_table` region nesting and handler stack bounds).
2. **Mechanical Artifact Gate (`clever-gate --check-obj`)**: Asserts 0 trap tokens, 0 heap tokens, 0 `.o` trap instructions (`brk`/`udf`/`ud2`), 0 Wasm imports, 0 reachable Wasm traps, and clean repository hygiene.
3. **Differential Conformance (`tests/conformance/run_conformance.py`)**: 360+ spec-derived and adversarial `.wasm` modules validated against both `wabt` (`wasm-validate`) and Node V8 (`WebAssembly.validate`), plus execution differential testing against Node V8, Rust `wasmi`, and our AOT-C backend.
4. **Wasm-in-Wasm Self-Hosting (`tests/wasm/test.mjs`)**: Runs `dist/clever_wasm.wasm` with `{}` (0 imports) inside Node.js, validating its own 209 KB binary and executing guest Wasm modules (including trap and fuel-exhaustion tests) inside Wasm.
5. **ASan/UBSan Fuzzing (`tests/fuzz/fuzz_wasm.c`)**: 300,000 mutated, structured, and random `.wasm` inputs exercised through validator, fuel-metered VM, and AOT-C emitter under AddressSanitizer + UndefinedBehaviorSanitizer.
6. **Mutation Testing (`tests/mutants.json`)**: 30 security-critical planted mutations verified 100% killed (`30/30`) via `clever-mutate`.

---

## 6. Component Model & WASI Preview 2

| Layer | File | Trust |
|---|---|---|
| Decoder / validator: component binary -> flat link records | `src/component_model.clvr` | `@noabort(strict)`, 0 heap, 0 `unsafe` |
| Canonical ABI: layout, flattening, lift, lower, handle tables | `src/component_model.clvr` | same; bounds, alignment, encoding and handle laws in `src/component_laws.clvr` |
| Linker and call dispatch | `jit/component_host.c` | host C |
| `wasi:*@0.2.x` interfaces | `jit/wasi_p2.c` | host C |

**Values.** A call between components lifts each value from the caller's memory into a host value stream and lowers it into the callee's memory, through the callee's own `cabi_realloc`. Pointers returned by `cabi_realloc` are checked for range and alignment before anything is stored.

**Linking.** The engine runs self-contained core modules, but components share memories, tables and globals between core instances. Instances that share state are merged into one core module; their segments and start functions become synthesized functions that run in instantiation order. The merged module goes through the strict validator again. Instances with separate memories stay separate modules, so isolation between components rests on the engine's memory bounds.

**Traps.** Canonical ABI violations, unknown or mistyped handles, dropping a lent resource, re-entering a component and leaving it during `cabi_realloc` or `post-return` all trap (exit status 134). Host stack use is bounded for destructors that nest through the host.

**Not supported**, reported as link errors: component values, WASI 0.3 async / streams / futures, `memory64` or shared memories in components. `wasi:sockets` can be linked, but creating a socket fails with `not-supported`. Core module *types* are decoded but not compared when a module is passed as an argument; its imports and exports are checked at instantiation. Component-level type checks happen when a component is instantiated, so a mismatch inside a nested component that is never instantiated goes unreported.

| Code | Meaning |
|---:|---|
| `200..223` | Component binary or validation errors |
| `230..244` | Canonical ABI traps |
