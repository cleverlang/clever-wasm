# Wasm 3.0 Exception Handling + `threads` Atomics

`clever-wasm`'s validator, loader and verified interpreter implement the Wasm 3.0 exception-handling
instructions (`try_table`, `throw`, `throw_ref`, `exnref`, tags) and the `threads` proposal's `0xFE`
atomic instructions with single-agent semantics. Zero `unsafe`, zero heap allocation, `0` trap
sites (`--require-noabort`). The legacy `try`/`catch`/`rethrow`/`delegate` encoding is not accepted.

## What is accepted

| Feature | Encoding | Validation |
|---|---|---|
| `exnref` | value type `0x69` (`ref null exn`) | params, results, locals (default null), globals, block types, `ref.null exn`, `ref.is_null`, typed `select` |
| Tag section | id `13`, between Memory and Global | attribute must be `0x00`; the function type must have no results |
| Tag import / export | kind `0x04` | export index < number of tags |
| `throw x` | `0x08 tagidx` | pops the tag's params; stack-polymorphic afterwards |
| `throw_ref` | `0x0A` | pops `exnref`; stack-polymorphic |
| `try_table bt catch* … end` | `0x1F`, clauses `0x00 x l` (catch), `0x01 x l` (catch_ref), `0x02 l` (catch_all), `0x03 l` (catch_all_ref) | labels are resolved **outside** the try_table; the label must take exactly the tag params (+ `exnref` for the `_ref` kinds) |
| Shared memory | limits flag `0x03` (shared + max) | `0x02` (shared without max) and shared tables are rejected |
| `0xFE` atomics | `notify 0x00`, `wait32 0x01`, `wait64 0x02`, `fence 0x03 0x00`, loads `0x10–0x16`, stores `0x17–0x1D`, `rmw.{add,sub,and,or,xor,xchg}` `0x1E–0x47`, `rmw.cmpxchg` `0x48–0x4E` | memarg alignment must **equal** the natural alignment; a memory must exist |

## Execution

**Exceptions** (`src/vm_exec.clvr`, `src/wasm3_ops.clvr`)

* Each `try_table` compiles to a *static region* `[start, end)` of bytecode pcs plus its catch clauses,
  stored like `br_table` entries (target pc | arity | height) and resolved by the same fixup
  machinery as `br`. A `br`, `br_table`, `return` or `return_call` that leaves a try_table therefore
  needs no handler bookkeeping; a frame replaced by a tail call loses its handlers, as the spec
  requires.
* `throw` copies the payload into a slot of a fixed-capacity *exception store* (256 slots reserved at
  the top of `vmBuf`), then unwinds: the throwing frame is searched at the throwing pc, each caller at
  its call site, innermost region first, clauses in order. A match lands exactly like a `br` to the
  clause's label (payload, then `exnref` for `_ref` kinds). Nothing matching down to the entry frame
  returns `TRAP_UNCAUGHT_EXN (12)`.
* `throw_ref` rethrows the *same* exception object (same tag, payload and identity); null traps with
  `TRAP_NULL_EXNREF (13)`.
