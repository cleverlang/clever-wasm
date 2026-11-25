# `clever-wasm` Benchmarks

Honest, reproducible benchmarks of `clever-wasm` against **Rust `wasmi 0.40`** (production register-based interpreter) and **Rust `wasmtime 28`** (production Cranelift JIT), measured on a quiet 64-vCPU Linux x86_64 host.

Raw machine-readable JSON and stdout logs live in [`bench/results/latest.json`](bench/results/latest.json) and [`bench/results/raw_run.log`](bench/results/raw_run.log).

---

## Methodology & Hardware

- **Host:** Linux 7.0.0 x86_64 (`Intel(R) Xeon(R) CPU @ 2.80GHz`, 64 vCPUs, 1-minute loadavg `2.38 -> 2.69` across 64 cores = `< 5%` host utilization).
- **Compilers:**
  - `clever-wasm` C11 (`dist/clever_wasm.c`) and AOT-C output: `clang 18.1.3 -std=c11 -O3 -march=native`
  - Rust `wasmi 0.40` & `wasmtime 28`: `rustc` `--release` with `opt-level = 3`, `lto = "fat"`, `codegen-units = 1`
- **Metric:** Single-threaded median wall-clock latency (`clock_gettime(CLOCK_MONOTONIC)` / `std::time::Instant`) after warmup. Ratio = `clever-wasm / competitor` (**`< 1.00x` means `clever-wasm` is faster**; within 5% is a tie).
- **Correctness check:** Every benchmark asserts **100% bit-exact output equality** across all 4 engines (`clever-wasm` interpreter, `clever-wasm` AOT-C, `wasmi`, and `wasmtime`).

> **Important architectural disclosures (apples vs. oranges):**
> 1. **Interpreter vs. JIT:** `wasmi` and `clever-wasm` interpreter are bytecode interpreters; `wasmtime` is a native Cranelift JIT compiler.
> 2. **Interpreter architecture & fuel metering:** `wasmi 0.40` uses a **register-based VM** with tail-call / threaded dispatch and no fuel metering enabled in its default `Store`. `clever-wasm`'s interpreter is a portable, `@noabort(strict)` **stack-based VM** with **per-instruction deterministic fuel metering** and explicit bounds checks on every workspace access inside a single caller-owned `vmBuf` slice.
> 3. **AOT-C vs. JIT:** `clever-wasm` AOT-C translates validated Wasm into zero-UB C11 compiled ahead-of-time by LLVM (`clang -O3 -march=native`, with runtime linear memory bounds checks and safe division helpers, but without per-instruction fuel metering), whereas `wasmtime` compiles on-the-fly with Cranelift (optimizing for fast compile time).

---

## 1. Module Parse + Full Validation Speed

Compares `clever_wasm_validate` (zero-heap stack state, full Wasm 2.0 type/stack/UTF-8/alignment/LEB128 validation) against `wasmi::Module::new` (parse + validate + bytecode lowering) and `wasmtime::Module::validate` (Rust `wasmparser` validate-only).

| Module | Size | Iters | `clever-wasm` | `wasmi 0.40` | Ratio vs `wasmi` | `wasmtime 28` (`wasmparser`) | Ratio vs `wasmtime` | Verdict |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `small_fib` | 61 B | 2,000 | **2.19 us** | 3.05 us | **0.72x** | 2.27 us | **0.96x** | **Win** / Tie |
| `medium_sha256` | 852 B | 1,000 | 20.96 us | **8.18 us** | 2.56x | **5.29 us** | 3.96x | **Loss** |
| `large_clever_wasm` (`dist/clever_wasm.wasm`, 200 funcs) | 213,920 B | 100 | 7,153.25 us | **3,283.26 us** | 2.18x | **1,317.88 us** | 5.43x | **Loss** |

**Analysis:**
- On tiny modules (`61 B`), `clever-wasm`'s zero-heap stack allocation avoids `malloc`/Vec setup and beats `wasmi` (`0.72x`) while tying `wasmtime` (`0.96x`).
- On medium and large modules (`852 B` – `214 KB`), `clever-wasm` trails `wasmi` by `2.2x–2.6x` and `wasmtime`/`wasmparser` by `4.0x–5.4x`. Two clear causes: (1) `ValState` (`~14 KiB`) is zero-initialized on stack per call, and (2) `validateFunctionBody` dispatches opcodes via a chained `if / else if` ladder rather than a dense jump table.

---

