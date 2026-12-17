# WebAssembly execution on Apple M5 Max

Measured 2026-12-17T06:36:15+00:00 on macOS-27.3-arm64-arm-64bit-Mach-O (arm64, 18 logical CPUs).
Wasmtime 51.0.1 (Cranelift Speed, SpeedAndSize, None, No-Guard, Fuel, Pulley64) & wasmi 2.0.5.

Min across 5 rotated launches of per-launch median warm latency in microseconds (25 timed calls after 50 ms warmup).

| Workload | Arg | clever-aot | clever-jit | wasmtime-speed | wasmtime-speed-size | wasmtime-none | wasmtime-no-guard | wasmtime-fuel | wasmtime-pulley | wasmi |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| fib | 28 | 683.92 | 493.79 | 1,016.29 | 1,018.58 | 1,014.92 | 1,014.75 | 2,083.96 | 13,127.42 | 4,655.46 |
| sieve | 50000 | 80.33 | 53.71 | 72.54 | 66.21 | 65.21 | 88.21 | 80.58 | 921.54 | 493.33 |
| sha256 | 64 | 9.00 | 10.00 | 10.50 | 10.58 | 10.54 | 12.33 | 10.46 | 256.75 | 91.29 |
| crc32 | 16384 | 93.42 | 101.25 | 300.88 | 282.50 | 302.29 | 320.08 | 299.88 | 1,270.25 | 752.96 |
| quicksort | 4096 | 44.75 | 40.04 | 49.00 | 48.67 | 58.33 | 49.17 | 52.38 | 641.12 | 358.17 |
| memscan | 32768 | 5.42 | 5.46 | 5.42 | 5.38 | 5.79 | 7.88 | 6.17 | 102.83 | 50.62 |
| bsearch | 16384 | 63.79 | 57.08 | 89.46 | 68.42 | 100.62 | 119.33 | 116.12 | 721.46 | 453.67 |
| chacha20 | 32 | 1.75 | 3.42 | 4.62 | 4.58 | 5.38 | 4.54 | 7.25 | 112.75 | 35.17 |
| matmul_i32 | 24 | 6.12 | 5.71 | 5.92 | 5.83 | 5.92 | 9.83 | 7.12 | 125.67 | 62.12 |
| json_scan | 4897 | 2.79 | 3.33 | 3.17 | 3.12 | 3.71 | 3.50 | 4.67 | 76.83 | 24.58 |
| **Geomean vs `wasmtime-speed`** | | **0.73×** | **0.73×** | **1.00×** | **0.95×** | **1.06×** | **1.18×** | **1.26×** | **14.55×** | **6.55×** |

All 450 timed launch cells matched their exact expected 32-bit result.
Toolchain: rustc 1.100.1 (20ddd0171 2026-11-25), Apple clang version 21.0.0 (clang-2100.3.34.2), WABT 1.0.42. Load1: 3.26 → 6.94.

python3 bench_latest/run.py --no-write --rounds 5 --engines   27.23s user 1.97s system 85% cpu 34.253 total
