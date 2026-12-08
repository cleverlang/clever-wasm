### Reading the numbers

- **Bar.** The brief's target is wasmtime 28.0.1 (Cranelift, default `Config`), a production optimizing
  JIT. AOT-C (the C that `clever_wasm_aot_emit_c` prints, compiled by `clang -O3 -march=native`) is
  reported as measured.
- **Sources of the code excerpts.**
  - JIT: `tools/jit_disasm.sh`.
  - wasmtime: `bench/rust_runner/target/release/wasm_ref_bench dump-cwasm <wasm> <out>`, then
    `llvm-objdump -d <out>`. This is the same engine configuration that is timed.
  - AOT-C: `objdump -d` of the benchmark executables.
- **Checks the JIT makes that wasmtime does not.**
  - Every memory access is bounds-checked: `cmp ea, MEMLIM; b.gt`, plus an `add` when the offset is
    non-zero. This is the CVE-2026-34971 defense proven in `src/jit_laws.clvr` §2.
  - wasmtime's loads and stores have no check (for example `ldr w3, [x5, w3, uxtw]`). It reserves
    address space with guard pages behind each 32-bit memory, so an out-of-bounds access faults, and it
    turns the fault into a trap.
  - Every function entry checks the verified interpreter's exact limits: 256 call frames and 4096
    value-stack words (`cmp x24` / `cmp x25`). Each call moves both counters with an `add`/`sub` pair, so
    the JIT traps exactly where the interpreter does, which the differential suite checks.
  - wasmtime compares `sp` against a stack limit (5 instructions) in the prologues of fib, sha256 and
    both quicksort functions, and not in sieve, crc32, memscan or bsearch.
- **Rewrites wasmtime does not make.** Pure if/else arms become `csel` (`src/jit_laws.clvr` §7):
  - crc32's data-dependent branch and bsearch's lo/hi update become branchless, as they are in
    clang's code (`tst`+`csel`, and `csel`/`csinc`).
  - Cranelift keeps both branches: `tbnz` in crc32, `b.eq`/`b.lt` in bsearch.
- **What still differs from clang's code.**
  - *fib:* the AOT-C function has no call-depth or stack check at all, so its recursion depth is
    bounded only by the native stack. It is two recursive `bl`s behind a three-store prologue. The JIT
    and wasmtime both pay for stack-exhaustion checks.
  - *crc32:* clang also fully unrolls the 8-step bit loop and hoists the bounds check out of the byte
    loop.
- **Machine load.** The machine is shared with other work; the load average at the start and end of
  the run is printed above. The statistic is the minimum over launches of each launch's median, which
  removes most interference, and the spread table shows how much remained.
