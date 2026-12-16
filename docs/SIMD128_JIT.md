# Native SIMD128 JIT

Functions that use `simd128` or `relaxed-simd` (`0xFD`) compile to native code on both targets.

| File | Contents |
|---|---|
| `src/jit_simd128_core.clvr` | shared: local typing, register homes, virtual stack, literal pool, shuffle recognition |
| `src/jit_simd128_arm64.clvr` | ARM64 NEON compiler |
| `src/jit_simd128_x86_64.clvr` | x86_64 AVX2 compiler, with AVX-512 VL/BW/DQ forms when the host has them |
| `src/jit_simd128_laws.clvr` | 52 `proof by bv` laws about encodings, tables, lane masks, shuffles and shift counts |
| `tests/conformance/test_jit_simd128_diff.py` | differential tests and benchmark |

## How it works

`jitAnalyze` accepts `OP_SIMD`. A function that contains one, or that touches a `v128` global, goes to
the SIMD compiler; every other function stays on the tiered scalar compilers. The hooks are in
`jCompileFunction` (`src/arm64_fn.clvr`) and `xCompileFunction` (`src/x86_64_emit.clvr`).

- **One pass, virtual stack.** Each operand slot is described by where its value is: frame slot,
  constant, register, unread local, or half of a vector register. Code is emitted when a value is used.
  At a control-flow join every live entry is in its frame slot.
- **Registers.** The heaviest locals get registers for their live range: v8..v28 on ARM64, xmm8..xmm15
  (plus xmm6, xmm7) on x86_64. A pending read of such a local is moved to the frame before a call.
- **Calling convention.** Unchanged. A `v128` argument or result is two integer slots.
- **Memory.** No bounds checks: a 32-bit index plus a 32-bit offset plus 16 bytes stays inside the
  8 GiB + 64 KiB reservation, so an out-of-bounds access faults and becomes trap 4.

## Exact results

Code from the SIMD compiler returns the same bits as the interpreter, including NaN payloads.

- No fused multiply-add is emitted. `relaxed_madd` rounds twice.
- Relaxed instructions follow the interpreter's deterministic profile (`src/vm_relaxed.clvr`). The dot
  products wrap; they do not use `VPMADDUBSW` or VNNI, whose semantics differ.
- ARM64 runs with `FPCR.DN = 1`, so NaNs are canonical. On x86_64 a float result is marked as possibly
  holding a non-canonical NaN, and is canonicalised before anything can observe its bits.

## Limits

- The scalar x86_64 compiler keeps the hardware's NaN bits (see `src/x86_64_fp.clvr`), which Wasm
  permits. A SIMD function that calls a scalar function can therefore receive a NaN whose bits differ
  from the interpreter's. The fuzzer compiles its float helpers with the SIMD compiler for this reason.
- A function falls back to the interpreter when it needs more than 480 frame slots, or when one of the
  existing JIT limits applies (function size, operand depth, locals).
- Modules with several memories or small pages stay interpreted, as before.
- Not covered by the laws: rounding in the float/integer conversion sequences, float `min` / `max`, and
  the AVX2 sequence for `i64x2.mul`. These rest on the differential tests.

## Running the checks

```
python3 tests/conformance/test_jit_simd128_diff.py --fuzz 3000        # add --bench for timings
python3 tests/conformance/run_wasm3_spec.py --spec-dir <spec>/test/core --suites simd,relaxed-simd
tools/verify_all_proofs.sh src/jit_simd128_laws.clvr
```

On x86_64, `CW_JIT_NO_AVX512VL=1` turns the AVX-512 forms off, to test the AVX2 paths.

## Results

Measured on 2026-12-16 with CleverLang 0.3.1. Both API modules have 0 trap sites under `--require-noabort`.

| Check | Apple M5 Max | AMD Zen 5 |
|---|---|---|
| `test_jit_simd128_diff.py` | 746,150 cases, 0 disagreements | 754,150 cases, 0 disagreements, with and without AVX-512 |
| extra fuzzing, 10,000 modules per seed | 6 seeds, 240,000 calls, 0 disagreements | 8 seeds, 320,000 calls, 0 disagreements |
| spec `simd` + `relaxed-simd` | 25,556 pass, 0 fail, 520 skipped | same, with and without AVX-512 |

In the spec suites every one of the 24,406 JIT calls ran native code. One of the 473 `simd` modules is
not compiled: `simd_memory-multi.wast` uses several memories.

Time per call in microseconds. "vs V8" is V8 time / JIT time, so above 1 this JIT is faster. V8 is the
one in the local Node.js.

| Kernel | M5 Max | vs interpreter | vs V8 | Zen 5 | vs interpreter | vs V8 |
|---|---|---|---|---|---|---|
| ChaCha20 | 288 | 119x | 1.00 | 253 | 112x | 1.27 |
| AES-128 | 192 | 176x | 1.00 | 168 | 154x | 1.07 |
| dot product i16 | 65.4 | 250x | 1.01 | 63.0 | 199x | 1.00 |
| dot product f32 | 180 | 153x | 0.90 | 112 | 190x | 1.63 |
| matrix 4x4 | 80.4 | 919x | 0.98 | 105 | 557x | 0.84 |
| sharpen 3x3 | 773 | 584x | 0.96 | 797 | 477x | 0.78 |
| memchr | 195 | 186x | 0.63 | 77.3 | 397x | 1.21 |
