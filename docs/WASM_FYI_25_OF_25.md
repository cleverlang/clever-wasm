# wasm.fyi: 25 of 25 features, and what the runtime costs to start

clever-wasm passes an end-to-end probe for every feature in the wasm.fyi catalog that applies to a
runtime without a JavaScript engine: 25 of 27 (`js-string-builtins` and `jspi` need one). It also starts
faster and stays smaller than Wasmtime and Node.js:

| WASI P1 hello, linux/amd64 | clever-wasm | Wasmtime | Node.js (V8) |
| --- | ---: | ---: | ---: |
| Cold start | 0.68 ms | 4.39 ms (6.4×) | 29.00 ms (42×) |
| Peak RSS | 2.9 MiB | 22.6 MiB (7.7×) | 52.3 MiB (18×) |
| Stripped binary | 2.9 MiB | 45.9 MiB (16×) | 62.6 MiB (22×) |

The other side of the trade: 4 of the 25 features run only in the interpreter, and Wasmtime's baseline
compiler, Winch, compiles large modules about 2.7 times faster. Both are covered below.

## The 25 features

`tools/verify_wasm_fyi_25.py` assembles a small module or component per feature and runs it through
`out/clever-wasm`, once with `--jit` and once with `--interp`. It checks exact results, standard output
and exit status, including the trap a wrong program must get. A row passes only if every check does.

| Feature | darwin/arm64 | linux/amd64 | Runs as | What the probe does |
| --- | --- | --- | --- | --- |
| `mvp` | pass 20/20 | pass 20/20 | native | recursion, loops, memory, call_indirect, traps |
| `mutable-globals` | pass 6/6 | pass 6/6 | native | mutable global exported by one module, imported by another |
| `sign-extension` | pass 12/12 | pass 12/12 | native | i32/i64.extend{8,16,32}_s |
| `saturating-float-to-int` | pass 18/18 | pass 18/18 | native | all eight *.trunc_sat_* instructions |
| `multi-value` | pass 8/8 | pass 8/8 | native | multiple results, block parameters |
| `bulk-memory` | pass 14/14 | pass 14/14 | 9 of 10 functions | memory.{init,copy,fill}, data.drop, table.{init,copy}, elem.drop |
| `reference-types` | pass 18/18 | pass 18/18 | 4 of 9 functions | externref/funcref tables, table.{get,set,grow,size,fill}, two tables |
| `simd` | pass 14/14 | pass 14/14 | native | v128 memory, arithmetic, shuffle, lanes, v128 result |
| `relaxed-simd` | pass 14/14 | pass 14/14 | native | madd, swizzle, laneselect, dot products on implementation-independent inputs |
| `tail-call` | pass 6/6 | pass 6/6 | 1 of 4 functions | return_call / return_call_indirect far beyond any call stack |
| `extended-const` | pass 10/10 | pass 10/10 | native | arithmetic in global initializers and segment offsets |
| `multi-memory` | pass 12/12 | pass 12/12 | native | independent memories, cross-memory copy, per-memory bounds |
| `memory64` | pass 14/14 | pass 14/14 | native | i64 addresses, offsets and sizes; no 32-bit wrap-around |
| `wide-arithmetic` | pass 8/8 | pass 8/8 | native | i64.{add128,sub128,mul_wide_s,mul_wide_u} |
| `custom-page-sizes` | pass 18/18 | pass 18/18 | native | a memory of 1-byte pages with byte-exact bounds |
| `branch-hinting` | pass 6/6 | pass 6/6 | native | metadata.code.branch_hint on br_if and if; hints never change results |
| `exceptions` | pass 16/16 | pass 16/16 | interpreter | try_table, throw, throw_ref, exnref, tag payloads |
| `legacy-exceptions` | pass 10/10 | pass 10/10 | interpreter | try / catch / catch_all / rethrow / delegate |
| `threads` | pass 10/10 | pass 10/10 | native | shared memory and 0xFE atomics, one agent |
| `typed-function-references` | pass 12/12 | pass 12/12 | 3 of 8 functions | call_ref, return_call_ref, br_on_null, ref.as_non_null |
| `gc` | pass 22/22 | pass 22/22 | interpreter | structs, arrays, i31, subtyping, casts, collection under pressure |
| `stack-switching` | pass 14/14 | pass 14/14 | interpreter | cont.new, cont.bind, suspend, resume, resume_throw, switch |
| `wasi-p1` | pass 4/4 | pass 4/4 | native | stdout, stdin, arguments, environment, preopened files, exit status |
| `wasi-p2` | pass 4/4 | pass 4/4 | native | wasi:cli command: stdout, arguments, clocks, random, exit-with status |
| `component-model` | pass 8/8 | pass 8/8 | native | two linked components, UTF-8 to UTF-16 strings, lists, records, resources |

