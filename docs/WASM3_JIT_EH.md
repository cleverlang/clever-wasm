# Native exception handling, the interpreter→JIT bridge and 4096 control frames

Track W3-1 does three things:

- `try_table`, `throw` and `throw_ref` now compile to native code on ARM64 and x86_64.
- An interpreted function that calls a compiled one now enters native code.
- The validator accepts 4096 nested control frames, up from 1024.

Before this work, a module with exceptions ran in the interpreter, even if most of its functions
compiled. The NetWasm shape `try_table { call hot_loop }` was the common case. It now runs at the
speed of the same code without exceptions:

| `try_table { call hot_loop }` | before | after | speedup | same code, no EH |
| --- | ---: | ---: | ---: | ---: |
| packet hash, Apple M5 Max (ARM64) | 4.82 ms | 0.315 ms | **15.3×** | 0.315 ms |
| packet hash, AMD EPYC 9B45 Zen 5 (x86_64) | 6.71 ms | 0.277 ms | **24.2×** | 0.277 ms |
| arithmetic loop, M5 Max | 20.96 ms | 0.361 ms | **58×** | 0.361 ms |
| arithmetic loop, Zen 5 | 18.44 ms | 0.242 ms | **76×** | 0.242 ms |

The speedup is the interpreter's cost on each kernel: a byte-load hash gains less than pure arithmetic.

## 1. What runs natively

| | Native | Notes |
| --- | --- | --- |
| `try_table` with `catch`, `catch_ref`, `catch_all`, `catch_all_ref` | yes | any nesting, several clauses, handlers in any enclosing region |
| `throw` caught in the same function | yes | a static jump: the payload stays in SSA values, with no runtime call |
| `throw` / `throw_ref` that leaves the function | yes | one helper call, then the same unwind as a trap |
| calls inside a `try_table` (direct and `call_indirect`) | yes | "guarded calls", see §2 |
| exceptions escaping into an interpreted caller | yes | the interpreter's handlers catch them (the bridge, §3) |
| `exnref` / `funcref` / `externref` locals (`OP_REF_LOCALS`) | yes | functions with them used to fall back |
| legacy `try` / `catch` / `catch_all` / `rethrow` / `delegate` | per function | the function with the legacy `try` stays interpreted. Its callees compile, and the module is no longer interpreter-only (`FEAT_INTERP_ONLY` 0x75 → 0x55) |
| tags whose payload has a `v128`, or more than 8 values | per function | interpreted |

Spec suites, interpreter and JIT compared on every assertion (`tests/conformance/run_wasm3_spec.py`):

| Suite | pass | fail | native calls, before → after | JIT-compiled modules, before → after |
| --- | ---: | ---: | ---: | ---: |
| `exceptions` | 118 | 0 | 12 → **80** of 86 | 13 of 16 |
| `legacy-exceptions` | 164 | 0 | 11 of 78 | 3 → **11** of 11 |
| `clever-wasm` (with the new `native_eh.wast`) | 125 | 0 | 34 of 101 | 7 of 15 |

ARM64 and x86_64 give identical tables. The 6 `exceptions` calls still interpreted are
`ref.test`/`ref.cast` (GC, track W3-4) and `return_call` inside a `try_table` (tail calls, track W3-2).
With those tracks merged (docs/INTEGRATION_2026-12-19.md) all 86 are native.
All 12 suites pass the gate on both architectures, with 0 failures and 0 interpreter/JIT disagreements.

## 2. Design

**Happy path.** A `try_table` emits no code. Its regions are static pc ranges (`W3X_EH_REGIONS`),
and the compiler resolves every throw site and call site against them at compile time. A `throw`
inside its own function's handler is a branch to the handler label, which receives the payload
operands. No frame is pushed and nothing is checked when no exception is thrown.

**Guarded calls.** A call inside a `try_table` is marked guarded (`IR_EH_MARK` in the call's B
operand). If an exception escapes the callee, the call site must land on a handler and not return
to its caller:

- *ARM64:* the call goes through a module stub that enters the callee on a nested trampoline
  (`h_eh_call`). Status 12 (exception escaped) is stored in the context's `EH_STATUS` word.
- *x86_64:* the stub (`xEmitEhStub`, `src/jit_eh.clvr`) builds a trampoline-shaped frame and points
  `ctx.entry_sp` at it. A trap in the callee then unwinds through the shared trap exit to the stub.
  Exceptions are stored as status, and any other trap continues out to the real entry. This costs
  no host round trip.

