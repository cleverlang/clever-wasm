# Round 2 exported-state verification

On December 8, 2026, all seven tested configurations agreed with the expected return values, exported globals, and memory hashes for a fixed journal program on the Apple M5 Max. The requested 25,000-module compiler stress campaign was outside this run.

## Exported state

The program appends a signed amount to a journal in one memory, copies the four-byte entry into a second memory, and updates two mutable globals. It returns the previous total and the journal offset. Each configuration ran the same three calls on one instance.

| Amount appended | Returned (previous total, byte offset) | Exported count | Exported total |
|---:|---:|---:|---:|
| 7 | (0, 0) | 1 | 7 |
| 0 | (7, 4) | 2 | 7 |
| −3 | (7, 8) | 3 | 4 |

The test checks the length and 64-bit FNV-1a hash of both 65,536-byte memories after every call. The expected hashes come from independently constructed little-endian byte arrays. The zero entry checks that appending can leave the journal bytes unchanged while clearing the previous entry in the second memory and advancing the exported count.

| Configurations | Modules | Instantiations | Calls checked | State mismatches |
|---|---:|---:|---:|---:|
| Five native Cranelift settings, Pulley64, and wasmi | 1 | 7 | 21 | 0 |

The test used Wasmtime 51.0.1 and wasmi 2.0.5. The native settings were `default`, `portable_checks`, `speed_and_size`, `opt_none`, and `nan_canon_mem64` from the existing configuration matrix. The Rust test runner reported 0.02 seconds, excluding the Cargo build.

## Round 1 baseline

The default runner repeated all 10,240 distinct bounded modules in 6.12 seconds, approximately 1,674 modules per second across the full eight-configuration matrix. It recorded 81,920 instantiations, 236,656 matching return values, and 9,104 matching division-by-zero traps. There were zero wrong results or setup errors in the generated corpus. The four additional feature examples produced the same 28 passes and four documented clever-wasm loader rejections as the original run. The raw baseline counts are in `out/round2/baseline.json`.

The following command runs the exported-state test from the repository root.

```sh
cargo test --release --locked --manifest-path diff_test/Cargo.toml \
  --target-dir out/target state_test::exported_journal_state -- --exact --nocapture
```