298 of 298 checks pass on both hosts. The "Runs as" column counts the probe functions compiled to
machine code by the darwin/arm64 build at `8d63c14` (after the stack compilers were retired and SIMD128,
relaxed SIMD and wide arithmetic moved into the SSA pipeline); the `multi-memory`, `memory64`,
`custom-page-sizes` and `threads` rows are from the native multi-memory / memory64 / atomics JIT
(docs/WASM3_JIT_MEM64_ATOMICS.md), 25/25 features and 298/298 checks on darwin/arm64. The same modules were run through other engines to check the probes themselves:

- **Wasmtime 48.0.11** agrees on all 144 checks it can run. It does not implement legacy exceptions.
- **V8** agrees on all 117 checks it can run (Node.js 26.15 on Linux, 24.14 on macOS).
- On linux/amd64 and darwin/arm64 the probes also pass with the host code under AddressSanitizer and UBSan.
- **linux/arm64** (Debian container) and **Android/Bionic arm64** (Termux container, so a Linux kernel and
  not a phone) pass 25/25 too.

### What "pass" does not mean

- **Runs as.** The JIT declines whole modules that use GC, exceptions or stack switching. They run
  correctly in the interpreter, which is 40 to 85 times slower than native code on the workloads below. Elsewhere the choice is per function: most tail calls, several
  reference and table instructions, and one of the bulk-memory probe functions are interpreted.
- **`threads`** is shared memory and the atomic instructions with a single agent. Nothing can start a second
  thread. The adapter manifest says `partial`.
- **`wasi-p2`** covers cli, io, clocks, random and filesystem. `wasi:sockets` links, but creating a socket fails,
  and there is no `wasi:http`. The manifest says `partial`.
- **`component-model`**: core modules inside a component may use Wasm 2.0, SIMD and wide arithmetic. GC,
  exceptions, memory64 and shared memories are refused there, and there is no async.
- **`legacy-exceptions`** cannot be mixed with `exnref` exceptions in one module.

## Cost

Measured on an AMD EPYC 9B45 (Zen 5), pinned to CPU 3, and an Apple M5 Max. Both machines were in use: load
average 6 to 9 on the 8-CPU Zen 5 host, about 6 on the Mac. Engines take turns launch by launch, so the load hits all of them,
but treat wall times as good to about 20%. Peak RSS barely moves between runs.

Versions: Wasmtime 48.0.11 command line with its cache off, Wasmtime 51.0.1 in the adapter table,
Node.js 26.15.0 on Linux and 24.14.1 on macOS. "Before" is this branch at `e8474e9`, ahead of the startup work.

### Binary size

| Stripped binary (MiB) | linux/amd64 | darwin/arm64 |
| --- | ---: | ---: |
| clever-wasm, before | 3.2 | 2.4 |
| clever-wasm | 2.9 | 1.4 |
| Wasmtime | 45.9 | not measured |
| Node.js (V8) | 62.6 | 89.1 |

Node.js is a whole JavaScript platform, and the Wasmtime command line does more than this one. A `wasmtime-min` build without any compiler is 2.1 MiB. It runs only precompiled modules. Given
the WASI hello compiled ahead of time, it took 1.16 ms and 6.4 MiB, against 0.51 ms and 2.9 MiB for
clever-wasm starting from the `.wasm` file in the same session.

### Whole process, linux/amd64

Median wall time in milliseconds, from `posix_spawn` to exit, reading and compiling included:

