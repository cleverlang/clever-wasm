# No interpreter fallback because of size

Branch `fix/no-interp-large-fns`, based on 6f637ec. Issue cleverlang/clever-wasm#10.

Before, a function past any per-function table of the JIT ran in the interpreter, 10 to 80 times slower
than native code. Now its size is never a reason. On a stand-in for TinyARM's 435 KB CPU loop (one
function of 536 KB) the total run time went from **41.4 s to 0.75 s on x86_64**, and on a heavily loaded
ARM64 Mac from 46.8 s to between 1.1 and 1.5 s. TinyARM itself is not public and was not run.

## What was interpreted, and is not any more

| module | before | now |
|---|---|---|
| `yyjson-patch-merge-O0.wasm` | f42: 252,429 instructions, half of the module | 0 interpreted (212 native, 29 inlined) |
| `Micro.p1.wasm` (NetWasm) | f2153, f2155, f2161, f3750 | 0 interpreted (6,112 native, 252 inlined) |
| `DoomBench`, `MicroS0`, `MicroS1`, `GcWorkloads`, `AsyncPatterns`, `ComputeKernels` | not measured | 0 interpreted |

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
| 1,024 locals, 256 operands deep; 448 variables for the optimizer | the interpreter's value stack (16,384 slots) |
| `br_table` of 2,048 entries | tables of 8,192 entries, chained beyond that |
| 64 parameters, 8 results (slots) | passed in the interpreter's value-stack slots beyond that |
| types and v128 slots of the first 1,024 locals | all 4,096 the validator admits |
| 262,144 unlinked calls per module | calls beyond that go through a table slot |

`--stats` reports `native`, `inlined` (moved into the only caller) and `interpreted` separately, with the
reason and size of each interpreted function. `CW_JIT_REGIONS=N` (for tests) compiles every function in
regions of at most N instructions.

## Verification

Both targets, at the last commit that changes code:

| check | ARM64 (M5 Max) | x86_64 (EPYC 9B45) |
|---|---|---|
| 12 spec suites: normal, forced regions, regions of 3 instructions | pass, all three | pass, all three |
| 152 wasm.fyi modules (150 workloads and calls) against expected results: normal, regions of 4096, of 12 | 152 of 152, all three | 152 of 152, all three |
| generated code of those 152 modules against 6f637ec | byte-identical | byte-identical |
| 12 giant modules, JIT = interpreter = Wasmtime | 24 of 24 runs | 24 of 24 runs |
| random giants, `CW_JIT_THREADS=1`, JIT = interpreter | 720 runs, 0 differences | 1,920 runs, 0 differences |
| stress generator, huge functions and forced regions | 0 findings | 0 findings |

* The giants (`tests/conformance/giant_gen.py`, `run_giant.py`): a 3,200-case interpreter loop and the
  same as a decision tree (1.1 MB each), 3,000 locals, 700 v128 locals, 3,000 live operands, a
  `br_table` of 9,000 entries, 600,000 straight-line instructions, calls of every arity, signatures of up
  to 700 parameters and 600 results, exceptions, and traps.
* Laws: 33 files, 1,697 laws. `src/ir_region_laws.clvr` is new (15 laws): the work-buffer layout, the
  numbering of homes, long tables, stack steps, wide signatures. `ir_region_vector_slot` was removed with
  the code it described, and `ir_region_frame_homes` now covers far slots.
* `tools/build_jit.sh --no-bench --fuzz 600 --stress 160` (ARM64): ok in 2,046 s. 122,446 of 122,446 calls
  agree with the interpreter, 160 stress modules have 0 findings, and the safety check finds 0 trap sites,
  `unsafe` or heap use. In the full law sweep one law (`xjit_pow2_remu64_exact`, not changed here) hit the
  60 s solver limit on the loaded machine; it proved when run again.

The tests found these bugs of this branch, all fixed: the loader did not record types past local 1,024; a
12-bit compare immediate on tables of 4,096 entries; a call of 64 parameters and 8 results treated as a wide
one; host calls of wide functions bypassing the wide entry.

