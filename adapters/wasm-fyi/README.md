# clever-wasm adapter for wasm.fyi

Connects [clever-wasm](https://github.com/cleverlang/clever-wasm) to the `wasmfyi` harness over
[adapter protocol v1](https://github.com/wasm-fyi/wasm.fyi/blob/main/adapters/PROTOCOL.md).

| File | |
| --- | --- |
| `adapter.json` | Manifest: platforms, backends, the 27 catalog features |
| `adapter.c` | The adapter, one file for AArch64 and x86_64 |
| `build.sh` | Builds `bin/wasmfyi-clever-wasm` |
| `vendor.sh` | Maintainers: assembles a self-contained copy for upstream |

## Add it to wasm.fyi

From a clever-wasm checkout, with a CleverLang 0.3.2 compiler:

```sh
CLEVER_BIN=/path/to/clever adapters/wasm-fyi/vendor.sh /path/to/wasm.fyi/adapters/clever-wasm
```

The result needs only bash and a C compiler (clang recommended). `vendor/` holds the C that CleverLang
emitted for both CPUs and the C host runtime: 45 MB, 7 MB compressed. To keep it out of the wasm.fyi
repository, leave `vendor/` out and point `CLEVER_WASM_DIR` at a checkout that has the generated C, or
set `CLEVER_BIN` as well to generate it.

```sh
wasmfyi adapters build clever-wasm      # about 30 s
wasmfyi run -e clever-wasm-jit,clever-wasm-interp
```

## Backends

- **`clever-wasm-jit`** (default) compiles the whole module to AArch64 or x86_64 code.
- **`clever-wasm-interp`** runs the same module in the bytecode interpreter and maps no executable memory.

The JIT compiles Wasm 3.0 modules too: SIMD, exceptions (docs/WASM3_JIT_EH.md), tail calls, typed references
and every table (docs/WASM3_JIT_CALLS_TABLES.md), atomics, memory64 and multiple memories
(docs/WASM3_JIT_MEM64_ATOMICS.md), GC and stack switching (docs/WASM3_JIT_GC_CONT.md). It declines only modules
whose function types declare a supertype; those run in the interpreter on either backend. Functions with a
legacy `try` stay interpreted. The `compile` response says which
happened: `"tier":"jit"` or `"tier":"interpreter"`. Every module in the current corpus compiles.

Inside a compiled module the choice is per function. Tail calls, typed function references and the
instructions of every table run natively (docs/WASM3_JIT_CALLS_TABLES.md); a function the JIT cannot compile,
for example one whose signature exceeds its argument limits, runs in the interpreter.

## What is timed

- `compile`: decode, validate, load and compile, on one thread. The file is read first.
- `instantiate`: reserve the address space, then copy the non-zero pages of the freshly loaded state. Modules
  with a start function, several memories, a 64-bit memory or 1-byte pages are loaded again instead.
- `call`: the engine's prepared call, `repeat` times per sample.

Each instance reserves 8 GiB of address space for guard-page bounds checks and can grow to 4 GiB. `rss_bytes`
counts only touched pages, so virtual size is large and means nothing.

## Features

25 of the 27 catalog features are implemented and on by default; `js-string-builtins` and `jspi` need a
JavaScript engine (`na`). Two of the 25 are declared `partial`:

- `threads`: shared memories and every atomic instruction, but one agent. Nothing can start a second thread.
- `wasi-p2`: `wasi:sockets` links, but creating a socket fails. There is no `wasi:http`.

WASI and components run in the command-line runner (`clever-wasm run`), because protocol v1 has no imports for
them. `tools/verify_wasm_fyi_25.py` in the clever-wasm repository checks all 25 end to end through that runner;
`docs/WASM_FYI_25_OF_25.md` has the results and the memory, startup and size measurements.
