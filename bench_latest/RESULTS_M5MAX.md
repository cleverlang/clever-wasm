# WebAssembly execution on Apple M5 Max

Measured 2026-12-08T17:58:11+00:00 on macOS-27.3-arm64-arm-64bit-Mach-O (arm64, 18 logical CPUs).
Wasmtime 51.0.1 uses Cranelift. wasmi 2.0.5 uses its default interpreter dispatch.

Median warm export latency in microseconds. The result column shows the unsigned i32 bits.

| Workload | Argument | Result | clever-interp | wasmi | clever-aot | wasmtime |
|---|---:|---:|---:|---:|---:|---:|
| fib | 28 | 317811 | 76,844.77 | 4,425.94 | 800.12 | 955.88 |
| sieve | 50000 | 5133 | 12,675.90 | 485.17 | 107.17 | 75.38 |
| sha256 | 64 | 4113636260 | 4,030.04 | 85.54 | 9.81 | 9.96 |
| crc32 | 16384 | 1786597540 | 17,487.65 | 743.40 | 100.10 | 321.58 |
| quicksort | 4096 | 4294314961 | 7,719.21 | 365.02 | 115.96 | 122.96 |
| memscan | 32768 | 1830324660 | 1,513.23 | 57.85 | 9.96 | 5.46 |
| bsearch | 16384 | 32681200 | 10,339.12 | 450.17 | 63.00 | 167.21 |
| chacha20 | 32 | 3635683394 | 1,230.42 | 35.17 | 5.52 | 4.29 |
| matmul_i32 | 24 | 1195664000 | 2,512.31 | 58.88 | 5.98 | 5.58 |
| json_scan | 4897 | 1577831254 | 820.85 | 25.94 | 2.71 | 3.21 |

All 320 timed results matched their expected 32-bit value.
Across 8 rounds the harness rotated workload and engine order. Each cell used a fresh process and instance, one warmup, then one timed invocation on the same instance.
Timings exclude process startup, Wasm compilation, C compilation, instantiation, and warmup. The clever interpreter meters fuel. The other built-in engines run unmetered.

The last three workloads generate 32 ChaCha20 blocks, multiply two 24 × 24 integer matrices, and scan 64 UTF-8 JSON records. Each returns a checksum.

The run used rustc 1.100.1 (20ddd0171 2026-11-25), Apple clang version 21.0.0 (clang-2100.3.34.2), and WABT 1.0.42. C uses C11 at -O3 and Rust uses the Cargo release profile.
The one-minute load average was 2.45 at the first round and 2.33 after the last.

Run `python3 bench_latest/run.py` from the repository root. Per-round nanosecond samples, module hashes and engine order are in `out/bench_latest/results.json`.
