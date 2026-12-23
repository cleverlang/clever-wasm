# The same native code on every run

The JIT's result is a function of the module and the CPU features: which functions are native, which moved into their
callers, and the code of each. The number of compile threads and timing only decide where a function is placed. The
interpreter's speed no longer depends on where the linker puts it.

Before, `DoomBench.p1` had 777 or 779 native functions and `AsyncPatterns.p1` between 335 and 337, all 9 NetWasm
modules and 28 of the 150 wasm.fyi workloads differed between 1, 4 and 8 threads, and one thread gave a third result.

## 1. Why it varied

It was not a data race: ThreadSanitizer finds none. The *order* leaked into the code. Functions compile in waves, and in
a wave each thread compiled against its own work arena, which also held whatever that thread had compiled earlier in the
same wave. Two things are read from there:

- **Callee summaries.** A native leaf publishes which registers and globals it changes. A function whose calls were all
  inlined becomes a leaf in the middle of a wave, so only callers that the same thread compiled later saw its summary.
- **Moved and pending bits.** A function with one call site moves into its caller and gets no code of its own, unless an
  emitted call needs it. Whether its turn came before or after its caller's depended on the thread.

Two smaller causes depended on where a function was placed:

- `call_indirect` and the exception stub reached the function table by `ADR`, or by three instructions if it was far.
- A function that met the end of its thread's code segment could leave its bits behind, or keep an interpreter entry.

## 2. What fixes it

**Waves are planned, not discovered** (`spPlan`, `src/ir_specialize.clvr`). At the barrier before a wave, one thread
decides from the results of earlier waves which functions it compiles. Nothing a function does is visible to another one
of the same wave.

| Wave | Functions |
| --- | --- |
| 0, 1 | bodies that can lose all their calls to inlining, by call height; only these publish summaries |
| 2 | all others, except those with a single call site |
| 3 to 6 | those, once their caller is done and did not absorb them, or if an emitted call needs them |
| 7 | whatever is left; moved functions get their interpreter entry |

A function of wave 1 calls only bodies of wave 0, so it finds every summary. More heights are not worth a barrier: the
second changes 54 of the 9283 functions in the workloads, the third and fourth together one.

**Placement does not show.** The function table starts a 4 KiB page, so one `ADRP` reaches it from everywhere
(`jSharedAddr`). A function that meets the end of its segment is rolled back without trace and compiled again with more
space.

**The serial build defines the result.** The parallel one reproduces it or gives way to it, for example when memory runs
out. Every module gets the same 128 MiB reservation of address space, and the list of calls to bind has room for
4,194,304, so neither limit is met on one thread count but not on another.

Laws: `sp_wave_order`, `sp_last_wave_total`, `sp_summaries_settled`, `jit_enc_adrp_shared`, `cve_115889_capacities_fit`.
They cover the rules and the encoding. That two builds agree is tested, not proven.

**Not covered:** `CW_JIT_LAZY` compiles a function at its first call, so its code depends on the order of calls by
design. x86_64 compiles on one thread and never had the problem.

## 3. Placement

**ARM64 function entries: no change.** They already start on 128 bytes, the cache line. Moving all entries 16, 52, 64 or
96 bytes off it changed single workloads by up to 10% in single runs, in both directions and not repeatably. There is
nothing systematic to gain from more. x86_64 functions start on a cache line since `7a32fff`.

**Interpreter: pinned** in `tools/build_cli.sh`, `tools/build_jit_bin.sh`, `tools/build_jit_x86_64.sh` and
`adapters/wasm-fyi/build.sh`. Functions of the interpreter start on 64 bytes. On x86_64 the blocks that are only jumped
to, the opcode handlers, also start on 32 bytes (`-align-all-nofallthru-blocks=5`, with GCC `-falign-jumps=32`).

Difference between the slowest and the fastest position when the interpreter moves in the link:

| | before | now |
| --- | ---: | ---: |
| Zen 5, offsets 0 to 48: `heatshrink-stream` | 15.5% | 3.1% |
| Zen 5: `lz4-compress-text` | 19.2% | 3.0% |
| Zen 5: `moonbit-bytecode-vm` | 19.1% | 5.4% |
| Apple M5, offsets 0 to 64, cycles: `heatshrink-stream` | 7.9% | 5.4% |
| Apple M5, cycles: `moonbit-nbody-sim` | 9.9% | 1.8% |

On Zen 5 the pinned position is also as fast as the best old one. Aligning only the functions is as stable but 8%
slower, because it fixes the dispatch loop at a mediocre offset. The cost is 107 KB of x86_64 code. The GCC flags were
only checked to compile, not timed.

## 4. The test

`tests/conformance/run_jit_determinism.py` compiles each module again and again with 1, 4 and 8 threads.
`jit_determinism.c` compares the native set and a hash of each function. Branches and addresses that leave a function
count by what they refer to, so placement does not matter; on x86_64 the whole image is compared byte for byte.