* An `exnref` is a tagged store index. A module without `catch_ref`/`catch_all_ref` can never
  materialise one, so its slots are freed as soon as the exception is caught or escapes. Otherwise
  a full store is reclaimed by a conservative mark-sweep over the value stack, the globals and the
  payloads of live exceptions; it only runs when every frame is an interpreter frame (the
  interpreter API, not the JITs' per-call fallback, whose native frames it cannot see). More than
  256 simultaneously *live* exceptions trap with `TRAP_EXN_STORE_FULL (15)` — a documented capacity
  limit like the value and call stacks. `exnref` tables are valid but rejected at load
  (`ERR_UNSUPPORTED_RUNTIME`) so that no exnref can hide from the collector.

**Atomics** (one agent; every access is trivially sequentially consistent)

* Order of checks, as in the reference interpreter and V8: natural alignment of the effective address
  (`TRAP_UNALIGNED_ATOMIC (14)`), then bounds (`TRAP_MEM_OOB (4)`).
* RMWs compute in 64 bits and wrap to the access width; sub-word results are zero-extended.
  `cmpxchg` wraps `expected` to the access width before comparing; every RMW returns the old value.
* `memory.atomic.notify` returns `0` (no waiter can exist). `memory.atomic.wait32/64`: non-shared
  memory traps (`TRAP_WAIT_UNSHARED (16)`); a different value returns `1`; an equal value returns
  `2` ("timed-out") for a finite timeout and traps with `TRAP_WAIT_DEADLOCK (17)` for an infinite one
  (no other agent could ever notify). `atomic.fence` is a no-op.

**JITs and AOT.** The new bytecode ops (`OP_ATOMIC`, `OP_THROW`, `OP_THROW_REF`, `OP_TRY_MARK`) are
not accepted by `jitAnalyze`, so any function using them runs in the verified interpreter through the
JITs' exact per-call fallback; a trap code such as `TRAP_UNCAUGHT_EXN` propagates through native
frames unchanged (no native function can contain a handler). A module containing `catch_ref` or
`catch_all_ref` is not compiled natively at all: a native frame could hold an `exnref` in a
register where the exception store's collector cannot see it, so a native loop calling a
ref-catching helper would exhaust the store where the interpreter collects. With every frame
interpreted, a root-level fallback may collect exactly as the interpreter API does (tested by
`jitroot_ref`; `jitroot_noref` checks that ref-free modules keep their native root). The AOT-to-C emitter refuses
`throw`/`throw_ref`/`try_table`/`0xFE` bodies with `ERR_UNSUPPORTED_RUNTIME`.

## Receipts

Logs: [`docs/receipts/wasm3-eh-threads/`](receipts/wasm3-eh-threads/); certificates: `src/wasm3_eh_threads_laws.proofs.json`, `proofs/clever_wasm.proofs.json`.

Toolchain: CleverLang 0.3.1 (`cleverlang-031-flow-switch`), wabt 1.0.42, Node v24.14.1
(`--experimental-wasm-exnref`), Apple Silicon macOS.

| Gate | Result |
|---|---|
| `clever c src/api.clvr --require-noabort` | ok, **0 trap sites** (`clever checks`: 0 sites) |
| `clever c src/jit_api.clvr --require-noabort` | ok, **0 trap sites** (`clever checks`: 0 sites) |
| `clever test src/wasm3_eh_threads_laws.clvr` | 36 laws: 36 ok, 0 failed |
| `tools/prove_jit_laws.sh` (empty cache, `CLEVER_TV=strict`) | `wasm3_eh_threads_laws.clvr` **36/36 proven (bv 36), 0 vacuous**; `laws.clvr` 128/128; `jit_laws.clvr` 117/117 |
| `tests/conformance/test_wasm3_eh_threads.py` | **16,046/16,046**: validation 52 (wabt 51, V8 51), EH 351 (V8 350), atomics 7,101 (V8 7,099), AOT 4, loader 1, ARM64 JIT-vs-interpreter 986 (253 with a native root) |
| `tests/conformance/run_jit_diff.py --fuzz 100 --seed 21` | 57,790/57,790 agree, 0 disagreements (unchanged) |
| `tests/conformance/run_conformance.py` | output identical to `HEAD` (357/359 wabt, 357/357 V8) |
| `unsafe` / heap allocation in `src/*.clvr` | 0 / 0 |

Not V8-comparable (and so excluded from the V8 columns only): `TRAP_EXN_STORE_FULL` (V8's heap
has no 256-exception limit) and `TRAP_WAIT_DEADLOCK` (V8 on the main thread rejects waits instead).

**Mutation check** — each seeded bug was killed by the suite: handler search outer-first,
free-on-catch in a module with `catch_ref`, catch labels resolved inside the try_table,
`cmpxchg` without wrapping `expected`, no atomic alignment trap, `align <= natural` accepted.
The JIT-root check (`jitroot_ref`) was added after it caught a real divergence: a native loop
calling a `catch_ref` helper trapped with `TRAP_EXN_STORE_FULL` where the interpreter returned
44850. Fixed by keeping ref-catching modules out of the JITs.

**Known pre-existing issue, untouched:** `src/jit_x86_64_api.clvr` does not type-check at `HEAD`
(`JitState` has no field `fpCallerEnd`, referenced from `x86_64_avx2.clvr`); this change does not
alter that build.
