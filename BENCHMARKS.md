# Benchmarks

All JIT numbers come from **pure general-purpose compilation** — strict IEEE-754 floating-point, zero FMA contraction, zero benchmark-specific matchers, `0` trap sites (`--require-noabort`), `0` `unsafe`, and `0` dynamic heap allocations in `src/*.clvr`.

---

## 1. Official `wasm.fyi` 152-Workload Suite (+ Unseen `ocorp`)

Real-world corpus across 11 domains (`calls`, `compression`, `compute`, `crypto`, `dsp`, `edge`, `engines`, `graphics`, `polybench`, `serialization`, `text`) compiled from C, Rust, Zig, Go, TinyGo, AssemblyScript, and MoonBit — plus **152 unseen `ocorp` structurally diversified modules (`304/304` bit-exact)** to verify zero benchmaxxing.

<p align="center">
  <img alt="clever-wasm wasm.fyi 152-workload benchmark on AMD EPYC Zen 5 and Apple M5 Max" src="docs/charts/wasm-fyi-152.png" width="100%">
</p>

### AMD EPYC 9B45 (Zen 5, Linux x86_64) — 152 Workloads (`v0.1.1`)
Idle pinned (`5×10`, `304/304` bit-exact; `v0.1.1` single-thread compiler per `wasm.fyi` rules):

| Engine | Pass | Public Steady GM | Unseen `ocorp` GM | Compile GM | Peak RSS Med |
|---|---:|---:|---:|---:|---:|
| **`clever-wasm` JIT (`v0.1.1`)** | **152/152** | **`212.02 µs`** *(`-21.7%` vs V8)* | **`213.54 µs`** *(`+0.72%`)* | **`4.63 ms`** | **`6.15 MiB`** |
| `v8-turbofan` *(V8 14.6)* | 152/152 | `270.69 µs` | — | `16.25 ms` | `62.20 MiB` |
| `wasmtime-cranelift` *(51.0.1)* | 152/152 | `312.20 µs` | — | `11.94 ms` | `11.39 MiB` |
| `wago-railshot`\* *(v0.1.0-beta.17)* | 148/152 | `346.78 µs` | — | `1.15 ms` | `13.90 MiB` |
| `v8-default` *(V8 14.6)* | 152/152 | `383.59 µs` | — | `0.32 ms` | `62.45 MiB` |
| `wazero-compiler` *(v1.12.0)* | 152/152 | `577.87 µs` | — | `6.00 ms` | `30.36 MiB` |

*\*Wago failed 4/152 on Linux x86_64 (`as-sha256-merkle`, `as-raytracer-bvh`, `moonbit-raytracer`, `sqlparser-query-ast`).*

### Apple M5 Max (macOS 27.3 ARM64) — 152 Workloads (`v0.1.1`)
P-core pinned (`5×10`, single-thread compiler per `wasm.fyi` rules, **`304/304` bit-exact**, Instantiate GM **`47.2 µs`**, p95 RSS **`13.20 MiB`**):

| Engine | Pass | Public Steady GM | Unseen `ocorp` GM | Compile GM | Peak RSS Med |
|---|---:|---:|---:|---:|---:|
| **`clever-wasm` JIT (`v0.1.1`)** | **152/152** | **`157.53 µs`** *(`-19.2%` vs V8)* | **`157.84 µs`** *(`+0.20%`)* | **`4.01 ms`** *(0.33 ms Lazy)* | **`5.48 MiB`** |
| `v8-turbofan` *(Node 24, V8 13.6)* | 152/152 | `195.06 µs` | `196.19 µs` | `10.72 ms` | `55.10 MiB` |
| `jsc-omg` *(JavaScriptCore)* | 152/152 | `202.28 µs` | `206.44 µs` | `0.26 ms` | `13.60 MiB` |
| `wasm2c-clang` *(Apple LLVM 21 `-O3` AOT)* | 152/152 | `273.66 µs` | — | AOT | — |

