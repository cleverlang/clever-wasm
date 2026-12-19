# Wasm 3.0 native JIT: `gc`, stack switching and the component `tag` section (Track W3-4)

Before this track, any module with a GC type, a `0xFB` instruction or a continuation type ran in
the interpreter as a whole (`FEAT_INTERP_ONLY` held `FEAT_GC | FEAT_CONT`). Both JITs, ARM64 and
x86_64, now compile those modules function by function. Inline accessors become straight-line
machine code; allocation, casts and continuations become calls to the verified runtime, and the
enclosing function and its loops stay native.

| | before | after (ARM64 = x86_64) |
|---|---:|---:|
| official `gc` suite: native calls / calls | 0 / 611 | **551 / 611** |
| official `gc` suite: JIT-compiled modules | 0 / 100 | **65 / 100** |
| `stack-switching` suite: native calls | 0 / 40 | **32 / 40** (modules 37 / 44) |
| `clever-wasm` local suite: native calls | 27 / 63 | **49 / 84** (+ `gc_native.wast`, 25 / 25 functions native) |
| failures, interpreter≠JIT disagreements | 0 | **0** |

Every function still outside native code is there because of an instruction that does not belong
to this track (see [What still runs interpreted](#what-still-runs-interpreted)). No `gc` or
continuation instruction keeps a function out.

## Design

### IR (`src/ir_types.clvr`, opcodes 120..125 reserved for this track)

| op | | lowering |
|---|---|---|
| `IR_GC_OBJ` 120 | reference → object word offset | tag compare, `W3X` header present, handle < count, handle word bit 63 clear; one shared trap-18 stub |
| `IR_VM_LOAD` 121 | `vmBuf[a + disp]` | one `ldr`/`mov` off the context register (`ctx + 1024 + 8·(a + disp)`) |
| `IR_VM_STORE` 122 | `vmBuf[a + disp] = b` | one 64-bit store (x86: i32/f32 zero-extended first, as the interpreter keeps them) |
| `IR_GC_CHECK` 123 | trap unless `a <u b` | `cmp` + `b.hs`/`jae` to the trap stub (`cbz` when `b` is the constant 1) |
| `IR_GC_CALL` 124 | runtime call | operands to `CwJitCtx.xargs`, `blr`/`call [ctx + 344]` (`h_gc`), status → trap path, value back in `x1`/`rdx` |
| `IR_GC_RES` 125 | `xargs[k]` after a call | one load |

`IR_GC_CALL` is an ordinary call to the register allocator (`irIsCall`), so live values are
spilled across it exactly as across a direct call.

### Inline, no runtime call (`src/jit_w3_gc.clvr` `w3gcLowerGc`)

* `ref.i31`: `extend_u`, `and 0x7FFF_FFFF`, `or I31_TAG`.
* `i31.get_s` / `get_u`: a single masked compare against `I31_TAG`. It is exactly `i31Is` and traps
  on null. Then `wrap` with `shl 1; shr_s 1`, or `and 0x7FFF_FFFF`.
* `ref.eq`: `i64.eq` on the words. `ref.as_non_null` and `br_on_null` / `br_on_non_null` compare
  against the null word.
* `any.convert_extern` / `extern.convert_any`: the loader emits no instruction for them (an
  external and an internal reference are the same word), so they cost nothing.
* `struct.get{,_s,_u}` / `struct.set`: `IR_GC_OBJ`, then a load or store at the field's fixed
  displacement. Packed fields are widened with `and`, or `shl`/`shr_s`. A v128 field is two words.
* `array.len`: `IR_GC_OBJ` + one load.
* `array.get{,_s,_u}` / `array.set`: `IR_GC_OBJ`, then the length load and an unsigned bounds
  check, so null traps before bounds, as in the interpreter. Then:
  * plain elements: one load or store at `o + 2 + i` (`2i` for v128);
  * packed i8 / i16 elements: word `i >> 3` or `i >> 2`, bit `(i & 7) << 3` or `(i & 3) << 4`;
    read-modify-write on set.

These are plain IR values: the register allocator keeps the object offsets and field values in
registers like any other load, compare or arithmetic.

### Through the verified runtime (`w3gcCall`, exported as `clever_wasm_jit[_x86_64]_gc_call`)

`struct.new{,_default}`, `array.new{,_default,_fixed,_data,_elem}`, `array.fill/copy/init_data/
init_elem`, `ref.test{,_null}`, `ref.cast{,_null}`, `br_on_cast{,_fail}`, `cont.new`, `cont.bind`,
`suspend`, `switch`, `resume`, `resume_throw`, `resume_throw_ref`.

* Native code writes the operands to `xargs`. `h_gc` (`jit/jit_w3_gc_host.h`, shared by both hosts)
  calls the runtime, which runs the very instruction the interpreter would (`gcExec` /
  `contExec`), on the operands placed at the native frame's value-stack base. That base is decoded
  from the budget register (`w3gcFrame`; native frames never use the value stack).
* Subtyping and canonical rec groups are therefore exactly the interpreter's (`src/wasm3_gc.clvr`),
  not a copy.
* `br_on_cast{,_fail}` is a runtime `ref.test` that keeps the operand, followed by a native
  `br_if`.

**Allocation and the collector.**
* The runtime call runs with `W3X_EXN_GC_OK = 0`: an allocation that finds the arena full returns
  `TRAP_GC_HEAP_FULL` with nothing changed.
* Only then does the host gather roots and collect (`vmCollectRoots`, a new entry next to
  `vmCollect` that marks a list of words before the value stack), and it retries once. A second
  "full" is the real trap.
* Roots are found conservatively:
  * callee-saved registers;
  * `args`, `results` and the exception payload words of the context (not `xargs`: every call
    overwrites them, so nothing live is left there);
  * every stack word from `h_gc` to the outermost live trampoline whose upper half is the gc or
    exception tag.

  Caller-saved values live across the call were spilled by the native code.
* Handles never move (objects do, and the handle table is updated), so a stale tagged word can
  only keep garbage alive, never corrupt.
* The common allocation is a single call with no scanning.

**Continuations.**
* `cont.new` / `cont.bind` return a reference.
* `suspend` and `switch` run in the runtime. Executed natively they can only trap: a native frame
  is never inside a continuation, because continuations run in the interpreter.
* `resume` scans the roots first (`W3GC_ROOTS`, bit 32 of the pc word), then runs the continuation
  in the interpreter (`vmRunFrames`) above the native frame's prompt, with the interpreter's
  memory view.
  * Imports called from inside are finished by the host and the call completed
    (`clever_wasm_jit_gc_finish`).
  * Memory growth is published back to the native mapping.
* Its outcome comes back in `xargs`: the values, or the ordinal of the handler clause whose tag was
  suspended, with that clause's payload and the new continuation.
* A resume with handler clauses ends the IR block with a `TERM_BR_TAB` on that ordinal. The
  fall-through block gets the results; each clause block writes its payload to the label's slots
  and jumps to the label.
* `jitAnalyze` now counts a label clause's entry height (label height + arity) in the frame size.
  That height can exceed every height of the resume itself.

### Front end (`src/jit_cfg.clvr`, `src/ir_build.clvr`)

* `jitAnalyze` and `irSupported` accept `OP_GC` (`0xED`), `OP_CONT` (`0xFD`) and
  `OP_REF_LOCALS` (`0xE2`, which nulls reference locals on entry).
* `w3gcArity` gives the stack effect. A runtime call makes the function a non-leaf.
* A function that is inlined into its callers may use the inline gc accessors, but not a runtime
  call.
* `FEAT_INTERP_ONLY` drops `FEAT_GC | FEAT_CONT`: `0x75` → `0x64` on this branch. With native
  64-bit tables and table initialisers (docs/WASM3_JIT_CALLS_TABLES.md) only `FEAT_FUNCSUB`
  (`0x40`) is left.

### With exceptions, the re-entry bridge and tail calls (integration)

The track was written before native exceptions (docs/WASM3_JIT_EH.md) and the interpreter's bridge into
native code. Together they need this, tested by `w3_cross_gc.wast` and `w3_cross_cont.wast`:

* **Exceptions out of a `resume`.** The prompt of a native resume has no code, so `ehUnwind` finds no
  interpreter handler there and the exception leaves the runtime as trap 12, as out of a native
  call. A resume inside a `try_table` region sets `W3GC_GUARDED`: the thunk reports the exception in
  `JCTX_EH_STATUS` and the code dispatches to its own handlers.
* **No bridge with continuation types.** Interpreted code inside a continuation must not enter native
  code, which a suspension could not capture. Such a module gets no native-callee bitmap.
* **Collecting under native frames.** `W3X_JIT_ATTACHED` counts live trampolines in modules with a
  GC arena too. Below them an interpreted allocation that finds the arena full suspends to the host
  (`vmStoreFull`), which collects with the native roots and runs the instruction again for as long as
  a collection frees something. Exceptions in flight are roots of every collection.
* **The value stack below native frames** holds no live words of theirs, only what earlier calls left.
  `W3X_CLEAN` tracks where that gap starts and `vmStackClean` clears it before a collection reads it.
  The hosts likewise clear `args` and `results` around the outermost call. Roots stay conservative: a
  stale word in a live native frame's unused slot can still keep an object alive.
* **Globals.** A resume may write any global, so it clears both back ends' immutable-global facts.

### Encoding change in the bytecode (`src/vm_cont.clvr`)

`OP_CONT` `aux3` now carries the tag in bits 0..11 and the result count in bits 12..23 (saturated at
`CT_PUSH_MAX`), so native code knows a continuation instruction's stack effect. `contExec` masks
the tag. `contSuspend` records the capturing prompt (`W3X_CONT_HIT`) for `w3gcFinish`.

### Component Model core section 13 (`jit/component_host.c`, commit `ddc51f8`)

* `parse_core` accepts the Wasm EH `tag` section (id 13) in a component's core modules.
* Merged core modules keep it, so P2 components that use exceptions load and run instead of
  failing with `unsupported core section 13`.

## Receipts

All on the final tree. ARM64: Apple M5 Max, macOS 27.4. x86_64: `clevergcp` (AMD EPYC Zen 5,
8 vCPU), built in `/dev/shm/cw-w3-4`, since removed.

### Conformance

```
python3 tests/conformance/run_wasm3_spec.py --suites gc,stack-switching,clever-wasm
```

| Suite | .wast | pass | fail | skip | interp≠JIT | calls (native) | modules (JIT) |
|---|---:|---:|---:|---:|---:|---:|---:|
| `gc` | 17 | 785 | 0 | 20 | 0 | 611 (551) | 100 (65) |
| `stack-switching` | 4 | 149 | 0 | 10 | 0 | 40 (32) | 44 (37) |
| `clever-wasm` | 4 | 105 | 0 | 0 | 0 | 84 (49) | 12 (7) |

Identical on ARM64 and x86_64. Gate PASS on both. Every assertion runs on the JIT and on the
interpreter, and the two agree.

`tests/conformance/wast/gc_native.wast` (new, 22 assertions) runs the collector under native
frames:
* roots in a local, in a caller's operand stack (three lists live as `struct.new` operands while a
  fourth is built), in a global, in a table and in a loop-carried register;
* cycles;
* packed, reference, v128 and f32/f64 payloads, with NaN bits kept;
* every packed lane position, both extensions;
* `array.new_data/elem`, `array.fill/copy/init_data`;
* `br_on_cast{,_fail}` and `ref.test`;
* native null, bounds, i31 and cast traps;
* a generator whose continuation allocates 5× the arena between 60 `resume`s while the native
  caller holds a list in a local.

All 25 functions compile natively. The expected values come from an independent Python model, not
from either engine.

```
python3 tests/conformance/test_wasi_p2.py      261/261 passed, 2 skipped (no wasm32-wasip2 Rust std)
```

### Proofs

`src/jit_w3_gc_laws.clvr` (+ `.proofs.json`): 14 laws, **14 proven (bv, LRAT re-checked by the
Clever kernel), 0 failed, 0 vacuous**. Each states that the operation sequence the JIT emits,
written with the interpreter's own operators (`src/ops.clvr`), equals the interpreter's
definition (`src/vm_gc.clvr`):

| law | |
|---|---|
| `w3gc_ref_i31_lowering` | native `ref.i31` = `i31Make` |
| `w3gc_i31_check_lowering` | the one masked compare = `i31Is`; null fails it |
| `w3gc_i31_get_lowering` | native `get_u` / `get_s` = `i31GetU` / `i31GetS` |
| `w3gc_i31_native_round_trip` | `get ∘ ref.i31` = zero / sign extension of 31 bits |
| `w3gc_ref_eq_i31` | `ref.eq` on i31 words = equality of the 31-bit values |
| `w3gc_obj_lowering` | native object check passes ⇔ `gcObj` finds a live object, same offset |
| `w3gc_obj_rejects_non_objects` | null, i31 and exception references always trap |
| `w3gc_bounds_lowering` | unsigned i32 bounds check: negative indices always trap |
| `w3gc_widen_lowering` | `and` / `shl;shr_s` = `fieldWiden` for i8/i16, signed/unsigned |
| `w3gc_packed_get_lowering` | native lane word/shift/widen = `fieldWiden ∘ packedGet` |
| `w3gc_packed_set_lowering` | native read-modify-write = `packedPut` |
| `w3gc_pc_word` | the pc word keeps the pc and the roots flag apart |
| `w3gc_frame_decode` | the budget register gives back the frame's value-stack base and depth |
| `w3gc_cont_aux3` | `OP_CONT` aux3 packs tag and result count losslessly, other fields intact |

Law files whose definitions this track touched were re-proven and their certificates
recommitted:
* `wasm3_types_laws`: 15/15 (`FEAT_INTERP_ONLY`);
* `ir_laws`: 100/100 (`irHasA/B`, `irIsCall`);
* `fortress_1000_laws`: 379/379.

For each, a fresh proof of the baseline (`ddc51f8`) reproduces the committed keys and the
candidate's keys differ, so the change is this track's. `src/jit_laws.proofs.json` is left as
it is: its keys already differ from a fresh proof at the baseline, and this track leaves them
unchanged (baseline fresh = candidate fresh, 148/148 proven by the gate).

### Safety gate

`tools/build_jit.sh --no-bench --fuzz 200 --stress 100`: **`build_jit: ok`** (exit 0, 899 s).
* `--require-noabort` builds of both TUs; trap sites, `unsafe`, heap and noabort exports are clean.
* Every law file in `tools/prove_jit_laws.sh` is proven, `jit_w3_gc_laws` included.
* The differential suite agrees on **120,846 / 120,846** calls, bit-exact against the interpreter
  (conformance, adversarial, matrix, fuzz 200).
* `run_jit_stress`: 100 modules, 9,776 calls, **0 findings**.

`tools/jit_gate.py` registers `src/jit_w3_gc.clvr` (both TUs), `src/jit_w3_gc_arm64.clvr` and
`src/jit_w3_gc_x86_64.clvr`. Each is at 0 `unsafe`, 0 heap, 0 trap sites. `clever checks`
(`CLEVER_TV=strict`) reports `total: 0 sites` for `src/jit_api.clvr`, `src/jit_x86_64_api.clvr`
and `src/api.clvr`, and every TU is emitted with `--require-noabort`. No FMA is emitted.

### `wasm.fyi`: zero steady-state change

The JIT's machine code for all **152** `wasm.fyi` workload modules was hashed (FNV-1a over the whole
code image, `CW_JIT_THREADS=1`) with the baseline (`ddc51f8`) and with this track:

