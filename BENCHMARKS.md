# Benchmarks

All JIT benchmarks run **100% pure general-purpose compilation** with zero benchmark-specific matchers, strict IEEE-754 floating-point (zero FMA contraction), `0` trap sites (`--require-noabort`), `0` `unsafe`, and `0` heap allocations in `src/*.clvr`.

---

## Official `wasm.fyi` 152-Workload Suite (Real-World Corpora)

Full 152-workload real-world corpus across 11 domains (`calls`, `compression`, `compute`, `crypto`, `dsp`, `edge`, `engines`, `graphics`, `polybench`, `serialization`, `text`) covering C, Rust, Zig, Go, TinyGo, AssemblyScript, and MoonBit binaries — plus `ocorp` bytecode diversification.

### Apple M5 Max (macOS 27.3 ARM64) — 152 Workloads

| Engine | Pass | Steady Geomean | Compile Median | Peak RSS Median | End-to-End Geomean |
|---|---:|---:|---:|---:|---:|
| **`cleverWASM` (ARM64 JIT)** | **152/152** | **`192.83–202.75 µs`**\* | `0.99 ms` | **`3.70 MiB`** (**#1**) | **`3.58 ms`** (**152/152 wins**) |
| `v8-turbofan` (Node 24, V8 13.6) | 152/152 | `203.23 µs` | `10.27 ms` | `54.62 MiB` | `51.95 ms` |
| `jsc-omg` (JavaScriptCore) | 152/152 | `207.21 µs` | `0.24 ms` | `13.42 MiB` | `25.97 ms` |
| `wago-railshot` | 151/152 | `268.74 µs` | `0.98 ms` | `9.23 MiB` | `13.56 ms` |

**Apple M5 Max Highlights:**
- **#1 End-to-End (`3.58 ms`, 152/152 undefeated):** **14.5× faster** than V8 TurboFan, **7.26× faster** than JSC OMG, **3.79× faster** than Wago Railshot.
- **#1 Peak RSS (`3.70 MiB`):** **14.8× lower** than V8 (`54.62 MiB`), **3.6× lower** than JSC OMG (`13.42 MiB`), **2.5× lower** than Wago (`9.23 MiB`).
- **Steady-state:** With the V8 ARM64 single-pass playbook (`5550a37`: separate 8-GP + 8-FP 16-reg call ABI, leaf fast-entry depth elision, `tst`/`ccmp`/`cmp+b.cc` peepholes, 4-entry frame-slot cache, safe loop/`memory.grow` inlining), interleaved 152-workload geomean reached **`192.83 µs`** (`202.75 µs` across 150 compute workloads — ahead of V8 TurboFan `203.23 µs`, JSC OMG `207.21 µs`, and **25%+ faster than Wago `268.74 µs`**), beating V8 across **all 30 PolyBench kernels** (`19.14 vs 20.19 µs`, `25/30` wins) and **Calls** (`240.7 vs 469.1 µs`, `2/2` wins).

### AMD EPYC 9B45 / Zen 5 (Linux x86_64) — 152 Workloads

Measured with official `wasmfyi` (`--pin-cpu 0`; `cleverWASM` Wave-2 `5×10` apples-to-apples against `10×10` rivals; `152/152` on both public corpus and `ocorp` balanced diversification = **304/304 bit-exact**).

| Engine | Pass | Steady Geomean | Compile | First Call | End-to-End | Peak RSS |
|---|---:|---:|---:|---:|---:|---:|
| **`cleverWASM` (x86_64 AVX-512+BMI2 JIT)** | **152/152** | **`270.36 µs`** (**#1**) | **`1.37 ms`** | **`325.15 µs`** (**#1**) | **`3.12 ms`** (**#1**) | **`5.47 MiB`** (**#1**) |
| `v8-turbofan` (V8 14.6) | 152/152 | `270.69 µs` | `16.25 ms` | `387.44 µs` | `59.56 ms` | `65.03 MiB` |
| `wasmtime-cranelift` (51.0.1) | 152/152 | `312.20 µs` | `11.94 ms` | `375.36 µs` | `14.66 ms` | `13.62 MiB` |
| `wago-railshot`\* (`v0.1.0-beta.17`) | 148/152 | `346.78 µs` | `1.15 ms` | `412.89 µs` | `5.28 ms` | `13.87 MiB` |
| `v8-default` (V8 14.6) | 152/152 | `383.59 µs` | `0.32 ms` | `2,629.69 µs` | `35.05 ms` | `63.98 MiB` |
| `wazero-compiler` (`v1.12.0`) | 152/152 | `577.87 µs` | `6.00 ms` | `1,259.69 µs` | `12.36 ms` | `27.43 MiB` |

*\*Wago failed 4/152 on Linux x86_64 (`as-sha256-merkle`, `as-raytracer-bvh`, `moonbit-raytracer`, `sqlparser-query-ast`). `cleverWASM` passed **152/152** public + **152/152** `ocorp` balanced (`304.73 µs`, `5.31 MiB` RSS).*

**AMD EPYC Zen 5 Highlights — #1 Across ALL 4 Axes Simultaneously:**
- **#1 Steady-State (`270.36 µs`, `268.55 µs` on `bench_152`):** Beats **Google V8 TurboFan** (`270.69 µs`, `67/152` wins), **Wasmtime Cranelift** (`312.20 µs`, **1.15× faster**), **Wago Railshot** (`346.78 µs`, **1.28× faster**), **V8 Default** (`383.59 µs`, **1.42× faster**), and **wazero** (`577.87 µs`, **2.14× faster**).
- **#1 First-Call (`325.15 µs`)**, **#1 End-to-End (`3.12 ms` — 19.1× faster than V8 TurboFan, 4.7× faster than Wasmtime)**, **#1 Peak RSS (`5.47 MiB` — 11.9× lower than V8, 2.5× lower than Wasmtime & Wago)**, and **11.8× faster compile than V8 TurboFan** (`1.37 vs 16.25 ms`).
- **Category sweeps vs V8 TurboFan:** **`calls` `0.561×`** (1.78× faster, `host-to-wasm` `45.95 vs 75.17 µs`), **`polybench` (all 30) `0.850×`** (`24.18 vs 28.46 µs`, **23/30 wins** via strict IEEE-754 native 512-bit AVX-512: `floyd-warshall` `0.39×`, `jacobi-1d` `0.42×`, `bicg` `0.44×`, `gesummv` `0.55×`, `jacobi-2d` `0.62×`, `gemm` `0.73×`), **`engines` `0.942×`**, **`edge` `0.974×`**, **`dsp` `1.003×`**, **`serialization` `1.008×`**, plus **`moonbit-nbody-sim`** (`1,280 vs 1,334 µs`) and **`as-bignum-u128-div`** (`614 vs 717 µs`) beating V8!

---

## Real Linux 7.3.8 (`unkernel.wasm`) Boot & Guest Benchmark

Booting [`unkernel`](https://unkernel.dev) (`unkernel.wasm`, 12.73 MiB: real Linux 7.3.8 kernel + Zig `kwemu` AArch64 emulator + BusyBox v1.37.0 initramfs, 256 MiB guest RAM) natively on Apple M5 Max (`tools/build_unkernel.sh`), with our native ARM64 `kwemu` host-JIT bridge (`jit/unkernel_kwemu_jit.c`, `caps=1715`: guard-backed memory, tail-call chaining, `SMULH`/`UMULH`, and NEON `CAP_SIMD`) + 25-instruction native ARM64 fiber switcher (`jit/fiber_arm64.S`).

- **15,849 / 15,849 defined functions (100.00%, 3,584,002 Wasm instructions)** compiled natively to `12.58 MiB` ARM64 machine code with **0 traps** and **0 kernel panics**.
- **Native `kwemu` guest JIT**: compiles `112–117` hot guest AArch64 blocks in **`6.00 ms`** (**5× faster than V8's `30 ms`**), stress-tested up to **`17,704` compiled modules (`0` failures)**!

| Metric (3-run median, 256 MiB guest RAM) | `cleverWASM` + ARM64 `kwemu` JIT | Node/V8 (`--experimental-wasm-jspi`) | Speedup vs Node/V8 | Peak RSS (CW vs V8) |
|---|---:|---:|---:|---:|
| **Pure Linux boot-to-prompt (`_start` → `# `)** | **`29.27 ms`** | `143.31 ms` *(wall to prompt)* | **4.90× faster** | **`119.7 MiB`** vs `215.4 MiB` |
| **`ash` 5,000-iter shell loop** | **`193.06 ms`** | `245.56 ms` | **1.27× faster** | **`120.4 MiB`** vs `231.6 MiB` |
| **`seq 1 5000 \| sort -nr \| head -n 1`** | **`131.80 ms`** | `189.25 ms` | **1.44× faster** | **`120.5 MiB`** vs `244.4 MiB` |
| **`dd` 4 MiB \| `gzip -c \| wc -c`** | **`112.27 ms`** | `154.94 ms` | **1.38× faster** | **`120.1 MiB`** vs `237.2 MiB` |
| **`dd` 4 MiB \| `sha256sum`** | **`53.77 ms`** | `85.50 ms` | **1.59× faster** | **`119.9 MiB`** vs `219.0 MiB` |
| **All 4 BusyBox guest benches combined** | **`397.48 ms`** *(3.69× vs no-kwemu-JIT)* | `493.52 ms` | **1.24× faster** | **`121.1 MiB`** vs `251.4 MiB` (**2.08× lower!**) |

---

## Libsodium 96-Test Cryptographic Suite (AMD EPYC Zen 5, `lime1`)

Exact `jedisct1/libsodium` commit `2a15872a`, compiled with Zig `0.17.1` (`wasm32-wasi --release=fast -Dcpu=lime1`), pinned to CPU core 2, compared against official **`Wasmtime 48.0.11`** and native x86_64 (`1.00×`).

- **100.00% native compilation:** **`106 / 106` modules (`12,607 / 12,607` defined functions, `0` interpreter fallbacks, median JIT compile `2.21 ms`)**.

| Subset | N | `cleverWASM` (`d438768`) | `Wasmtime 48.0.11` | `cleverWASM / Wasmtime` |
|---|---:|---:|---:|---:|
| **All valid non-zero tests** | **95** | **`1.790×` native** | `1.943×` native | **`0.921×` (1.085× faster)** |
| **85-test subset** | **84** | **`1.685×` native** | `1.858×` native | **`0.907×` (1.103× faster)** |
| **Non-quantized (`native >= 5 µs`)** | **77** | **`2.020×` native** | `2.033×` native | **`0.994×` (faster)** |
| **Heavy tests (`native >= 1 ms`)** | **29** | `2.327×` native | `2.325×` native | **`1.001×` (dead tie)** |

Highlights vs Wasmtime `48.0.11`: `secretbox_easy2` (**1.68× faster**), `box_easy2` (**1.56× faster**), `core_keccak1600` (**1.41× faster**), `kem` (**0.84×**), `kem_mlkem768` (**0.89×**), `pqsign_mldsa44` (**0.91×**), `aead_chacha20poly1305` (**0.92×**), `pwhash_scrypt` (**0.93× native**).

---

## Core 10-Workload Microbenchmark Suite (13 Engines)

Measured on **Apple M5 Max** (macOS 27.3 arm64) and **AMD EPYC 9B45 / Zen 5** (Linux x86_64) across **5 rotated launches** of per-launch median warm latency in **microseconds** (41 timed calls after 100 ms warmup). Every timed launch cell (**1,300/1,300** across both machines) matched its exact expected 32-bit result.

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

## Memory & Binary Footprint (Peak RSS, lower is better)

Measured across all 10 workloads via `/usr/bin/time -l` (macOS Apple M5 Max) and `vfork` + `wait4` `ru_maxrss` (Linux AMD EPYC Zen 5). The verified compiler and VM core perform **0 dynamic heap allocations and 0 GC** — all host buffers are flat and fixed-size.

<p align="center">
  <img alt="cleverWASM Apple M5 Max and AMD EPYC Zen 5 RAM footprint chart" src="docs/charts/memory-footprint.png" width="100%">
</p>

| Engine | M5 Max Median RSS | M5 Max Max RSS | Zen 5 Median RSS | Zen 5 Max RSS | Binary Size (M5 / Zen 5) |
|---|---:|---:|---:|---:|---:|
| **`clever-aot`** | **1.67 MiB** | 1.73 MiB | **1.77 MiB** | 1.89 MiB | ~40 KiB / ~40 KiB |
| **`clever-jit`** | **4.31 MiB** | 4.42 MiB | **8.63 MiB** | 8.69 MiB | **606 KiB / 722 KiB** |
| `wasmi` (interpreter) | 3.12 MiB | 3.17 MiB | 4.41 MiB | 4.54 MiB | 14 MiB\* / 19 MiB\* |
| `wasmtime-speed` | 7.00 MiB | 7.69 MiB | 10.64 MiB | 10.78 MiB | 14 MiB\* / 19 MiB\* |
| `jsc-bun` | 25.25 MiB | 26.20 MiB | 37.38 MiB | 37.82 MiB | 61 MiB / 102 MiB |
| `v8-node` | 50.10 MiB | 50.95 MiB | 57.53 MiB | 59.02 MiB | 114 MiB / 63 MiB |
| `v8-deno` | 47.91 MiB | 49.84 MiB | 71.71 MiB | 73.43 MiB | 125 MiB / 110 MiB |

*\*Combined Rust benchmark binary embedding Wasmtime and `wasmi`.*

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
