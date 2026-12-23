# No interpreter fallback because of size

Branch `fix/no-interp-on-integrate`: `fix/no-interp-large-fns` (based on 6f637ec) merged with `integrate/all` at
0f50072, which adds native Wasm 3.0 and the deterministic JIT. Issue cleverlang/clever-wasm#10.

Before, a function past any per-function table of the JIT ran in the interpreter, 10 to 80 times slower
than native code. Now its size is never a reason. On a stand-in for TinyARM's 435 KB CPU loop (one
function of 536 KB) the total run time went from **41.4 s to 0.75 s on x86_64**, and on a heavily loaded
ARM64 Mac from 46.8 s to between 1.1 and 1.5 s. TinyARM itself is not public and was not run.

## What was interpreted, and is not any more

| module | before | now |
|---|---|---|
| `yyjson-patch-merge-O0.wasm` | f42: 252,429 instructions, half of the module | 0 interpreted (212 native, 29 inlined) |
| `Micro.p1.wasm` (NetWasm) | f2153, f2155, f2161, f3750 | 0 interpreted (6,018 native, 353 inlined) |
| `MicroS0`, `MicroS2` (NetWasm), against `integrate/all` | 2 functions, 1 function | 0 interpreted |
| the other 6 NetWasm modules and all 150 wasm.fyi workloads | none against `integrate/all` | 0 interpreted |

## How it works

There is no second code generator. A function that does not fit the whole-function SSA graph is compiled
in **regions** (`src/ir_region.clvr`), each through the same optimizer, register allocator and instruction
selectors as any other function, so every opcode, trap and exception behaves the same in both.

* A region is a contiguous range of bytecode entered only at its first instruction. It holds up to 4,096
  instructions over any number of blocks, and the cut does not split a loop that fits.
* All regions share one native frame, where every local and operand slot has a home. A region reads the
  homes it needs at its entry, works in registers, and writes back on the edges that leave it.
* Region numbering: a region names only the locals it touches, so a function may have thousands.
* Liveness over the regions drops the write of a local that nothing reads later. Register allocators reuse
  locals heavily, so most writes disappear.
* If a region overflows a table it is cut again at half the length, down to one instruction.
* An instruction that moves more than 64 operands gets a region of its own that moves them home to home.

| limit before | now |
|---|---|
| 131,072 instructions; 98,304 for the optimizer | 2^24; the host sizes the work buffer from the longest function |
| 8,191 blocks, 65,534 IR nodes, 32,768 edges and patches | per region |
| 1,024 locals, 256 operands deep; 448 variables for the optimizer | 65,535 slots; the validator admits 32,768 locals |
| `br_table` of 2,048 entries | tables of 8,192 entries, chained beyond that |
| 64 parameters, 8 results (slots) | passed in the interpreter's value-stack slots beyond that |
| types and v128 slots of the first 1,024 locals | all 32,768 the validator admits |
| 262,144 unlinked calls per module | 4,194,304; calls beyond that go through a table slot |

`--stats` reports `native`, `inlined` (moved into the only caller) and `interpreted` separately, with the
reason and size of each interpreted function. `CW_JIT_REGIONS=N` (for tests) compiles every function in
regions of at most N instructions.

## Wasm 3.0 in large functions

`integrate/all` compiles GC, tail calls, typed references, multiple memories, memory64, atomics, exceptions and stack
switching natively, but its GC lowering refused regions. Now all of them work in regions, so none of them makes a large
function fall back. Three places needed more than the merge:

* **The collector** scans the native stack conservatively and objects keep their handles, so it finds a reference in a
  home of the frame as it does in a spill slot. Reference locals are set to null in their homes at the function's entry.
* **Instructions with more than 64 operand words** (`array.new_fixed`, `struct.new`, `resume`, `suspend`) pass the
  address and the count of their homes to the runtime instead of copying them to `xargs`.
