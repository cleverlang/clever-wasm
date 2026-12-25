# Correctness on private real-program corpora

wasm.fyi's private corpus failed 7 of 150 modules on the JIT and 3 of 150 on the interpreter, where V8, Wasmtime,
Wasmer, WAMR and wasm3 pass all of them. The corpus itself was not available and was not queried. The causes below
were found with 651 real programs, Csmith programs and hand-written limit tests, and each is fixed in general.

| Cause | Tiers | Fix |
| --- | --- | --- |
| A compare read a register that nothing had written | ARM64 JIT | `63e1ebb` |
| NaN bits were canonicalised | all | `ebbc1b0` |
| Modules and recursion beyond small fixed limits were refused | all | `2ee1966` |

Two more were found on the way: an x86_64 marker value that is also a valid displacement (`1b54de0`; it sent correct
functions to the interpreter), and 32-bit loads of globals beyond index 1888, which the old limit of 512 globals had
kept out of reach (`2ee1966`).

## 1. The compare miscompile

`(x << k) >>s k`, how MVP code sign-extends, becomes one `SBFX`, and the inner shift is marked fused: it gets no
register. `irFuseCompareShifts` then folded the outer shift into the compare as a shifted operand, so the compare read
the inner one. Its location was the unassigned spill slot, whose number also means "first rematerialised instruction",
so the compare used an unrelated value without any error.

- **Guard.** A shift is folded into a compare only if neither it nor its operand is already fused (`irCmpShiftFree`).
  The whole chain cannot be fused: `SUBS` applies one shift and the extension needs two. A law states this.
- **Defence in depth.** `irLocOf` is the only place that turns an allocation word into a location, in both backends.
  A fused, dead or unassigned node gets a marker that every move, copy and memory operand refuses, which fails the
  function at compile time and leaves it to the interpreter. Compile-time cost: geomean 1.00004 in instructions.
- 291 of 90,140 functions in 805 modules compile differently from before, and none changed tier.
- x86_64 has its own fusion pass, which never did this.

## 2. NaN bits

Both tiers now return the NaN that the host's instructions return, as Wasmtime and V8 do: an operand's payload
survives, and a new NaN is the host's default (positive on ARM64, negative on x86_64). The interpreter computes the same
bits (`src/nan_ops.clvr`), so the tiers still agree on each host. `nan/descent.c` gives 2733063271 on ARM64, as native
code, V8 and Wasmtime do; it was 4214298855. All 205 exports of the NaN repros match Wasmtime on both hosts.

## 3. Limits

| | before | now |
| --- | ---: | ---: |
| types / globals / exports / element segments | 512 each | 4096 / 3040 / 8192 / 4096 |
| locals, operand stack of a function | 4096, 8192 | 32768, 32768 |
| entries of table 0 | 16384 | 65536 |
| `br_table` words of a module | 65536 | 262144 |
| pending forward branches | 65536 | no limit |
| call depth | 1024 | 16382 |
| value slots | 16384 | 258048 |

Frames that fit before the call stack is exhausted, by live i64 locals:

| | 0 | 4 | 16 | 64 |
| --- | ---: | ---: | ---: | ---: |
| clever-wasm, before | 1024 | 1024 | under 1000 | under 500 |
| clever-wasm, now (tested depths) | 16381 | 16381 | 12000 | 2000 |
| Wasmtime 51 | 16350 | 16350 | 16350 | 1221 |
| V8 | 15422 | 10250 | 5125 | 1075 |

With 16 live locals Wasmtime still goes deeper than clever-wasm, which runs out of value slots between 12,000 and 16,000
frames.

The depth can now exceed the host's stack, so the native stack has a limit of its own. The check in each prologue is
unchanged; the exact check behind it, out of line, also compares SP with the limit and sends the call to the interpreter.
`tests/conformance/stack_limits.c` runs deep and endless recursion on threads with 8 MiB to 128 KiB of stack: 616
calls on each architecture, all correct or a clean trap. On a small stack the JIT may trap earlier than on a large one.

For embedders: `vmBuf` must have at least 712,224 words (5.7 MB; it was 167,968). It is address space, and a small module
touches as many pages as before. Loading needs less native stack: 800 KB is enough, where main crashed.

## 4. Verification

| Check | ARM64 (M5 Max) | x86_64 (EPYC 9B45) |
| --- | --- | --- |
| `run_regressions.py`: 12 modules, both tiers | 5,610 calls, 0 failed | 5,610 calls, 0 failed |
| JIT against interpreter, adversarial cases | 72,173 agree | 72,173 agree |
| operator matrix | 48,664 agree | 48,664 agree |
| spec suites (12), both tiers | 0 failures, 0 differences | 0 failures, 0 differences |
| `wasm-tools smith`, `CW_JIT_THREADS=1`, 20,000 modules | 0 findings | 0 findings |
| the same with raw NaNs, 10,000 modules | 0 findings | 0 findings |
| public wasm.fyi workloads, results as published | 152 of 152 | 152 of 152 |
| limit repros | see "Left over" | the same |
| WASI Preview 1, Preview 2 and components | 72 of 72, 258 of 258 | not run |

- Laws: all 32 law modules prove. The gate checks 11 of them for vacuity; the other six that this branch changed were
  checked separately.
- JIT gate (`tools/build_jit.sh`, ARM64): passes at `94a5960` in one run, without its benchmark stage (section 5
  replaces it): 436 laws proven and none vacuous, 128,931 differential calls agree, 800 stress modules with 271,985 calls give 0 findings.