| | modules | compilations each | before | now |
| --- | ---: | ---: | ---: | ---: |
| generated call webs (`callweb_gen.py`) | 3 | 30 | 3 differ | equal |
| recorded regressions, threads forced | 12 | 30 | 2 differ | equal |
| wasm.fyi workloads | 150 | 30 | 28 differ | equal |
| NetWasm | 9 | 30 | 9 differ | equal |

The gate (`tools/build_jit.sh`) runs the first two rows in full, in seconds, and the corpora with 3 repetitions where
they exist, in under a minute. The call webs need no corpus and reproduce the original symptom: 958 native functions
instead of 941.

## 5. Cost

Baseline: `b90176f` on `integrate/all`, whose sources this branch starts from. Local `main` was still `6f637ec`, which
lacks that work, so nothing here compares with `main` directly.

**Steady state**, all 152 public workloads, ABBA with the minimum of interleaved batches. Every result is correct on both
hosts.

| | geomean | workloads more than 3% slower |
| --- | ---: | --- |
| ARM64, time | 1.0004 | 6 in one pass, none confirmed |
| ARM64, retired instructions | 0.996 | none confirmed |
| x86_64 | same machine code, byte for byte, in all 152 modules | none |

The six were `moonbit-bst-map` 1.032, `httparse-request-batch` 1.034, `tinygo-csv-parse` 1.038, `moonbit-bytecode-vm`
1.041, `utf-as-decode` 1.049 and `postcard-rpc-codec` 1.069. Measured again in CPU cycles they gave 1.005, 1.023, 0.990,
0.946, 0.984 and 0.944. The Mac was busy with other work (load 20 to 120 on 18 cores), so a single ratio there is good
to about 5%.

**Interpreter**, shipped x86_64 adapter, 9 workloads: 0.88 of the time before. The old build happened to sit at a slow
offset.

**Compile time**

| | new / before |
| --- | ---: |
| x86_64, CPU time, 150 workloads | 0.999 |
| ARM64, one thread, instructions, 150 workloads | 0.992 |
| ARM64, 4 and 8 threads | **pending** |

**Pending: compile time with 4 and 8 threads.** The Mac had a load of 100 to 130 from other work when the final version
was ready, and then every barrier waits for threads that are not scheduled, so a ratio says nothing. With 3 threads the
version before the last commit took 1.02 times as long as the baseline (6 modules). It had a tendency to be slower with
8 threads under load, which is why a barrier now waits only for the threads that joined; whether that is enough is not
measured. On a quiet machine: `out/jit_determinism --threads 8 --reps 1 --time MODULE...`, alternating with a build of
the baseline. The baseline needs `jit_determinism.c` copied into it, and one process per thread count.

A module also pays a fixed 10 to 20 us for the plan and the page alignment, which shows only where the whole compilation
takes less than half a millisecond.

The native counts of one thread fell slightly (`DoomBench.p1` 784 to 783, `Micro.p1` 6020 to 6013, counting import
stubs). Functions with one call site no longer get a body of their own before a caller that then absorbs them.

## 6. Verification

Everything on ARM64 ran on the final build (`5d6842e`). The x86_64 runs came before that commit, which only touches
`jit/jit_host.c`, a file the x86_64 host does not contain.

| | ARM64 | x86_64 (Zen 5) |
| --- | --- | --- |
| JIT against interpreter, calls | 124,931, 0 disagreements | 133,457, 0 disagreements |
| loop differential, calls | | 142,768, 0 disagreements |
| stress suite (serial, parallel, lazy, fast) | 400 modules, 171,012 calls, 0 findings | |
| recorded regressions, both tiers | 5610 calls, 0 failures | 5610 calls, 0 failures |
| Wasm 3.0 spec suites, all 11 | 0 failures, 0 unconverted files | 0 failures, 0 unconverted files |
| public workloads with the expected result | 152 of 152 | 152 of 152 |
| determinism: call webs, regressions, NetWasm | equal, 30 compilations each | |
| determinism: 150 workloads | equal, 9 compilations each (30 before the last commit) | equal, 4 each |
| no traps, `unsafe` or heap (`jit_gate.py safety`) | ok | same run |

The stress suite left out its `smith` generator, whose tool is not installed here.

**Laws:** all 1763 in 35 files are proven, none vacuous, and the receipts (`src/*.proofs.json`) are from the final
sources. On the busy Mac three laws failed at first. `clever prove` stops the SAT solver after a fixed 60 s, and
`w3m_slot_access_in_mem` needed 135 s. It was repeated with the same solver and a limit of 600 s, through
`CLEVER_CADICAL`. `xjit_pow2_remu64_exact`, which also timed out, and one law of `jit_laws` passed when repeated. The kernel
checked every certificate.

**Not done:** the full gate, `tools/build_jit.sh`, has not run from start to end on this branch. Its build, safety, proof
and test stages ran one by one; its benchmarks did not run. Compile time with 4 and 8 threads is pending (section 5).
