# Wasm conformance on Apple M5 Max

On December 8, 2026, all eight engine configurations agreed with the Rust reference calculations on **10,240 distinct generated modules**. Across 81,920 module instantiations, 236,656 calls returned the expected i32 bits and 9,104 raised the expected integer division-by-zero trap. The sweep completed in 6.07 seconds on arm64 macOS with Rust 1.100.1, excluding the Cargo build.

Four additional feature examples produced 28 matching values and four loader rejections. All four rejections came from clever-wasm. The feature table below gives the individual results.

## Generated corpus

Each module exports `run(i32) -> i32`. The runner instantiates it once per configuration and makes three calls on that instance. Every module has an independent host calculation for each expected return value or trap. The runner checks the exact module bytes for duplicates before execution. This run encountered zero duplicates.

| Family | Modules | Property checked |
|---|---:|---|
| Integer rotate | 1,138 | Wrapping addition followed by a left rotate, with counts from 0 through 40 |
| Unsigned division | 1,138 | Unsigned quotient, division by zero, and two subsequent calls on the same instance |
| Little-endian memory | 1,138 | Store a word at an in-bounds shifted address and load a selected byte |
| Branch table | 1,138 | Select each of two labels and the default on every module |
| Local and select | 1,138 | Store an intermediate in a local and select the sum or difference |
| Multi-value block | 1,138 | Preserve the order of two block results consumed by subtraction |
| Signed widening | 1,138 | Sign-extend the low byte, widen to i64, multiply and wrap to i32 |
| wasm-smith integer global | 1,137 | Read a generated i32 or i64 initializer through a wasm-encoder accessor |
| wasm-smith local copies | 1,137 | Execute whole, unmodified wasm-smith modules with generated local and global operations |

The first seven families vary constants within fixed instruction templates. The eighth combines a wasm-smith global section with a typed accessor. The ninth uses wasm-smith to generate the function body and module. Its host model tracks the operand stack, locals, and mutable globals across the three calls. The corpus covers bounded, terminating programs with ordinary in-bounds memory access and short control flow.

## Execution matrix

Each row completed all 10,240 modules with 29,582 matching values, 1,138 matching traps, zero wrong results, and zero setup errors.

| Configuration | Execution settings |
|---|---|
| `clever-interp` | Repository `dist/clever_wasm.c`, built with the Rust `cc` crate at `-O3`, with interpreter fuel enabled |
| `wasmi` | wasmi 2.0.5 interpreter with the SIMD crate feature enabled |
| `default` | Wasmtime 51.0.1, native Cranelift, speed optimization |
| `portable_checks` | Speed optimization, signal-based traps disabled, memory guard and reservation both zero |
| `speed_and_size` | Speed-and-size optimization, signal-based traps disabled |
| `opt_none` | Native Cranelift with optimization disabled |
| `nan_canon_mem64` | Speed optimization with NaN canonicalization and memory64 enabled |
| `pulley` | Wasmtime targeting the Pulley64 interpreter |

## Additional feature examples

Each of these four fixed modules ran through the same eight configurations. Rejections occurred during loading, before an export could be called.

| Example | Expected result | clever-wasm | wasmi | Wasmtime |
|---|---:|---|---|---|
| f32 square root of −1, NaN sign bit masked | `0x7fc00000` | Load status 24, unsupported runtime instruction | Matched | 6/6 matched |
| memory64 store and load at address 16 | 37 | Load status 111, invalid limits for this loader | Matched | 6/6 matched |
| SIMD saturating narrowing and byte shuffle | `0xffffff0a` | Load status 132, unsupported opcode | Matched | 6/6 matched |
| Direct tail call to increment 41 | 42 | Load status 132, unsupported opcode | Matched | 6/6 matched |

The runner records these specific capability gaps in the summary. An unexpected loader status, trap, or return value fails the run. A future clever-wasm version that can load one of the examples must return the expected value.

## Repeating the sweep

Run from the repository root. The default corpus size is 10,240. Use `--modules N` after Cargo's `--` to change it.

```sh
mkdir -p out
cargo run --release --locked --manifest-path diff_test/Cargo.toml \
  --target-dir out/target -- --modules 10240 > out/conformance-summary.json
```

The JSON includes counts by generator and configuration, feature outcomes, and elapsed time. The runner records expected and observed outcomes for discrepancies in a timestamped JSON Lines file under `out/diff-mismatches/`. Cargo.lock pins the toolchain dependencies, including wasm-smith and wasm-encoder 0.264.0. The measured C implementation has SHA-256 `ef8fda573908633d502f24bbc2dfaa720f93dedaa89e33930935dd8f0173b08d`.