| | modules | compiled | code images that differ |
|---|---:|---:|---:|
| ARM64 | 152 | 152 | **0** |
| x86_64 | 152 | 152 | **0** |

The steady state runs byte-identical machine code, so this track changes none of it. Timed
confirmation with the wasm.fyi harness: `wasmfyi run -e clever-wasm-jit -c public --launches 5
--iters 10`, baseline and candidate adapters built from the same `adapter.c`.

| | runs | baseline steady GM | candidate steady GM | candidate / baseline | run-to-run spread |
|---|---|---:|---:|---:|---:|
| ARM64, M5 Max, P-core pinned (`taskpolicy -B; taskpolicy -t 0 -l 0`) | B/C/C/B/B/C/C/B after a warm-up | 156.53 µs | 156.64 µs | **+0.07%** | 155.80–157.60 µs |
| x86_64, Zen 5, `--pin-cpu 3` | B/C/C/B | 211.98 µs | 212.10 µs | **+0.06%** | ±0.11% |

Both are within noise, and the 152 workloads pass on both builds.

One placement effect is worth recording. On x86_64, the `calls/host-to-wasm` micro (a host→wasm
call, about 24 ns) reads 24.18 µs on the baseline and 26.58 µs on the candidate in the default
build. This is not the JIT code: it is byte-identical, and so are the image's `meta` words. The cause
is where the host's call trampoline (`cw_jit_call_fn`) lands, and the bigger generated JIT TU moves
it:
* The same baseline code reads 24.18, 26.62 or 29.03 µs depending only on link order and
  alignment.