|  | clever-wasm, before | clever-wasm | clever-wasm --interp | Wasmtime (Cranelift) | Wasmtime (Winch) | Node.js (V8) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| empty module | 0.86 | 0.62 | 0.47 | 3.84 | 3.42 | 27.5 |
| hello, WASI P1 | 0.92 | 0.68 | 0.51 | 4.39 | 3.86 | 29.0 |
| hello, WASI P1 (C, printf) | 12.6 | 12.3 | 1.19 | 33.9 | 9.12 | 31.9 |
| hello, WASI P2 component | 1.44 | 1.22 | 0.81 | 6.80 | 6.20 | n/a |
| gemm (PolyBench) | 2.48 | 2.10 | 2.89 | 8.91 | 5.16 | 27.2 |
| regex-lite | 30.6 | 30.1 | 376 | 69.1 | 23.8 | 31.7 |
| wasmparser (700 KB module) | 183 | 183 | 81.6 | 469 | 55.9 | 177 |

Median peak RSS in MiB:

|  | clever-wasm, before | clever-wasm | clever-wasm --interp | Wasmtime (Cranelift) | Wasmtime (Winch) | Node.js (V8) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| empty module | 4.5 | 2.8 | 2.1 | 21.5 | 22.1 | 48.6 |
| hello, WASI P1 | 4.6 | 2.9 | 2.1 | 22.6 | 23.5 | 52.3 |
| hello, WASI P1 (C, printf) | 6.0 | 4.2 | 2.4 | 28.7 | 26.6 | 55.9 |
| hello, WASI P2 component | 5.6 | 3.7 | 2.2 | 24.9 | 25.8 | n/a |
| gemm (PolyBench) | 5.6 | 3.8 | 2.3 | 24.6 | 25.0 | 51.3 |
| regex-lite | 6.8 | 4.9 | 2.8 | 27.5 | 25.3 | 55.2 |
| wasmparser (700 KB module) | 13.5 | 11.7 | 7.6 | 86.4 | 36.7 | 105.7 |

### Whole process, darwin/arm64

Median wall time in milliseconds. Starting `/usr/bin/true` takes 1.5 to 2 ms here, so most of the short rows is macOS:

|  | clever-wasm, before | clever-wasm | clever-wasm --interp | Node.js (V8) |
| --- | ---: | ---: | ---: | ---: |
| empty module | 1.96 | 1.89 | 1.79 | 21.8 |
| hello, WASI P1 | 1.96 | 1.84 | 1.81 | 23.0 |
| hello, WASI P1 (C, printf) | 7.05 | 7.10 | 2.17 | 24.1 |
| hello, WASI P2 component | 2.21 | 2.20 | 1.97 | n/a |
| gemm (PolyBench) | 2.89 | 2.78 | 2.83 | 23.7 |
| regex-lite | 26.5 | 26.5 | 271 | 30.2 |
| wasmparser (700 KB module) | 114 | 117 | 62.5 | 159 |

Median peak RSS in MiB:

|  | clever-wasm, before | clever-wasm | clever-wasm --interp | Node.js (V8) |
| --- | ---: | ---: | ---: | ---: |
| empty module | 3.3 | 3.3 | 2.8 | 43.0 |
| hello, WASI P1 | 3.5 | 3.5 | 2.9 | 46.5 |
| hello, WASI P1 (C, printf) | 5.1 | 4.9 | 3.3 | 47.6 |
| hello, WASI P2 component | 4.6 | 4.6 | 3.2 | n/a |
| gemm (PolyBench) | 4.6 | 4.5 | 3.1 | 44.7 |
| regex-lite | 5.7 | 5.6 | 3.7 | 48.8 |
| wasmparser (700 KB module) | 12.2 | 12.1 | 8.4 | 138.0 |

### Engine calls only

Milliseconds inside the engine, timed by the wasm.fyi adapters, one fresh process per sample, one compiler thread.
V8 by default compiles lazily: its compile column is validation, and the first call pays for the code. The
last column compiles everything up front with the optimizing compiler, as clever-wasm and Cranelift do.

linux/amd64:

|  | clever-wasm | clever-wasm interp | Wasmtime Cranelift | Wasmtime Winch | V8 default | V8 Turboshaft, eager |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| gemm (PolyBench), compile | 1.04 | 0.20 | 3.26 | 1.66 | 0.23 | 9.12 |
| gemm (PolyBench), instantiate | 0.019 | 0.015 | 0.018 | 0.025 | 0.054 | 0.063 |
| gemm (PolyBench), first call | 0.029 | 1.13 | 0.026 | 0.074 | 0.34 | 0.079 |
| regex-lite, compile | 24.5 | 1.29 | 57.5 | 12.7 | 0.70 | 110 |
| regex-lite, instantiate | 0.095 | 0.11 | 0.036 | 0.052 | 0.078 | 0.092 |
| regex-lite, first call | 4.72 | 387 | 5.94 | 23.2 | 16.6 | 6.57 |
| wasmparser (700 KB module), compile | 181 | 12.3 | 711 | 68.3 | 3.60 | 813 |
| wasmparser (700 KB module), instantiate | 0.71 | 0.64 | 0.059 | 0.057 | 0.094 | 0.12 |
| wasmparser (700 KB module), first call | 0.88 | 73.8 | 1.70 | 4.34 | 25.7 | 1.31 |