## 2. Execution Speed: Interpreter & AOT-C vs. `wasmi` & `wasmtime`

All 7 workloads compile from standard WAT via `wat2wasm` and run the exact same `.wasm` bytes across all 4 engines.

| Workload | Exact Result | Fuel Used (insns) | `clever-wasm` Interp | `wasmi 0.40` (Interp) | Interp Ratio (`cw / wasmi`) | `clever-wasm` AOT-C (`clang -O3`) | `wasmtime 28` (Cranelift JIT) | AOT Ratio (`aot / wasmtime`) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `fib(28)` | `317811` | 10,798,795 | 307,976.6 us | **24,915.3 us** | 12.36x *(Loss)* | **1,999.0 us** | 2,234.9 us | **0.89x (Win)** |
| `sieve(50000)` | `5133` | 2,430,872 | 62,933.8 us | **2,082.8 us** | 30.22x *(Loss)* | **114.5 us** | 165.0 us | **0.69x (Win)** |
| `sha256(64 blks)` | `4113636260` | 606,938 | 17,126.5 us | **547.4 us** | 31.29x *(Loss)* | **19.0 us** | 20.3 us | **0.94x (Win)** |
| `crc32(16 KiB)` | `1786597540` | 3,047,847 | 77,206.4 us | **3,300.9 us** | 23.39x *(Loss)* | **153.2 us** | 617.1 us | **0.25x (Win)** |
| `quicksort(4096)` | `4294314961` | 1,290,720 | 35,023.8 us | **1,519.5 us** | 23.05x *(Loss)* | 256.3 us | **231.2 us** | 1.11x *(Loss)* |
| `memscan(32 KiB)` | `1830324660` | 278,542 | 7,361.6 us | **236.3 us** | 31.16x *(Loss)* | **5.6 us** | 8.0 us | **0.70x (Win)** |
| `bsearch(16384x4000)` | `32681200` | 1,818,129 | 48,466.2 us | **1,796.8 us** | 26.97x *(Loss)* | **304.2 us** | 324.9 us | **0.94x (Win)** |

---

## 3. Honest Summary of Wins, Ties, and Losses

### Wins
- **AOT-C vs. `wasmtime 28` Cranelift JIT (6 of 7 workloads):** `clever_wasm_aot_emit_c` lowers stack slots to scalar C locals (`uint64_t s0..s31`) with direct structured `goto` control flow and inline bounds-checked memory helpers. LLVM (`clang -O3 -march=native`) promotes all virtual stack slots into x86_64 registers and optimizes inner loops aggressively — reaching **4.0× faster** on `crc32` (`0.25x`), **1.45× faster** on `sieve` (`0.69x`), **1.43× faster** on `memscan` (`0.70x`), and **6–11% faster** on `fib`, `sha256`, and `bsearch`.
- **Tiny-module validation (`61 B`):** Zero-heap stack state beats `wasmi` (`0.72x`) and ties `wasmtime` (`0.96x`).

### Honest Losses
- **Interpreter vs. `wasmi 0.40` (all 7 workloads, `12.4x–31.3x` slower):** `clever-wasm` interpreter executes ~35–42M Wasm instructions/sec (~25–28 ns/insn) versus `wasmi 0.40`'s register-based tail-call threaded interpreter. The gap comes directly from:
  1. Stack-machine bytecode (~2–3× more instructions per loop than `wasmi`'s register-machine IR),
  2. Portable `if / else if` dispatch instead of computed-goto / `musttail` indirect threading,
  3. Per-instruction deterministic fuel decrement + explicit slice bounds checks on every `vmBuf` stack read/write under `@noabort(strict)`.
- **Medium/large validation (`2.2x–5.4x` slower than `wasmi`/`wasmtime`):** `wasmparser` uses a dense match jump table with zero-copy cursors; `clever-wasm` clears its ~14 KiB stack `ValState` and dispatches via `if/else` chains.
- **`quicksort` AOT-C (`1.11x` slower than `wasmtime`):** `wasmtime` eliminates bounds checks on 4 GiB guarded linear memory via virtual-memory guard pages (`SIGSEGV` handler), whereas `clever-wasm` AOT-C keeps explicit portable software bounds checks on every load/store in the hot partition loop.

---

## Reproducing

```bash
# Build Rust reference runner (wasmi + wasmtime)
cd bench/rust_runner && cargo build --release && cd ../..

# Run all validation + execution benchmarks
python3 bench/bench_all.py
```