* **Planned waves.** A region reads nothing that another thread wrote, and calls waiting for a link are listed once for
  both kinds of function, so the code is the same for every number of threads here too.

## Verification

On the final sources. ARM64 is an M5 Max, x86_64 an EPYC 9B45. "Regions of N" forces every function into regions of at
most N instructions (`CW_JIT_REGIONS=N`).

| check | ARM64 | x86_64 |
|---|---|---|
| generated code of the wasm.fyi modules against `integrate/all` | 150 of 150 identical | 152 of 152 identical |
| wasm.fyi results: normal, regions of 4096, of 12 | 152 of 152, all three | 152 of 152, all three |
| 12 spec suites: normal, regions of 4096, of 3 | pass, all three | pass, all three |
| 17 giant modules, JIT = interpreter = Wasmtime, 0 interpreted | 34 of 34 runs | 34 of 34 runs |
| random giants, `CW_JIT_THREADS=1`, 4 region modes, JIT = interpreter | 480 modules, 4,070 runs, 0 differences | 4,100 modules, 34,850 runs, 0 differences |
| recorded regressions: normal, regions of 4096, of 7 | 8,430 calls, 0 failures | 8,430 calls, 0 failures |
| same code with 1, 4 and 8 threads, in 4 region modes | 150 of 150, and 22 of 22 large modules | 152 of 152, and 17 of 17 large modules (2 modes) |

* The giants (`tests/conformance/giant_gen.py`, `run_giant.py`): a 3,200-case interpreter loop and the same as a
  decision tree (1.1 MB each), 3,000 locals, 700 v128 locals, 3,000 live operands, a `br_table` of 9,000 entries,
  600,000 straight-line instructions, calls of every arity, signatures of up to 700 parameters and 600 results,
  exceptions, traps, and new here: tail calls, references and tables, memories, GC, continuations. Wasmtime has no
  stack switching on ARM64, so there the continuation module is compared with the interpreter only.
* x86_64, also in regions: 487,000 calls of the differential, loop, memory, atomics, wide-arithmetic and SIMD suites and
  440 stress modules, 280 of them mostly of huge functions, with 0 differences.
* Some rows were not repeated after the last changes, which touch only x86_64 code and the test tools: ARM64 determinism,
  320 of the random giants on ARM64, 2,600 on x86_64 (before the merge of the `i64.rem_u` fix), and the bullet above.
* Laws: 36 files, 1,784 laws, all proven, none vacuous. `src/ir_region_laws.clvr` has 16: the work-buffer layout, the
  numbering of homes, long tables, stack steps, wide signatures.
* GATE_LINE

### Bugs found

| bug | where it was |
|---|---|
| After a call that threw into a `try_table`, the catching function read the callee's values in `xmm10` to `xmm15` (wrong results) | **`integrate/all`, x86_64** |
| A GC or `resume` instruction with more than 64 operand words failed with an unsupported runtime operation | this merge |
| Type inference read 8 stale words at the return of a function with a wide result | this merge |
| The x86_64 host mapped too little for the list of calls, so every module was interpreted | this merge |
| `call_ref` reached the function table by `ADR` or by three instructions, so its code depended on the place | `integrate/all` |

All are fixed. The first has a recorded case, `tests/conformance/regressions/eh_saved_fp.wasm`, which fails on
`integrate/all`. It needs an exception that crosses a call while the caller keeps an `f32`, `f64` or `v128` in a register.

## Speed

Emulators in `tests/bench/emulators`, built like TinyARM (`wasm32-wasi`, `-O3`, `baseline+simd128`), each
running a bare-metal guest. The three RISC-V ones agree on the guest's checksum. Wasmtime is 51.0.2.
Total time in seconds, compilation included:

