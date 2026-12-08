# Apple Silicon benchmark

From the repository root, run the following with a stable Rust toolchain (1.97+), Python 3.11+, a C11 compiler and WABT on PATH.

```sh
python3 bench_latest/run.py
python3 bench_latest/run.py --rounds 8 --clever-jit-bin /path/to/jit-bench
```

The second command includes the supplied executable as a fifth engine. For each sample the harness invokes it with this argument vector.

```text
jit-bench exec FILE.wasm EXPORT 1 I32_ARG
```

The worker loads and compiles the supplied module, instantiates it once, warms up once, times one call on that same instance with a monotonic clock, and exits zero on success. Write `jit_ns=<positive nanoseconds> res=<unsigned i32 decimal>` to stdout. The optional `warm=<unsigned i32 decimal>` field checks the warmup value too. A trap or setup failure must exit nonzero. Every workload has one i32 argument and one i32 result.

The Python driver reads the seven original WAT programs and their archived golden outputs from `bench/`. It compiles those and the three additions with `wat2wasm`. Each worker sees the same module bytes. Eight rounds give each built-in engine two turns at each order position per workload. The JSON retains each raw timing, the sample schedule, input and binary hashes, and toolchain versions. The driver publishes the reports after all measured values pass.

The ChaCha20 checksum folds every little-endian word in 32 successive blocks with the RFC test key and nonce, starting at counter 1. Its golden value was checked against OpenSSL. The matrix checksum includes all 576 dot products and was checked with scalar Python. The JSON reference scans the generated document with a regular expression that consumes quoted strings whole. [ChaCha20 block function and test vector](https://www.rfc-editor.org/rfc/rfc8439.html#section-2.3.2)

The release pins are recorded in the manifest and lockfile. The checked-in M5 Max run used the stable registry versions on December 8, 2026. [Wasmtime](https://crates.io/crates/wasmtime/51.0.1) · [wasmi](https://crates.io/crates/wasmi/2.0.5)