darwin/arm64:

|  | clever-wasm | clever-wasm interp | V8 default | V8 Turboshaft, eager |
| --- | ---: | ---: | ---: | ---: |
| gemm (PolyBench), compile | 0.99 | 0.12 | 0.13 | 5.12 |
| gemm (PolyBench), instantiate | 0.029 | 0.028 | 0.049 | 0.051 |
| gemm (PolyBench), first call | 0.021 | 0.84 | 0.17 | 0.023 |
| regex-lite, compile | 19.1 | 0.95 | 0.23 | 61.5 |
| regex-lite, instantiate | 0.078 | 0.067 | 0.056 | 0.065 |
| regex-lite, first call | 4.33 | 267 | 7.15 | 3.91 |
| wasmparser (700 KB module), compile | 108 | 9.03 | 0.66 | 466 |
| wasmparser (700 KB module), instantiate | 0.34 | 0.32 | 0.061 | 0.073 |
| wasmparser (700 KB module), first call | 0.77 | 50.1 | 9.13 | 0.91 |

Where clever-wasm is behind:

- **Winch** compiles wasmparser in 68 ms against 181 ms, and its code then runs the first call five times slower.
- **Instantiation of large modules**: 0.71 ms against 0.06 ms for wasmparser. Each instance gets its own copy of
  4 MB of decoded bytecode, the interpreter's fallback.
- **Regex-lite and wasmparser with `--interp`** show what a module the JIT declines would pay.

## What changed to get here

| Change | Effect |
| --- | --- |
| Link a static PIE on Linux | About a third off cold start and 1.6 MiB less RSS: no dynamic loader, and only the parts of libc in use |
| Drop unreferenced sections, build the JIT compiler unit with `-Os` | Linux binary 3.2 to 2.9 MiB although it now contains libc; macOS 2.4 to 1.4 MiB; 1% more compile time |
| Validate once less | The command line validated every module right before the loader did the same. No measurable gain: compiling dominates |
| Adapter: copy non-zero pages from the instance that compile loaded | Instantiation 5 times faster than the previous adapter on the same engine |

On macOS only the size changed measurably: the system has no static executables.

The audit found no large eager allocation in `clever_wasm_cli.c`, `wasi_p1.c`, `wasi_p2.c` or
`component_host.c`. The interpreter workspace, linear memory and code buffer were already `mmap` reservations
that cost nothing until touched, so there was no `calloc` to replace. The largest remaining block of private
memory is 864 KiB of C stack, touched while loading and compiling. It comes from the stack frames of the
generated code, not from the hosts, and was left alone here.

**Compile time is worse than it was.** On this branch wasmparser takes about 135 ms to compile on the M5 Max. An
adapter built earlier the same day from another revision takes 76 ms, and its source rebuilt against this
branch takes 135 ms. The difference is in the compiler sources, which this work did not touch. It needs its own look.

## Reproduce

```sh
export CLEVER_BIN=/path/to/clever        # CleverLang 0.3.2
tools/build_cli.sh --asan                # Linux x86_64: first emit out/jit_x86_64 with --emit-x86 on the CleverLang host
tools/verify_wasm_fyi_25.py --wasmtime "$(which wasmtime)" --node "$(which node)"
tools/footprint.py --wasmtime "$(which wasmtime)" --node "$(which node)" \
    --corpora /path/to/wasm.fyi/corpora --cpu 3 --adapter "clever-wasm=adapters/wasm-fyi/bin/wasmfyi-clever-wasm"
```

The adapter itself is in `adapters/wasm-fyi/`. Built from its own package it returns the expected checksum on all
152 corpus workloads on darwin/arm64, linux/amd64, linux/arm64 and Android. The wasm.fyi corpus has no CoreMark, so
PolyBench gemm stands in as the compute workload.