## Speed

Emulators in `tests/bench/emulators`, built like TinyARM (`wasm32-wasi`, `-O3`, `baseline+simd128`), each
running a bare-metal guest. The three RISC-V ones agree on the guest's checksum. Wasmtime is 51.0.2.
Total time in seconds, compilation included:

| x86_64 | before | now | interpreter | Wasmtime |
|---|---:|---:|---:|---:|
| `rv32_giant` (one 536 KB function) | 41.36 | **0.75** | 38.72 | 0.87 |
| `rv32ima` | 0.54 | 0.54 | 33.4 | 0.57 |
| `tinyemu` (RV64GC) | 0.81 | 0.88 | 60.9 | 0.99 |
| `z80` | 0.47 | 0.47 | 18.1 | 0.63 |

The `tinyemu` code is byte-identical before and now. In 14 alternating runs on a quiet core both took 0.522 s
at best, so the difference in its row is noise.

**The gap to Wasmtime.** On the giant function our generated code is slower, by 1.23 to 1.30 times on x86_64
and about 1.34 times on ARM64 (compilation excluded). The total is lower only because we compile it 1.5 to 6
times faster. TinyEMU, which has no large function, is 1.4 times slower than Wasmtime on ARM64 and faster on
x86_64. The machines were shared, so read the times to about 10%; the rows come from separate runs.

Region code is slower than whole-function code. With every wasm.fyi function forced into regions, one run
per module took 1.55 times as long (geomean). Regions do not inline calls or vectorize loops.

**No regression.** The machine code of all 152 wasm.fyi modules is byte-identical, so steady-state speed is
unchanged by construction: geomean 1.00, no workload slower. Compilation retires 0.23% more instructions
(geomean; 0.09% in total, ARM64). By wall clock on x86_64, three of four module groups are 0.3% to 0.9%
slower and the fourth read 12% faster, which is noise. Over 3% slower in that run, each by less than 0.25 ms:

| module | compile time | module | compile time |
|---|---:|---|---:|
| `calls/host-to-wasm` | +7.1% (75 us) | `polybench/symm` | +3.3% |
| `polybench/floyd-warshall` | +6.6% | `polybench/gemver` | +3.3% |
| `polybench/jacobi-1d` | +6.3% | `polybench/lu` | +3.2% |
| `polybench/trisolv` | +5.4% | `calls/wasm-to-host` | +3.5% (100 us) |
| `graphics/as-raytracer-bvh` | +4.7% | `serialization/zig-json-twitter-serialize` | +4.5% |
| `serialization/zig-base64-codec` | +4.0% | | |

## What is still interpreted or refused

* Functions with instructions the JIT does not have at this base (atomics, legacy `try`, GC, multi-memory).
  `--stats` names the reason. Size is not involved.
* A host callback that calls back into an exported function with a wide signature interprets that one
  function; its callees stay native.
* A module whose machine code exceeds the 128 MB buffer is interpreted as a whole.
* The loader refuses, on every tier, a function with more than 65,536 forward branches and a module with
  more than 65,536 `br_table` entries. `integrate/all` raises both.

**Merging with `integrate/all`** needs more than conflict resolution. It raises the value stack to 258,048
words and the call depth to 16,382, changes the stack-budget encoding, and its GC lowering refuses regions
(`src/jit_w3_gc.clvr`). Until regions learn those operations, a large function that uses them would fall
back. A trial merge had 36 conflicts in 13 files.

## Reproduce

```
export WASM_TOOLS=... WASMTIME=...
python3 tests/conformance/run_giant.py                       # three engines, 0 size fallbacks
CW_JIT_REGIONS=12 python3 tests/conformance/run_wasm3_spec.py
tests/bench/emulators/build.sh OUT SOURCES && out/clever-wasm run --stats OUT/rv32_giant.wasm
tools/prove_jit_laws.sh && tools/build_jit.sh --no-bench
```