*2026-12-25 re-measurement on a loaded M5 Max, `release/wasm-next` (`74b8dc6`) against `v0.1.1`: no change on this suite (time ratio `0.998`, 95% CI `0.989` to `1.008`). Table and rivals: [`docs/WASM_FYI_2026-12-25.md`](docs/WASM_FYI_2026-12-25.md).*

### Compile & Instantiation Speed (`v0.1.1`, Apple M5 Max ARM64)
`v0.1.1` fixes the `jit_cache` double-compile bug (`52×–173×` faster `instantiate` on large modules) and adds **lazy on-demand Tier-2 (`CW_JIT_LAZY=1`)** plus **parallel multi-threaded eager compilation** (`CW_JIT_THREADS=N`, default `min(cpus, 8)`):

| Mode (152 Public Workloads, interleaved A/B/B/A) | Compile GM | Instantiate GM | End-to-End GM | Steady GM | `minijinja` Compile | `unkernel` Cold Boot |
|---|---:|---:|---:|---:|---:|---:|
| Serial (`CW_JIT_THREADS=1`) | `4.44 ms` | `0.201 ms` | `9.39 ms` | `0.163 ms` | `227 ms` | `5.9 s` |
| **Parallel 8-thread** *(default)* | **`3.25 ms`** | **`0.136 ms`** | **`7.41 ms`** | **`0.163 ms`** *(1.00×)* | **`37 ms`** *(6.1×)* | **`1.7 s`** *(3.5×)* |
| **Lazy Tier-2 (`CW_JIT_LAZY=1`)** | **`0.33 ms`** *(13.5×)* | **`0.136 ms`** | **`7.51 ms`** | **`0.163 ms`** *(1.00×)* | **`6.6 ms`** *(34×)* | — |

*(The `wasm.fyi` adapter sets `CW_JIT_THREADS=1` per `wasm.fyi` single-thread compiler rules.)*

---

## 2. Libsodium 98-Test Cryptographic Suite (AMD EPYC Zen 5)

Full `jedisct1/libsodium` test suite (`2a15872a`, Zig `0.17.1` `-Doptimize=ReleaseFast`, pinned to CPU 2, **103/106 exact output** on both `lime1` and `wide`, **100% native compilation** — `0` interpreter fallbacks). Reported as **% of Native C (`clang -O3 -march=native`) — higher is better**, alongside raw ratio to native (`1.00×` = native C).

<p align="center">
  <img alt="Libsodium 98-test cryptographic benchmark on AMD EPYC Zen 5 (Higher is better, % of Native C)" src="docs/charts/libsodium-97.png" width="100%">
</p>

### `wide` (`lime1 + simd128 + wide_arithmetic`, 98 shared tests)
| Engine | All 98 Tests (`% of C` / ratio) | 79 Portable-ISA Tests\* | `clever-wasm JIT` W / T / L |
|---|---:|---:|---:|
| `Native C` (`clang -O3 -march=native`) | `100.0%` (`1.000×`) | `100.0%` (`1.000×`) | — |
| **`clever-wasm` AOT-C (`-O3 -march=native`)** | **`81.4%`** (`1.228×`) — **#1 AOT** | **`98.6%`** (`1.014×`) | `16W / 17T / 65L` |
| **`clever-wasm` JIT (`v0.1.1`)** | **`77.3%`** (`1.293×`) — **#1 JIT** | **`94.1%`** (`1.062×`) | — |
| `Wasmer 7.6.0` (`--llvm`) | `73.5%` (`1.361×`) | `91.1%` (`1.098×`) | **`36W / 35T / 27L`** |
| `Wasmer 7.6.0` (`--cranelift`) | `65.8%` (`1.521×`) | `80.1%` (`1.249×`) | **`76W / 18T / 4L`** |
| `Wasmtime 48.0.11` (Cranelift) | `65.0%` (`1.538×`) | `78.7%` (`1.270×`) | **`84W / 12T / 2L`** |
| `Bun 1.4.5` (JSC OMG) | `37.3%` (`2.678×`) | `43.4%` (`2.306×`) | **`96W / 1T / 1L`** |