After the call, `IR_EH_STATUS` reads and clears the status. A nonzero status branches to a dispatch
block. That block asks the runtime for the matching clause (`IR_EH_CATCH`, `vmEhCatch`) and does a
`br_table` over the site's clauses. Each clause loads the payload (`IR_EH_PAYLOAD`) and the exnref
for `_ref` clauses into its label's operands. Register allocation treats a guarded call as a full
clobber, so every value live across the catch edge is in a stack slot when the handler reads it.

Measured overhead of a guarded call against a plain call: **2.9 ns** on the M5 Max and **7.5 ns** on Zen 5
(2000 calls of a 64-byte hash: 86.9 vs 81.0 µs; 98.6 vs 83.6 µs). A throw caught one frame up costs
35–39 ns.

**IR opcodes 60–65** (60..79 reserved for this track): `IR_EH_STATUS`, `IR_EH_CATCH`,
`IR_EH_PAYLOAD`, `IR_EH_SET`, `IR_EH_THROW`, `IR_EH_THROW_REF`. They exchange values through a
9-word buffer in the JIT context, at `reserved[5..13]`. The laws in §5 pin its offsets.

**exnrefs and the exception store.** The exception store has 256 slots. The interpreter can free an
exception the moment it is caught, unless a `catch_ref` made an exnref to it: such exceptions are
marked `EXN_SHARED`, and only the collector frees them. Native frames hold exnrefs where the
interpreter's collector cannot see them, so:

- a native throw never collects implicitly.
- On a full store, the host collects conservatively. Its roots are the native stack up to the
  outermost trampoline (`STACK_TOP`), the context words and the value stack. Then it retries the throw.
- If an interpreted throw finds the store full while native frames are live, the interpreter
  suspends with `HOST_EH_COLLECT`. The host collects with those roots and resumes the throw. The host
  counts live trampolines in `W3X_JIT_ATTACHED`.

A tag with no parameters and type index 0 used to encode as tag word 0, which looked absent. Tag
words now carry `TAG_PRESENT`.

## 3. The interpreter→JIT bridge

An interpreted call to a function the JIT compiled suspends like an import call (the `W3X_NATIVE`
bitmap). The host then runs the callee natively, at the interpreter's call depth and value-stack
base:

- The entry takes its stack budget and fast-window charge from `JCTX_BRIDGE_BUDGET` and
  `JCTX_BRIDGE_CHARGE`. ARM64 reads them in the module trampoline, which follows all function code.
  x86_64 reads them in a 3-instruction thunk appended after all other code (`xEmitBridgeThunk`).
- A normal return resumes the interpreter with the results.
- An exception that escapes (status 12, `W3X_ESCAPED`) is rethrown at the call site, so interpreted
  `try_table` handlers catch it.
- Other traps propagate.

Fuel-metered runs never leave the interpreter. More than 32 nested interp/native alternations stay
interpreted, and `CW_JIT_BRIDGE=0` turns the bridge off.

**The cost to the interpreter.** The bridge adds one check to the interpreted call path. The first
version kept the bitmap address in a local live across the whole dispatch loop in `vmRunFrames`.
That made *every* interpreted instruction 7–17% slower on x86_64 (gcc), even in loops without calls.
The check now reads the bitmap at the call. The exception-store-full path is in a `@cold` function
(`vmExnStoreFull`), so it is no longer inlined into the loop.

What is left is where the linker puts the interpreter. `jit_test_x86_64` links the interpreter
last, after the host and the JIT, so any change to those moves it. Interpreter times on a module
without EH, on Zen 5 (median of 21, three runs each; base is the commit before this track):

| interpreter, no-EH module | base | after | base, `-falign-functions=64` | after, `-falign-functions=64` |
| --- | ---: | ---: | ---: | ---: |
| packet hash (no calls) | 6.52–6.65 ms | 7.16–7.27 ms | 6.37–6.42 ms | **6.03–6.09 ms** |
| `fib(25)` (calls only) | 6.25–6.27 ms | 6.84–6.90 ms | 6.18–6.20 ms | **6.10–6.11 ms** |

With function starts normalized, the new interpreter is 1–5% *faster* than the old one. In the
default link it is ±10% either way, depending on what precedes it. Builds of this branch measured
+2% and +10% with an identical interpreter. Pinning the interpreter's alignment in the build
scripts would remove this lottery for every future change, but it is a build-flag change outside
this track. On the M5 Max the interpreter is at parity within noise (5.4–5.8 ms vs 5.4–5.7 ms).
Taking the bridge check out of line as well made things worse (+15%).

