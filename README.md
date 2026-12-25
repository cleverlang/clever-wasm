<p align="center">
  <img alt="clever-wasm — Formally verified WebAssembly 2.0/3.0 runtime" src="docs/banner.png" width="100%">
</p>

**`clever-wasm`** is a formally verified WebAssembly 2.0 / 3.0 runtime written in [CleverLang](https://cleverlang.org). Its allocation-free core includes Tier-2 SSA native **ARM64** and **x86_64 (AVX2 / AVX-512)** JITs, a strict validator, a deterministic fuel-metered interpreter and an AOT-to-C11 compiler. Choose the WASI Preview 1 & 2 CLI or the pure CleverLang Preview 1 host.

---

## Performance

> **New in `v0.2.0`:** wrong results fixed on real programs ([what and why](docs/SCORP_CORRECTNESS.md)), native exceptions, GC, tail calls and memory64 on both JITs, the same machine code on any number of threads, and a six-round JIT hillclimb: on ten microbenchmarks it now takes `0.55×` Wasmtime 51's time ([`PROGRESS.md`](PROGRESS.md)). The table below was measured on `v0.1.1`; a [rerun on all 152 workloads](docs/WASM_FYI_2026-12-25.md) found the same speed.

Pure general-purpose compilation — strict IEEE-754, zero FMA contraction, zero benchmark-specific matchers — measured on the official **`wasm.fyi` 152-workload real-world suite** plus **152 unseen `ocorp` diversified modules (304/304 bit-exact)**.

<p align="center">
  <img alt="clever-wasm wasm.fyi 152-workload benchmark on AMD EPYC Zen 5 and Apple M5 Max" src="docs/charts/wasm-fyi-152.png" width="100%">
</p>

| Platform | Public (152) | Unseen `ocorp` (152) | vs V8 TurboFan | vs Wasmtime 51 / JSC | Compile GM | Median RSS |
|---|---:|---:|---:|---:|---:|---:|
| **AMD EPYC Zen 5** *(x86_64, `v0.1.1`, idle pinned)* | **`212.02 µs`** | **`213.54 µs`** *(+0.72%)* | **`-21.7%`** | **`-32.1%`** *(Wasmtime)* | `4.63 ms` | **`6.15 MiB`** |
| **Apple M5 Max** *(ARM64, `v0.1.1`, P-core pinned)* | **`157.53 µs`** | **`157.84 µs`** *(+0.20%)* | **`-19.2%`** | **`-22.1%`** *(JSC OMG)* | `4.01 ms` *(0.33 ms Lazy)* | **`5.48 MiB`** |

*`v0.1.1` also cuts `instantiate` to `47.2 µs`, adds Lazy Tier-2 (`compile` `4.44 → 0.33 ms`, `13.5×` faster) and parallel compilation (`minijinja` `227 → 37 ms`), and ranks `#1` JIT on the 98-test `libsodium` suite (`77.3%` of Native C on `wide`, `94.1%` on portable-ISA tests, beating Wasmer LLVM, V8, WAMR LLVM AOT, and Wasmtime). Full tables & charts: **[`BENCHMARKS.md`](BENCHMARKS.md)**.*

---

## Quick Start

### 1. Run Wasm & WASI Modules (CLI)
```sh
# Build the CLI (supports core WASI Preview 1 modules & Preview 2 components automatically)
tools/build_cli.sh

# Run a WASI module with a sandboxed directory
out/clever-wasm run --dir ./data::/data app.wasm arg1 arg2

# Invoke an exported function on a WASI Preview 2 component
out/clever-wasm run --invoke 'ns:pkg/api#greet' component.wasm -- '"world"'
```

On Apple Silicon, the standalone Preview 1 runner uses CleverLang 0.4 with
`Jit.callGuardedVm` and guarded memory. Put `clever` on `PATH` or set `CLEVER_BIN`.
No C host or generated C is needed.

```sh
tools/build_cli.sh --pure
out/clever-wasm-pure run --interp app.wasm -- arg1 arg2
CLEVER_ROOT=/path/to/modules out/clever-wasm-pure run --jit --stats app.wasm -- arg1 arg2
```

Use a relative module path under `CLEVER_ROOT` (default: current directory).
The guest gets standard streams, its arguments and an empty environment.
`--dir .` explicitly grants file access under that root. The pure host supports
command modules up to 32 MiB and a 64 MiB linear-memory buffer. It defaults to
the interpreter. `--stats` writes to stderr. For a zero-argument compute
export returning an i32 or i64, use `--invoke NAME` before the module path.
The host lives in `cli/` so its capabilities are not part of the library.

### 2. Test & Verify Locally
```sh
# Build JIT + run differential conformance & fuzzing vs verified interpreter
tools/build_jit.sh --no-bench --fuzz 400      # Apple Silicon (ARM64)
tools/build_jit_x86_64.sh                     # Linux x86_64

# Run WASI Preview 2 & official Wasm 3.0 spec suites
python3 tests/conformance/test_wasi_p2.py
python3 tests/conformance/run_wasm3_spec.py

# Re-verify formal proofs from empty cache
tools/verify_all_proofs.sh
```

### 3. Embed in C11 (`-ffreestanding -nostdlib`)
```c
#include "dist/clever_wasm.h"

static uint64_t vm_buf[1 << 20];
static uint8_t  guest_mem[1024 * 1024];

clever_wasm_validate(wasm_bytes, wasm_len);
clever_wasm_load(wasm_bytes, wasm_len, vm_buf, 1 << 20, guest_mem, sizeof(guest_mem));
uint32_t fn = clever_wasm_find_export(wasm_bytes, wasm_len, vm_buf, 1 << 20, (const uint8_t *)"fib", 3);

uint64_t args[1] = { 20 }, res[1] = { 0 };
clever_wasm_call(vm_buf, 1 << 20, guest_mem, sizeof(guest_mem), fn, args, 1, 1, 1000000ULL, res, 1);
```

---

## Safety & Spec Coverage

- **Zero traps, zero `unsafe`, zero heap in the runtime core:** both JITs use `@noabort(strict)` and `--require-noabort`. The standalone host allocates the buffers it lends to the core.
- **1,792 formal proofs:** Machine-checked CaDiCaL LRAT `bv` + Lean 4 proofs across all **38** law files (`0` failed, `0` vacuous). Run them yourself with `tools/verify_all_proofs.sh`.
- **Wasm 2.0 & 3.0 conformance:** `63,583` official `WebAssembly/spec` assertions passing (`0` fail) — `simd128`, `relaxed-simd`, `wide-arithmetic`, `tail-call`, `multi-memory`, `memory64`, `GC`, `exceptions`, `stack-switching`, and Component Model.
- **Differential fuzzing on `v0.2.0`:** `126,156` ARM64 and `137,082` x86_64 calls, plus `171,012` calls in the 4-mode stress suite. Earlier versions also ran `520,000+` `wasm-smith` modules (`0` disagreements vs interpreter, V8, and Wasmtime).

---

## Real-World Showcase & Docs

- **[`BENCHMARKS.md`](BENCHMARKS.md)** — Full `wasm.fyi`, `libsodium` (106/106 native), `unkernel`, and memory tables.
- **[`VERIFICATION.md`](VERIFICATION.md)** — Proof inventory, safety gates, `wasm-smith` fuzzing, and mutation testing.
- **[`docs/DESIGN.md`](docs/DESIGN.md)** — Architecture, validator specification, and trap codes.
- **[`docs/UNKERNEL.md`](docs/UNKERNEL.md)** & **[`docs/CLEVERBOX_4MODE.md`](docs/CLEVERBOX_4MODE.md)** — Booting real Linux 7.3.8 (`unkernel.dev`) in `29.3 ms` (`4.9×` faster than V8) and optional macOS CleverBox (Omarchy + Apple Metal 3D across Wasm, ARM64 SFI, AOT Zero-JIT, and Hypervisor).