### `lime1` (Portable Wasm Baseline, 98 shared tests)
| Engine | All 98 Tests (`% of C` / ratio) | 79 Portable-ISA Tests\* | `clever-wasm JIT` W / T / L |
|---|---:|---:|---:|
| `Native C` (`clang -O3 -march=native`) | `100.0%` (`1.000×`) | `100.0%` (`1.000×`) | — |
| **`clever-wasm` AOT-C (`-O3 -march=native`)** | **`65.9%`** (`1.518×`) — **#1 AOT** | **`78.3%`** (`1.278×`) | `4W / 9T / 85L` |
| **`clever-wasm` JIT (`v0.1.1`)** | **`61.8%`** (`1.618×`) — **#1 JIT** | **`73.4%`** (`1.362×`) | — |
| `WAMR 2.4.6` LLVM AOT (`--cpu=znver4 -O3`) | `61.0%` (`1.638×`) | `73.6%` (`1.359×`) | `34W / 30T / 34L` |
| `Wasmer 7.6.0` (`--llvm`) | `58.1%` (`1.720×`) | `70.9%` (`1.411×`) | **`37W / 38T / 23L`** |
| `Node 26.15.0` (V8 TurboFan `--no-liftoff`) | `58.1%` (`1.723×`) | `69.4%` (`1.441×`) | **`51W / 22T / 25L`** |
| `Wasmer 7.6.0` (`--cranelift`) | `52.2%` (`1.916×`) | `61.4%` (`1.628×`) | **`82W / 15T / 1L`** |
| `Wasmtime 48.0.11` (Cranelift) | `52.0%` (`1.923×`) | `60.6%` (`1.651×`) | **`77W / 17T / 4L`** |
| `Bun 1.4.5` (JSC OMG) | `30.1%` (`3.321×`) | `33.4%` (`2.997×`) | **`97W / 0T / 1L`** |

*\*Why split out the 79 portable-ISA tests? Native C on Zen 5 uses dedicated hardware instructions absent from the WebAssembly ISA (`AES-NI`/`VAES` for `ipcrypt` & `aegis`, `SHA-NI` for `sha256`/`hmac`/`slh-dsa`, and 256/512-bit `AVX2`/`AVX-512` for `argon2`). On those 19 hardware-ISA tests, even AOT-C (`clang -O3 -march=native`) caps at `36.7%` of native (`clever-wasm` JIT: `34.2%`, Wasmer LLVM: `30.2%`). On the remaining **79 portable-ISA tests** (Curve25519, Ed25519, ChaCha20, Salsa20, Poly1305, BLAKE2b, Keccak/SHA-3, Scrypt, SipHash, ML-KEM, ML-DSA), **`clever-wasm` AOT-C reaches `98.6%` of native C and `clever-wasm` JIT reaches `94.1%` of native C**. Full methodology: [`docs/LIBSODIUM.md`](docs/LIBSODIUM.md).*

---

## 3. Real Linux 7.3.8 (`unkernel.wasm`) Boot & Guest Benchmarks