| x86_64 | `integrate/all` | now | interpreter | Wasmtime |
|---|---:|---:|---:|---:|
| `rv32_giant` (one 536 KB function) | 85.09 | **1.18** | 74.58 | 1.51 |
| `rv32ima` | 0.96 | 0.88 | 68.6 | 0.96 |
| `tinyemu` (RV64GC) | 0.90 | 0.85 | 68.1 | 0.98 |
| `z80` | 0.89 | 0.88 | 36.3 | 1.10 |

The server was overloaded (load 13 on 8 cores), so compare within a row, to about 10%. On a quieter machine the branch
before the merge took 0.75 s on `rv32_giant`, against 41.36 s before and 0.87 s for Wasmtime.

**The gap to Wasmtime.** On the giant function our generated code is slower: 1.15 times in this run and 1.23 to 1.30
times in earlier ones on x86_64, about 1.34 times on ARM64 (before the merge), compilation excluded. The total is lower
only because we compile it 1.5 to 6 times faster. TinyEMU, which has no large function, is 1.4 times slower than Wasmtime
on ARM64 and 1.1 times faster on x86_64.

Region code is slower than whole-function code. With every wasm.fyi function forced into regions, one run
per module took 1.55 times as long (geomean). Regions do not inline calls or vectorize loops.

**No regression.** The machine code of every wasm.fyi module is byte-identical to `integrate/all`, so steady-state
speed is unchanged by construction: geomean 1.00, no workload slower. Only compilation can differ, and it costs under 1%:

| first compile in a process | geomean | total | modules over 3% |
|---|---:|---:|---:|
| ARM64, instructions retired, 1 thread, 150 modules | +0.87% | +0.21% | 8 |
| x86_64, time, 152 modules | +0.86% | +0.59% | 9 |

Compiling a module again in the same process costs -0.2% (ARM64) and +0.0% (x86_64), which fits the cost of
touching a larger work buffer for the first time. The modules over 3% are small ones; the largest difference on x86_64
is 55 us:

| ARM64, instructions | | x86_64, time | |
|---|---:|---|---:|
| `graphics/stb-perlin-terrain` | +7.0% | `text/zig-uri-parse` | +9.3% (591 us) |
| `crypto/xxhash-xxh64` | +6.6% | `calls/host-to-wasm` | +6.1% (98 us) |
| `text/moonbit-markdown-lexer` | +4.3% | `text/utf-as-encode` | +5.5% (890 us) |
| `graphics/as-raytracer-bvh` | +4.2% | `graphics/as-raytracer-bvh` | +5.4% (319 us) |
| `compute/as-bignum-u256` | +3.7% | `serialization/zig-base64-codec` | +5.2% (397 us) |
| `text/moonbit-csv-agg` | +3.6% | `calls/wasm-to-host` | +5.1% (108 us) |
| `graphics/zig-qoi-raster` | +3.3% | `crypto/xxhash-xxh64` | +4.5% (273 us) |
| `polybench/seidel-2d` | +3.1% | `text/moonbit-markdown-lexer` | +3.8% (267 us) |
| | | `graphics/stb-perlin-terrain` | +3.1% (331 us) |

## What is still interpreted or refused

* A function whose locals and operands need more than 65,535 slots. The validator admits 32,768 locals, so this takes a
  very deep operand stack or tens of thousands of `v128` locals.
* Exception and opcode shapes that `integrate/all` does not compile either. `--stats` names the reason.
* A module whose machine code exceeds the code buffer: the functions that do not fit, or the whole module, are
  interpreted.
* A host callback that calls back into an exported function with a wide signature interprets that one function; its
  callees stay native.

## Reproduce

```
export WASM_TOOLS=... WASMTIME=...
python3 tests/conformance/run_giant.py                       # three engines, 0 size fallbacks
CW_JIT_REGIONS=12 python3 tests/conformance/run_wasm3_spec.py
tests/bench/emulators/build.sh OUT SOURCES && out/clever-wasm run --stats OUT/rv32_giant.wasm
tools/prove_jit_laws.sh && tools/build_jit.sh --no-bench
```
