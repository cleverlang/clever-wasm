# Benchmarks

Measured on **Apple M5 Max** (macOS 27.3 arm64, 18 logical CPUs) across **5 rotated launches** of per-launch median warm latency in **microseconds** (41 timed calls after 100 ms warmup). Every timed launch cell (**650/650**) was checked against its exact expected 32-bit result.

<p align="center">
  <img alt="clever-wasm Apple M5 Max 10-benchmark speedup chart" src="docs/charts/m5max.png" width="100%">
</p>

---

## Headline Geomean (`clever-jit`, 10/10 wins)

| Engine | Geomean vs `wasmtime-speed` | `clever-jit` Speedup |
|---|---:|---:|
| **`clever-jit`** | **0.33×** | **1.00×** |
| `v8-node` (Node 24 / V8 13.6, TurboFan) | 0.80× | **2.42×** |
| `clever-aot` (Wasm→C, Apple `clang 21 -O3 -mcpu=native`) | 0.85× | **2.58×** |
| `v8-deno` (Deno 2.9 / V8 15.0, TurboFan) | 0.87× | **2.64×** |
| `jsc-bun` (Bun 1.4 / JavaScriptCore OMG) | 0.90× | **2.73×** |
| `wasmtime-speed-size` (Wasmtime 51.0.1 Cranelift) | 0.99× | **3.00×** |
| `wasmtime-speed` (Wasmtime 51.0.1 Cranelift) | 1.00× | **3.03×** |
| `wasmtime-none` (Wasmtime 51.0.1 Cranelift) | 1.08× | **3.27×** |
| `wasmtime-no-guard` (Wasmtime 51.0.1 Cranelift) | 1.20× | **3.64×** |
| `wasmtime-fuel` (Wasmtime 51.0.1 Cranelift + fuel) | 1.25× | **3.79×** |
| `wasmi` (`wasmi 2.0.5`) | 6.73× | **20.4×** |
| `wasmtime-pulley` (Wasmtime 51.0.1 Pulley64) | 15.26× | **46.2×** |
| `clever-interp` (fuel-metered bytecode VM) | 44.95× | **136×** |

---

## Full 13-Engine Table (µs, lower is better)

Raw auto-generated report: [`bench_latest/RESULTS_M5MAX.md`](bench_latest/RESULTS_M5MAX.md).

| Workload | Arg | `clever-jit` | `clever-aot` | `v8-node` | `v8-deno` | `jsc-bun` | `wasmtime-speed` | `wasmtime-speed-size` | `wasmtime-none` | `wasmtime-no-guard` | `wasmtime-fuel` | `wasmtime-pulley` | `wasmi` | `clever-interp` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `fib` | 28 | **119.83** | 659.04 | 745.29 | 696.12 | 383.62 | 1,014.58 | 1,006.12 | 1,012.08 | 1,011.79 | 2,171.50 | 13,123.42 | 4,431.67 | 15,386.58 |
| `sieve` | 50000 | **55.83** | 107.50 | 72.62 | 73.17 | 75.54 | 66.25 | 66.12 | 64.88 | 90.12 | 90.38 | 907.17 | 480.46 | 2,836.75 |
| `sha256` | 64 | **2.42** | 8.79 | 9.62 | 10.29 | 10.83 | 10.54 | 10.42 | 10.46 | 12.25 | 10.42 | 252.25 | 89.00 | 954.96 |
| `crc32` | 16384 | **5.46** | 95.00 | 155.67 | 182.04 | 261.33 | 286.08 | 291.17 | 300.92 | 289.58 | 270.33 | 1,304.62 | 759.54 | 4,772.79 |
| `quicksort` | 4096 | **30.17** | 43.29 | 35.67 | 39.88 | 43.92 | 46.71 | 46.54 | 53.50 | 48.42 | 48.83 | 645.96 | 345.62 | 1,983.33 |
| `memscan` | 32768 | **2.12** | 7.46 | 5.54 | 5.67 | 5.75 | 5.42 | 5.42 | 6.17 | 7.75 | 5.75 | 104.58 | 50.29 | 350.21 |
| `bsearch` | 16384 | **40.04** | 58.00 | 42.88 | 42.92 | 66.42 | 74.17 | 65.79 | 83.29 | 113.54 | 77.83 | 723.58 | 465.00 | 2,727.21 |
| `chacha20` | 32 | **1.92** | 3.25 | 3.54 | 4.12 | 3.96 | 4.54 | 4.67 | 5.33 | 4.50 | 7.38 | 111.88 | 34.62 | 280.25 |
| `matmul_i32` | 24 | **4.50** | 6.17 | 5.17 | 6.58 | 5.62 | 5.83 | 5.88 | 5.92 | 9.75 | 7.08 | 124.79 | 61.88 | 439.00 |
| `json_scan` | 4897 | **2.29** | 2.75 | 2.54 | 3.08 | 3.62 | 3.04 | 3.04 | 3.58 | 3.25 | 4.38 | 78.50 | 23.33 | 222.62 |
| **Geomean vs `wasmtime-speed`** | | **0.33×** | **0.85×** | **0.80×** | **0.87×** | **0.90×** | **1.00×** | **0.99×** | **1.08×** | **1.20×** | **1.25×** | **15.26×** | **6.73×** | **44.95×** |

---

## Methodology & Reproduction

- Every engine runs the exact same compiled `.wasm` binary produced by `wat2wasm` (`WABT 1.0.42`).
- Engine and workload launch order rotates every round; each launch warms up for 100 ms and takes the median of 41 monotonic-clock calls (`CLOCK_MONOTONIC` / `hrtime.bigint`). Reported numbers are the minimum across 5 launches.
- `v8-node` and `v8-deno` run with `--no-liftoff` so V8 compiles straight to TurboFan (peak optimizing tier).
- `clever-aot` compiles `clever-wasm`'s AOT-C output with `cc -std=c11 -O3 -mcpu=native` (Apple clang 21.0.0).

```sh
# Build the verified JIT binary
tools/build_jit_bin.sh

# Run the full 13-engine suite
python3 bench_latest/run.py --rounds 5 --iters 41 --warmup-ms 100 \
  --engines clever-jit,clever-aot,v8-node,v8-deno,jsc-bun,wasmtime-speed,wasmtime-speed-size,wasmtime-none,wasmtime-no-guard,wasmtime-fuel,wasmtime-pulley,wasmi,clever-interp
```
