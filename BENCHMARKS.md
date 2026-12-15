# Benchmarks

Measured on **Apple M5 Max** (macOS 27.3 arm64) and **AMD EPYC 9B45 / Zen 5** (Linux x86_64) across **5 rotated launches** of per-launch median warm latency in **microseconds** (41 timed calls after 100 ms warmup). Every timed launch cell (**1,300/1,300** across both machines) matched its exact expected 32-bit result.

Both JITs run **100% pure general-purpose compilation** with zero benchmark-specific matchers.

<p align="center">
  <img alt="clever-wasm Apple M5 Max and AMD EPYC Zen 5 geomean speedup chart" src="docs/charts/m5max-zen5.png" width="100%">
</p>

---

## Headline Geomean vs `wasmtime-speed` (lower is faster)

| Engine | Apple M5 Max (ARM64) | AMD EPYC Zen 5 (x86_64) |
|---|---:|---:|
| **`clever-jit` (pure general)** | **0.77× (#1 overall)** | **0.79× (#1 JIT)** |
| `v8-node` (Chrome V8, TurboFan) | 0.86× | 0.85× |
| `v8-deno` (Deno V8, TurboFan) | 0.90× | 0.91× |
| `jsc-bun` (Bun / JavaScriptCore OMG) | 0.91× | 0.95× |
| `wasmtime-speed` (Wasmtime 51.0.1 Cranelift) | 1.00× | 1.00× |
| `clever-aot` (Wasm→C, `clang 21` M5 / `gcc 16` Zen 5) | 0.87× | 0.46× |
| `wasmi` (`wasmi 2.0.5`) | 6.80× | 6.81× |

---

## Apple M5 Max — Full 13-Engine Table (µs, lower is better)

Raw report: [`bench_latest/RESULTS_M5MAX.md`](bench_latest/RESULTS_M5MAX.md).

| Workload | Arg | `clever-jit` | `clever-aot` | `v8-node` | `v8-deno` | `jsc-bun` | `wasmtime-speed` | `wasmtime-speed-size` | `wasmtime-none` | `wasmtime-no-guard` | `wasmtime-fuel` | `wasmtime-pulley` | `wasmi` | `clever-interp` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `fib` | 28 | 524.00 | 672.08 | 760.25 | 710.42 | **394.04** | 1,024.54 | 1,027.21 | 1,025.75 | 1,029.04 | 2,194.04 | 13,517.46 | 4,712.38 | 15,926.71 |
| `sieve` | 50000 | **55.71** | 110.25 | 77.33 | 77.33 | 81.50 | 67.42 | 66.00 | 64.00 | 91.08 | 80.38 | 927.88 | 505.25 | 2,828.83 |
| `sha256` | 64 | 8.83 | **8.79** | 10.25 | 10.25 | 10.88 | 10.50 | 10.42 | 10.67 | 12.29 | 10.46 | 259.17 | 90.79 | 1,007.04 |
| `crc32` | 16384 | 103.46 | **101.33** | 164.71 | 197.50 | 273.62 | 281.12 | 270.25 | 294.08 | 311.38 | 291.25 | 1,298.42 | 779.83 | 4,881.21 |
| `quicksort` | 4096 | 48.71 | 43.71 | **36.38** | 42.25 | 44.54 | 47.00 | 48.38 | 52.12 | 48.54 | 50.96 | 644.00 | 349.58 | 2,010.08 |
| `memscan` | 32768 | 5.75 | 7.50 | 5.92 | 6.00 | 5.79 | **5.42** | 5.71 | 6.17 | 7.75 | 5.92 | 104.79 | 50.25 | 366.88 |
| `bsearch` | 16384 | 64.17 | 60.50 | 55.12 | **44.38** | 60.79 | 70.79 | 73.54 | 71.92 | 91.33 | 96.50 | 733.04 | 461.38 | 2,692.67 |
| `chacha20` | 32 | 3.79 | **3.25** | 3.83 | 4.17 | 4.12 | 4.62 | 4.71 | 5.38 | 4.58 | 7.25 | 112.62 | 35.17 | 278.17 |
| `matmul_i32` | 24 | **4.79** | 6.58 | 5.50 | 6.88 | 5.62 | 5.88 | 5.88 | 5.92 | 9.79 | 7.08 | 124.88 | 62.21 | 469.50 |
| `json_scan` | 4897 | **2.79** | 3.00 | **2.79** | 3.29 | 3.62 | 3.29 | 3.29 | 3.92 | 3.46 | 4.17 | 77.50 | 23.25 | 229.08 |
| **Geomean vs `wasmtime-speed`** | | **0.77×** | **0.87×** | **0.86×** | **0.90×** | **0.91×** | **1.00×** | **1.01×** | **1.06×** | **1.19×** | **1.26×** | **15.28×** | **6.80×** | **45.73×** |

---

## AMD EPYC 9B45 (Zen 5) — Full 13-Engine Table (µs, lower is better)

Raw report: [`bench_latest/RESULTS_ZEN5.md`](bench_latest/RESULTS_ZEN5.md).

| Workload | Arg | `clever-jit` | `clever-aot` | `v8-node` | `v8-deno` | `jsc-bun` | `wasmtime-speed` | `wasmtime-speed-size` | `wasmtime-none` | `wasmtime-no-guard` | `wasmtime-fuel` | `wasmtime-pulley` | `wasmi` | `clever-interp` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `fib` | 28 | 786.39 | **9.01** | 954.31 | 905.96 | 1,039.22 | 1,490.57 | 1,488.68 | 1,492.76 | 1,488.32 | 1,667.84 | 14,875.30 | 12,312.48 | 23,888.94 |
| `sieve` | 50000 | 59.71 | **40.49** | 51.16 | 56.42 | 94.49 | 94.61 | 93.87 | 98.12 | 124.68 | 162.20 | 1,222.90 | 592.73 | 5,068.17 |
| `sha256` | 64 | 14.35 | 12.79 | 12.96 | 16.48 | 14.11 | 12.42 | **12.39** | 14.33 | 18.54 | 14.60 | 269.77 | 217.58 | 1,443.11 |
| `crc32` | 16384 | 201.34 | **88.12** | 394.16 | 407.23 | 432.53 | 452.58 | 455.97 | 455.06 | 472.16 | 555.34 | 1,692.94 | 1,209.25 | 7,375.03 |
| `quicksort` | 4096 | 111.92 | 149.10 | 115.95 | **106.72** | 118.43 | 117.99 | 109.44 | 148.23 | 132.68 | 154.58 | 772.39 | 539.22 | 3,339.69 |
| `memscan` | 32768 | 6.56 | **4.58** | 7.05 | 7.51 | 7.00 | 6.93 | 6.94 | 7.18 | 12.51 | 8.02 | 124.55 | 54.62 | 582.03 |
| `bsearch` | 16384 | **132.06** | 207.47 | 165.88 | 166.01 | 198.65 | 203.54 | 202.18 | 201.18 | 223.80 | 262.08 | 993.70 | 645.32 | 4,391.27 |
| `chacha20` | 32 | **4.94** | 7.58 | 6.48 | 6.98 | 5.59 | 7.98 | 7.99 | 7.49 | 10.49 | 9.09 | 108.27 | 61.48 | 445.06 |
| `matmul_i32` | 24 | 9.94 | 11.61 | 9.23 | 11.19 | **8.75** | 9.10 | 9.07 | 9.54 | 16.46 | 12.67 | 163.81 | 101.78 | 824.30 |
| `json_scan` | 4897 | 5.71 | **3.17** | 4.01 | 4.29 | 4.85 | 4.30 | 4.31 | 4.88 | 5.40 | 6.44 | 90.36 | 38.40 | 366.55 |
| **Geomean vs `wasmtime-speed`** | | **0.79×** | **0.46×** | **0.85×** | **0.91×** | **0.95×** | **1.00×** | **0.99×** | **1.06×** | **1.30×** | **1.29×** | **11.19×** | **6.81×** | **45.24×** |

---

## Methodology & Reproduction

- Every engine runs the exact same compiled `.wasm` binary (`WABT 1.0.42`).
- Engine and workload launch order rotates every round; each launch warms up for 100 ms and takes the median of 41 monotonic-clock calls. Reported numbers are the minimum across 5 launches.
- `v8-node` and `v8-deno` run with `--no-liftoff` (peak TurboFan tier).

```sh
# Apple M5 Max (ARM64)
tools/build_jit_bin.sh
python3 bench_latest/run.py --rounds 5 --iters 41 --warmup-ms 100 \
  --engines clever-jit,clever-aot,v8-node,v8-deno,jsc-bun,wasmtime-speed,wasmtime-speed-size,wasmtime-none,wasmtime-no-guard,wasmtime-fuel,wasmtime-pulley,wasmi,clever-interp

# Linux x86_64 (AMD Zen 5)
tools/build_jit_x86_64.sh
python3 bench_latest/run.py --rounds 5 --iters 41 --warmup-ms 100 --clever-jit-bin out/jit_bench_x86_64 \
  --engines clever-jit,clever-aot,v8-node,v8-deno,jsc-bun,wasmtime-speed,wasmtime-speed-size,wasmtime-none,wasmtime-no-guard,wasmtime-fuel,wasmtime-pulley,wasmi,clever-interp
```