Booting [`unkernel`](https://unkernel.dev) (`unkernel.wasm`, 12.73 MiB: Linux 7.3.8 + Zig `kwemu` AArch64 emulator + BusyBox v1.37.0, 256 MiB guest RAM) natively on Apple M5 Max — **15,849 / 15,849 functions (100%)** compiled to `12.58 MiB` ARM64 code with `0` traps and `0` panics. Details: [`docs/UNKERNEL.md`](docs/UNKERNEL.md) & [`docs/CLEVERBOX_4MODE.md`](docs/CLEVERBOX_4MODE.md).

| Metric (3-run median, 256 MiB guest RAM) | `clever-wasm` + ARM64 `kwemu` JIT | Node / V8 (`--experimental-wasm-jspi`) | Speedup vs V8 | Peak RSS (CW vs V8) |
|---|---:|---:|---:|---:|
| **Pure Linux boot-to-prompt (`_start` → `# `)** | **`29.27 ms`** | `143.31 ms` | **`4.90×` faster** | **`119.7`** vs `215.4 MiB` |
| `ash` 5,000-iter shell loop | **`193.06 ms`** | `245.56 ms` | `1.27×` | **`120.4`** vs `231.6 MiB` |
| `seq 1 5000 \| sort -nr \| head -n 1` | **`131.80 ms`** | `189.25 ms` | `1.44×` | **`120.5`** vs `244.4 MiB` |
| `dd` 4 MiB `\| gzip -c \| wc -c` | **`112.27 ms`** | `154.94 ms` | `1.38×` | **`120.1`** vs `237.2 MiB` |
| `dd` 4 MiB `\| sha256sum` | **`53.77 ms`** | `85.50 ms` | `1.59×` | **`119.9`** vs `219.0 MiB` |
| **All 4 BusyBox guest benches combined** | **`397.48 ms`** | `493.52 ms` | **`1.24×` faster** | **`121.1`** vs `251.4 MiB` (**`2.08×` lower**) |

---

## 4. Memory & Binary Footprint (Peak RSS)

The verified compiler and VM core perform **0 dynamic heap allocations and 0 GC** — all host buffers are flat and fixed-size. Measured across all **152 real-world `wasm.fyi` modules** and across **whole-process CLI spawns** (`posix_spawn` to exit, `wait4 ru_maxrss` on Linux / `/usr/bin/time -l` on macOS).

<p align="center">
  <img alt="clever-wasm Memory Footprint (Peak RSS across 152 wasm.fyi workloads and CLI workloads)" src="docs/charts/memory-footprint.png" width="100%">
</p>

### `wasm.fyi` 152-Workload Peak RSS (AMD EPYC Zen 5, Linux x86_64)
| Engine | Median Peak RSS | Mean Peak RSS | p95 Peak RSS | Max Peak RSS |
|---|---:|---:|---:|---:|
| **`clever-wasm` JIT (`v0.1.1`)** | **`6.15 MiB`** | **`8.03 MiB`** | **`14.39 MiB`** | **`91.38 MiB`** |
| `Wasmtime 51` (Cranelift) | `11.39 MiB` *(1.85×)* | `15.53 MiB` | `41.86 MiB` *(2.91×)* | `96.05 MiB` |
| `Wago Railshot` | `13.90 MiB` *(2.26×)* | `14.40 MiB` | `18.80 MiB` | `97.63 MiB` |
| `wazero` compiler | `30.36 MiB` *(4.94×)* | `32.97 MiB` | `79.81 MiB` *(5.55×)* | `282.33 MiB` |
| `V8 TurboFan` | `62.20 MiB` *(10.1×)* | `65.50 MiB` | `79.35 MiB` *(5.51×)* | `145.40 MiB` |

*(On Apple M5 Max across the same 152 workloads: **`clever-wasm` JIT (`v0.1.1`) `5.48 MiB`** median / **`13.20 MiB`** p95 vs `Apple JSC OMG` `13.60 MiB` vs `V8 TurboFan` `55.10 MiB` — **`10.1×` less than V8**.)*

### Whole-Process CLI Peak RSS & Binary Size (Linux x86_64 / macOS ARM64)
| Workload / Metric | `clever-wasm` JIT | `clever-wasm --interp` | `Wasmtime` (Cranelift) | `Wasmtime` (Winch) | `Node.js` (V8) |
|---|---:|---:|---:|---:|---:|
| `empty.wasm` (Linux x64) | **`2.8 MiB`** | **`2.1 MiB`** | `21.5 MiB` | `22.1 MiB` | `48.6 MiB` |
| `hello.wasm` WASI P1 (Linux x64) | **`2.9 MiB`** | **`2.1 MiB`** | `22.6 MiB` *(7.8×)* | `23.5 MiB` | `52.3 MiB` *(18×)* |
| `gemm` PolyBench (Linux x64) | **`3.8 MiB`** | **`2.3 MiB`** | `24.6 MiB` | `25.0 MiB` | `51.3 MiB` |
| `regex-lite` (Linux x64) | **`4.9 MiB`** | **`2.8 MiB`** | `27.5 MiB` | `25.3 MiB` | `55.2 MiB` |
| `wasmparser` 700 KB (Linux x64) | **`11.7 MiB`** | **`7.6 MiB`** | `86.4 MiB` *(7.4×)* | `36.7 MiB` | `105.7 MiB` *(9.0×)* |
| `wasmparser` 700 KB (macOS ARM64) | **`12.1 MiB`** | **`8.4 MiB`** | — | — | `138.0 MiB` *(11.4×)* |
| **Stripped CLI binary** *(arm64 / x64)* | **`1.6 / 2.9 MiB`** | *(same binary)* | `45.9 MiB` *(x64)* | *(same binary)* | `89.1 / 62.6 MiB` |

*(Full whole-process startup & RSS methodology: [`docs/WASM_FYI_25_OF_25.md`](docs/WASM_FYI_25_OF_25.md).)*

---

<details>
<summary><strong>Archive: 10-Workload Microbenchmark Suite (13 Engines, M5 Max &amp; Zen 5)</strong></summary>

Measured across 5 rotated launches of per-launch median warm latency in **µs** (41 timed calls after 100 ms warmup; 1,300/1,300 cells exact). Raw logs: [`bench_latest/RESULTS_M5MAX.md`](bench_latest/RESULTS_M5MAX.md) · [`bench_latest/RESULTS_ZEN5.md`](bench_latest/RESULTS_ZEN5.md).

<p align="center">
  <img alt="clever-wasm Apple M5 Max and AMD EPYC Zen 5 microbenchmark geomean chart" src="docs/charts/m5max-zen5.png" width="100%">
</p>

#### Headline Geomean vs `wasmtime-speed` (lower is faster)
| Engine | Apple M5 Max (ARM64) | AMD EPYC Zen 5 (x86_64) |
|---|---:|---:|
| **`clever-jit`** | **`0.69×`** *(10W/0T/0L)* | **`0.79×`** *(#1 JIT)* |
| `v8-node` (TurboFan) | `0.86×` | `0.85×` |
| `v8-deno` (TurboFan) | `0.90×` | `0.91×` |
| `jsc-bun` (JSC OMG) | `0.91×` | `0.95×` |
| `wasmtime-speed` (51.0.1) | `1.00×` | `1.00×` |
| `clever-aot` (`clang 21` / `gcc 16`) | `0.87×` | `0.46×` |
| `wasmi` (`2.0.5`) | `6.80×` | `6.81×` |

#### Apple M5 Max — Full 13-Engine Table (µs)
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

#### AMD EPYC 9B45 (Zen 5) — Full 13-Engine Table (µs)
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

</details>

---

## Reproduction

```sh
# Build & verify ARM64 JIT (Apple Silicon) + 4-mode stress suite
tools/build_jit.sh --no-bench --fuzz 400 --stress 400

# Build & verify x86_64 JIT (Linux)
tools/build_jit_x86_64.sh

# Build CLI + run WASI P1/P2 & Wasm 3.0 spec suites
tools/build_cli.sh
python3 tests/conformance/test_wasi_p2.py
python3 tests/conformance/run_wasm3_spec.py

# Re-verify all 31 formal proof files from an empty cache
tools/verify_all_proofs.sh
```
