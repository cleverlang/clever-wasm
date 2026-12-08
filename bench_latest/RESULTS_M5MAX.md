# WebAssembly execution on Apple M5 Max

Measured 2026-12-08T17:43:46+00:00 on macOS-27.3-arm64-arm-64bit-Mach-O (arm64, 18 logical CPUs).
Wasmtime 51.0.1 uses Cranelift. wasmi 2.0.5 uses its default interpreter dispatch.

Median warm export latency in microseconds. The result column shows the unsigned i32 bits.

| Workload | Argument | Result | clever-interp | wasmi | clever-aot | wasmtime |
|---|---:|---:|---:|---:|---:|---:|
| fib | 28 | 317811 | 82,342.04 | 4,762.50 | 888.73 | 1,039.98 |
| sieve | 50000 | 5133 | 13,628.56 | 516.98 | 114.79 | 86.65 |
| sha256 | 64 | 4113636260 | 4,262.75 | 91.96 | 9.85 | 10.44 |
| crc32 | 16384 | 1786597540 | 18,537.73 | 776.12 | 106.60 | 332.04 |
| quicksort | 4096 | 4294314961 | 8,304.46 | 393.42 | 117.27 | 128.17 |
| memscan | 32768 | 1830324660 | 1,620.25 | 59.00 | 10.17 | 5.85 |
| bsearch | 16384 | 32681200 | 11,200.42 | 483.10 | 67.94 | 174.92 |
| chacha20 | 32 | 3635683394 | 1,369.44 | 35.85 | 5.81 | 4.40 |
| matmul_i32 | 24 | 1195664000 | 2,636.90 | 64.85 | 6.38 | 6.06 |
| json_scan | 4897 | 1577831254 | 899.23 | 25.31 | 2.83 | 3.38 |

All 320 timed results matched their expected 32-bit value.
Across 8 rounds the harness rotated workload and engine order. Each cell used a fresh process and instance, one warmup, then one timed invocation on the same instance.
Timings exclude process startup, Wasm compilation, C compilation, instantiation, and warmup. The clever interpreter meters fuel. The other built-in engines run unmetered.

The last three workloads generate 32 ChaCha20 blocks, multiply two 24 × 24 integer matrices, and scan 64 UTF-8 JSON records. Each returns a checksum.

The run used rustc 1.100.1 (20ddd0171 2026-11-25), Apple clang version 21.0.0 (clang-2100.3.34.2), and WABT 1.0.42. C uses C11 at -O3 and Rust uses the Cargo release profile.
The one-minute load average was 4.16 at the first round and 4.06 after the last.

Run `python3 bench_latest/run.py` from the repository root. Per-round nanosecond samples, module hashes and engine order are in `out/bench_latest/results.json`.