**The cost to compiled code: none, once the code stays where it was.** The first x86_64 version
loaded the budget and charge in the module trampoline, which comes before the function table. That
moved every function 16 bytes. The x86_64 backend aligns no function or loop, so the same machine
code ran 5–20% slower on several wasm.fyi workloads: `zig-csv-columnar` +19%, `zig-sparse-cg` +8%,
`heatshrink-stream` +6%, `tinyexpr` +5%. Dumps of the code images showed them byte-identical
except for the 16-byte shift. Now the trampoline is the one from before the bridge, and the thunk
sits after all other code. For modules without exceptions, the image is byte-identical to the
baseline up to the old end of code, and those four workloads measure 1.000–1.004 again.

## 4. `MAX_CTRL_STACK` 1024 → 4096

The validator's and the compiler's control-frame arrays and masks grow to 4096 entries (masks
1023 → 4095). 4095 nested blocks plus the function frame now validate, compile and run natively.
4096 returns `ERR_CAPACITY_EXCEEDED`. This covers NetWasm's `Micro.wasm` (1,968 nested blocks) and
large Rust `match` statements. Tags, locals and the value-stack bitmap keep their own capacities.

## 5. Laws

`src/jit_eh_laws.clvr` has 18 laws, all `proof by bv`. Each one is bit-blasted and refuted by
CaDiCaL, and its LRAT certificate is re-checked by the Clever kernel. The certificates are committed
in `src/jit_eh_laws.proofs.json`. Results: 18/18 proven, 0 failed, 0 vacuous. `clever laws --vacuity`
finds an input making each guard false. The laws are stated on the helpers the emitters call
(`jitEhKind`, `jitEhPayloadOff`, `jitEhArity`, `ehTagWord`), so they constrain the code that runs.

| Law | Says |
| --- | --- |
| `jit_eh_opcode_range` | every EH opcode is in 60..79 |
| `jit_eh_mark_not_value` | the guarded-call mark is never an instruction index |
| `jit_eh_kind_round_trip` | the runtime reads back the operation and payload count a site encodes |
| `jit_eh_payload_in_buffer`, `jit_eh_payload_distinct` | the 9 exchange words are aligned, distinct, after `EH_STATUS` and before `H_EH_CALL` and the bridge words |
| `jit_eh_buffer_holds_payload` | the largest payload plus one exnref fit |
| `jit_eh_clause_arity`, `jit_eh_clause_kinds` | operands per clause kind, and the dispatch's payload/exnref split recovers them |
| `jit_eh_tag_word` | a tag word round-trips its type, slots and parameter count, and is never taken for an absent entry |
| `jit_eh_header_flags` | a fresh exception is neither marked nor shared, and the header the host reads ignores both bits |
| `jit_eh_exnref_roots` | an exnref names its slot to the conservative collector |
| `jit_eh_collect_sentinel` | a suspended collect request is never mistaken for a pending call |
| `jit_eh_x86_stub_alignment` | the x86_64 stub enters the callee with SysV stack alignment |
| `jit_bridge_budget_round_trip`, `jit_bridge_depth_fits` | the bridge's packed depth and value base round-trip |
| `jit_bridge_fast_window` | bridge charge plus frame charge inside the fast window implies the interpreter's frame and value caps |
| `w3_ctrl_stack_mask`, `w3_ctrl_stack_pow2` | every admitted control frame index survives the 4095 masks |

`tools/prove_jit_laws.sh` now also proves `src/jit_eh*_laws.clvr`. The gate, run from an empty
certificate cache, proved 431/431 laws in 11 files: 0 failed, 0 vacuous.
`tools/verify_all_proofs.sh` over every law file: **1,683/1,683 laws in 32 files**, 0 failed,
0 vacuous. Certificates whose law keys changed were refreshed.

## 6. Gates and differential testing

| Check | ARM64 (M5 Max) | x86_64 (Zen 5) |
| --- | --- | --- |
| `tools/build_jit.sh --no-bench --fuzz 200 --stress 100` | **ok** (668 s) | n/a (Apple Silicon gate) |
| `tools/jit_gate.py` safety: 0 trap sites, 0 `unsafe`, 0 heap, 0 FMA, every export `@noabort(strict)` | ok, 102 sources, `jit_eh.clvr` registered for both JITs | ok |
| interpreter vs JIT (`run_jit_diff.py --fuzz 200` / `run_jit_x86_64_diff.py`) | 120,846 calls, 0 disagreements | 132,572 calls, 0 disagreements |
| `run_jit_stress.py` | 100 modules, 9,776 calls, 0 findings | n/a |
| all 12 spec suites | gate PASS | gate PASS |