- Real programs (`diff.py`, 822 modules; JIT, interpreter, V8, Wasmtime; ARM64): no wrong result.
  - 585 agree on every engine; 79 (`mini/`, fragments) export nothing to call.
  - 150 import WASI functions that `diff.py` gives only to Wasmtime. They were run with those imports replaced by
    trapping stubs, on the JIT only and on x86_64 only: 145 return what Wasmtime returns for the original. The other
    five (`floyd-warshall`) exceed 600 s of CPU time in both engines.
  - The other 8 do not test an engine here: three `fmtlib` builds that end in none of the engines, `toojpeg-encode-O0`,
    whose `_initialize` traps in Wasmtime and in the JIT alike, two modules that want arguments, and two that want
    host functions nobody supplies.
- Not run: the Linux-kernel suite (`test_unkernel.py`). It needs an `unkernel.wasm`, which this machine does not have.
  `unkernel_host.c`, whose fibers now report their stack bounds, was built but not exercised.

## 5. Speed against main (`6f637ec`)

The 152 public workloads, persistent processes, alternating small batches, best sample of each. Ratios below 1 are faster.

| | geomean | more than 3% slower |
| --- | ---: | --- |
| ARM64 calls | 1.0005 | none that repeats |
| ARM64 load + compile | 0.932 (instructions 1.0025) | none that repeats |
| x86_64 calls | 0.973 | `text/md4c-markdown-html`, 1.05 |
| x86_64 load + compile | 0.990 | none that repeats |

The Mac was shared and heavily loaded (load 25 to 90), so its times carry several percent of noise; the instruction
counts do not. Everything that was over 3% in the first pass was measured again against a second copy of main.

- **`as-sha256-merkle`, ARM64 compile.** Wall time gave 1.01 to 1.06 in five runs. In CPU cycles, load and compile take
  0.994 of main's; the rest of the difference is the adapter's snapshot and teardown, which are not part of the timed
  section.
- **`md4c-markdown-html`, x86_64 calls: 1.04 to 1.05, and it stays.** Code placement: main happens to have the best of
  the four 16-byte offsets within a cache line. Main's own code is 2 to 6% slower at the other three, and this branch equals main
  at that same offset (0.99). `md4c-gfm-tables` is at 1.03 for the same reason.
- **Placement on x86_64.** The first version of this branch ran `zig-csv-columnar` up to 30% and `zig-sparse-cg` 16%
  slower with fewer instructions in their loops. Main does the same if its functions start 16 bytes further into a cache line
  (`zig-csv-columnar` 1.28). Functions now start on a cache line (`7a32fff`), which removes both.
- The adapter's snapshot of a loaded module asks the kernel once per 256 pages (`c2c088e`). This is outside the timed part.

## 6. Left over

- Modules with 32,768 or more functions, or a first table of more than 65,536 entries, are still refused, as is a
  `br_table` with more than 65,535 targets. Wasmtime refuses the last kind too.
- A module that imports a table or a global is refused when compiled (status 24), as on main, instead of when instantiated
  without them. One real program does (`wren_try.wasm`).
- A local without a default value (a non-null reference) must be among the first 4096 locals of its function.
- The AOT-C backend keeps canonical NaNs and its own smaller limits. (`dist/` was regenerated for v0.2.0.)

## 7. The same bug in `lib/ssa`

`lib/ssa/src/ir_regalloc.clvr:97` of the monorepo has the code of section 1 unchanged. This patch was **not applied**;
`git apply --check` accepts it at `9b623246`. The defence in depth (`irLocOf` and its users in `63e1ebb`) is a separate,
larger change there.

```diff
--- a/lib/ssa/src/ir_regalloc.clvr
+++ b/lib/ssa/src/ir_regalloc.clvr
@@ -80,6 +80,12 @@
   val k = irBinKind(w, v)
   irOp(w, v) == IR_BINOP && !irFp(w, v) && k >= 10u64 && k <= 12u64 && irOp(w, irB(w, v)) == IR_CONST
 }
+
+// A shift that already absorbed its own input has no register to offer:
+// (x << c1) >>s c2 is one SBFX, and its inner shl was fused and never gets a
+// home. SUBS takes one shift, not two, so such a compare reads the SBFX.
+inline fun irCmpShiftFree(w: &Slice<U32>, v: U64): Bool =
+  !irFused(w, v) && irCmpShift(w, v) && !irFused(w, irA(w, v))
 
 // Only compares that reach irCompare directly qualify: unfused ones, a
 // select condition fused later, or the block's branch condition. A chain
@@ -94,8 +100,8 @@
       val a = irA(w, i)
       val z = irB(w, i)
       if (irOp(w, a) != IR_CONST && irOp(w, z) != IR_CONST && a != z) {
-        if (irSingle(w, b, z) && !irFused(w, z) && irCmpShift(w, z)) { irMarkFused(w, z) }
-        else if (irSingle(w, b, a) && !irFused(w, a) && irCmpShift(w, a)) { irMarkFused(w, a) }
+        if (irSingle(w, b, z) && irCmpShiftFree(w, z)) { irMarkFused(w, z) }
+        else if (irSingle(w, b, a) && irCmpShiftFree(w, a)) { irMarkFused(w, a) }
       }
     }
     i = irNext(w, i)
```

## 8. Reproduce

```sh
adapters/wasm-fyi/build.sh
python3 tests/conformance/run_regressions.py                    # both tiers, either architecture
CW_JIT_THREADS=1 python3 tools/wasm_smith_fuzz.py --count 20000
CW_JIT_THREADS=1 python3 tools/wasm_smith_fuzz.py --count 10000 --raw-nans
python3 tests/conformance/run_wasm3_spec.py
tools/build_jit.sh                                              # ARM64 gate
```

`tests/conformance/stack_limits.c` has its build command in its first comment. `limits_gen.py` and `nan_gen.py` write the
generated regression modules.