* Built with `-falign-functions=64 -falign-loops=64`, baseline and candidate measure the same:
  26.62 vs 26.62 µs, and 1.2205 vs 1.2201 ms for `wasm-to-host`.

On ARM64 both call micros are unchanged (14.1 µs, 0.70 ms). Making that trampoline
placement-independent is follow-up work for the host, not for this track.

## What still runs interpreted

In the three suites, every function that is not native uses an instruction outside this track:

| cause | where |
|---|---|
| `call_indirect` against a type with a declared supertype (`FEAT_FUNCSUB` keeps the module out) | `type-subtyping` (25 calls) |
| legacy exceptions (`FEAT_LEGACY_EH`) | `legacy_eh` (15) |
| `try_table` with `catch_ref` (`hasRefCatch`: the module stays interpreted) | `gc_collector` (17), `resume_throw` (4), `stack_switching.wast` module 5 |
| `try_table` / `throw` in the function (0xEC / 0xEA) | `cont`, `resume_throw`, `stack_switching.wast` |
| `table.size/grow/fill/copy/init` (`OP_BULK` table forms) | `i31` (12), `array`, `array_init_elem` |
| `table.get` on a non-zero table, `return_call` (0x12), `call_ref` (0xEE) | `ref_test`, `ref_cast`, `cont`, `stack_switching.wast` |

They run in the verified interpreter inside the same process, and the result is identical.

That table describes the track's own branch. After the integration with W3-1, W3-2 and W3-3 only the
first two rows are left (`gc`: 586 of 611 calls native, `stack-switching`: 40 of 40, `exceptions`: 86
of 86, `legacy-exceptions`: 11 of 78).