## 7. wasm.fyi: no steady-state regression

Here, A is the adapter built from the commit before this track (147067f) and B is this branch.
Every process runs all 152 workloads in ABBA order: compile, instantiate, 2 warm-up calls and 10
timed samples. A workload's score is the minimum, over processes, of its median sample. All
152/152 checksums are correct in every process.

| Host | rounds | A geomean | B geomean | B/A |
| --- | ---: | ---: | ---: | ---: |
| AMD EPYC 9B45 Zen 5, `taskset -c 6`, load ≈1.0 | 5 (20 processes) | 196.45 µs | 196.66 µs | **+0.11%** |

Per-process geomeans on Zen 5 span 197.9–200.3 µs for both builds. Every workload is within
±1.8% except one:

- **`calls/host-to-wasm`, +1 cycle (2.43 → 2.67 ns per call).** The host→Wasm fast path
  (`cw_jit_call_fn` → a pure leaf) has the same instructions in both binaries: its disassembly is
  identical. The call is about ten cycles, and where the linker puts that function relative to the
  compiled code decides one of them. The host code before it grew, which moved it. Forcing it to
  other cache-line offsets (0, 16, 48) gave the same or a worse time.
- **`calls/wasm-to-host`** had the same kind of shift (+20%, one cycle of a five-cycle import call).
  The adapter's import callback, which compiled code calls on every iteration, now has its own
  cache line (`adapters/wasm-fyi/adapter.c`). It measures 1.000.

An earlier run, before the thunk fix, gave +0.06% for the geomean. The per-workload shifts above
were inside that number, which is why each outlier was rerun on its own (ABBA, 3–10 rounds, 20
samples).

The M5 Max ABBA was not run; on ARM64 the module trampoline follows all function code, so the
bridge does not move compiled functions there.

## Follow-up

- **Pin the interpreter's alignment in the build scripts** (e.g. `-falign-functions=64` for
  `cw_interp.c` in `tools/build_jit_x86_64.sh` and `adapters/wasm-fyi/build.sh`). Interpreter speed
  currently swings ±10% with whatever is linked before it (§3); pinning it is a separate change
  outside this track.

## 8. Benchmark details

`tests/bench/eh_netwasm.wat` contains the workloads, and `tests/bench/eh_netwasm_noeh.wat` holds the same code without exceptions:

- `handle`: `try_table (catch $bad) { call $hot_loop }`, an FNV-1a hash plus a word mix over 4 KiB, 64 rounds.
- `handle_sum`: the same shape around an arithmetic loop of 10⁶ iterations.
- `guarded_calls`: 2000 guarded calls of the 64-byte hash.
- `throws`: 2000 calls that each throw and are caught one frame up.

Each number is the median of 31 runs by `out/jit_test --iters 31` (`jit_us`). The "before" build is
147067f, where the EH module runs in the interpreter (`native=0`).

| | M5 Max before | after | | Zen 5 before | after | |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `handle` | 4820 µs | 315 µs | 15.3× | 6710 µs | 277 µs | 24.2× |
| `handle_sum` | 20962 µs | 361 µs | 58× | 18436 µs | 242 µs | 76× |
| `guarded_calls` | 2327 µs | 86.9 µs | 26.8× | 3523 µs | 98.6 µs | 35.7× |
| `throws` | 168 µs | 70.5 µs | 2.4× | 221 µs | 77.5 µs | 2.9× |

The M5 Max ran at 1-minute load 11.7–12.4, shared with other sessions. Zen 5 ran at load 1.0–1.5.
All results match the interpreter bit for bit.

## Reproduce

```sh
export CLEVER_BIN=/path/to/clever    # CleverLang 0.3.2
tools/build_jit_bin.sh
python3 tests/conformance/run_wasm3_spec.py --suites exceptions,legacy-exceptions,clever-wasm
tools/prove_jit_laws.sh
tools/build_jit.sh --no-bench --fuzz 200 --stress 100
wat2wasm tests/bench/eh_netwasm.wat -o eh.wasm
out/jit_test --iters 31 eh.wasm handle 4096 64
# x86_64: emit on the CleverLang host, build on Linux
CLVR=$CLEVER_BIN tools/build_jit_x86_64.sh emit      # then, on the x86_64 machine:
tools/build_jit_x86_64.sh cc && python3 tests/conformance/run_jit_x86_64_diff.py
```
