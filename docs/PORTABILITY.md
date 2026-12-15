# Host portability

clever-wasm's verified JITs are plain CleverLang-generated C plus a small hand-written host
runtime. This page lists the supported hosts, what each one does differently, and how to
build on it. (GitHub issue #4: Linux / Android ARM64 host support.)

| Host | JIT | Code buffer (W^X) | Guard traps | Interpreter alias | `unkernel_host` |
|---|---|---|---|---|---|
| Apple Silicon macOS | ARM64 (`jit/jit_host.c`) | `MAP_JIT`, per-thread `pthread_jit_write_protect_np` | `SIGSEGV` + `SIGBUS`, `__ss.__pc` / `__x[0]` | lazy `mach_vm_remap` | yes, with the kwemu host-JIT bridge |
| Linux AArch64 (glibc, musl) | ARM64 (`jit/jit_host.c`) | `mmap(RW)`, compile, then `mprotect(R-X)` + `__builtin___clear_cache` | `SIGSEGV` (`SA_SIGINFO`/`SA_ONSTACK`, chained), `uc_mcontext.pc` / `regs[0]` | second `MAP_SHARED` view of a memfd | yes, kwemu bridge reports `caps=0` |
| Android AArch64 (Bionic) | same source as Linux AArch64 | same | same; non-JIT faults are chained to the previous handler (debuggerd) | same (`syscall(SYS_memfd_create)`, any API level, kernel >= 3.17) | same as Linux AArch64 |
| Linux x86_64 (AMD Zen 5) | x86_64 (`jit/jit_host_x86_64.c`) | `mmap(RW)`, then `mprotect(R-X)` | `SIGSEGV`, `REG_RIP` / `REG_RAX` | guard widened around interpreter calls | yes, `jit/fiber_x86_64.S`, kwemu bridge reports `caps=0` |

No host ever maps a page writable and executable at once, except Darwin's `MAP_JIT`. Darwin
enforces W^X there per thread in hardware.

## ARM64 on Linux and Android (`jit/jit_host.c`)

* **Code image.** `code_map` reserves the image `PROT_READ|PROT_WRITE` (`MAP_NORESERVE`,
  `MADV_NOHUGEPAGE`). The verified compiler writes it, then `code_publish` flips the whole
  mapping to `PROT_READ|PROT_EXEC` once and runs `__builtin___clear_cache` over the emitted
  bytes (`DC CVAU` / `IC IVAU` / `ISB`). The image is immutable afterwards, so the per-module
  cache (`jit/jit_cache.c`) shares it between instances exactly as on macOS.
* **Guard-page traps.** Linear memory sits at the start of an 8 GiB + 64 KiB `PROT_NONE`
  reservation. Native loads and stores that leave the active pages fault with `SIGSEGV`.
  The handler rewrites a fault into Wasm trap 4 (`TRAP_MEM_OOB`) only when the faulting PC is
  inside the running image and the address is inside that instance's reservation. It does
  this by setting `x0 = 4` and `pc = trap exit`, the same semantics as the macOS handler.
  JIT code addresses memory through `x27` (base) and the context through `x28`. Every other
  fault goes to the previously installed handler, or to `SIG_DFL`.
* **Linear memory.** The first `mem_len` bytes of the reservation are a `MAP_SHARED` view of
  a sparse memfd. Pages are `mprotect`ed to `PROT_READ|PROT_WRITE` as memory grows, with
  `MADV_NOHUGEPAGE` to keep RSS low. A second, fully writable view of the same memfd is
  the interpreter's alias: the verified interpreter zeroes grown pages before publishing the
  new size, and the alias lets it do so without ever lifting the guard native code relies on,
  even when an import re-enters native code. `cw_jit_reset` releases the dirty pages with
  `MADV_REMOVE`.
* **Requirements.** The kernel must allow `memfd_create(2)` (Linux >= 3.17, and not blocked by
  a seccomp filter; Android's app filter allows it) and `mprotect(PROT_EXEC)` on anonymous
  memory. The SELinux `execmem` permission covers this for Android apps. If `memfd_create`
  is refused, `cw_jit_init` fails cleanly (returns -1). It does not fall back to a weaker guard.
* **Toolchain.** Feature macros come from the file itself (`_GNU_SOURCE` off Apple). The
  `clang loop unroll(full)` hint is applied only under clang. Tested with Apple clang,
  clang 19 (Debian), clang 21 (Alpine; Termux/Bionic, `aarch64-linux-android24`) and clang 23
  (Arch, x86_64). clang 10 (Ubuntu 20.04) fails `-Werror` because it cannot honour the
  pre-existing `unroll(full)` hint, so use clang >= 19. GCC is untested. On Bionic the test
  drivers' `strtok` deprecation stays a warning; the host runtime itself is `-Werror` clean.

## x86_64 on Linux (`jit/fiber_x86_64.S`, `jit/unkernel_host.c`)

* `cw_fiber_switch(void **save_sp, void *new_sp)` follows the SysV AMD64 ABI. It saves
  `rbx, rbp, r12-r15`, the MXCSR control bits and the x87 control word in a 64-byte,
  16-byte-aligned frame, stores `rsp`, and resumes the target fiber. `save_sp == NULL`
  abandons a dead fiber. `cw_fiber_trampoline` starts a new fiber by calling `rbx(r12)` on an
  aligned stack. The object carries `.note.GNU-stack`, so the stack stays non-executable.
* `unkernel_host.c` uses the x86_64 JIT API (`x86_64_jit.h`). The x86_64 JIT keeps call
  depth and value-stack use in `ctx->depth` / `ctx->vfp`, while the ARM64 JIT keeps them in
  registers. `switch_to` therefore saves and restores those fields per fiber, and a freshly
  forked task starts at depth 0 instead of stacking on its creator's depth. The x86_64 host
  has no `cw_jit_set_mem_pages`, so the runner sizes guest RAM the way the x86_64
  `memory.grow` does.

## The kwemu host-JIT bridge

`jit/unkernel_kwemu_jit.c` compiles hot guest AArch64 blocks to native ARM64 inside the
Darwin `MAP_JIT` image, so it is built only on Apple Silicon. On other hosts
`kw_host_jit_caps()` returns 0 and the guest's kwemu interpreter runs every block, exactly
like `--no-kwemu-jit` on macOS. Boots and guest output are identical either way. Only the
guest-side speed of hot user code differs.

## Building

```sh
# Apple Silicon macOS or Linux/aarch64 (glibc / musl): verified ARM64 JIT + drivers + runner
CLEVER_BIN=/path/to/clever bash tools/build_jit_bin.sh    # out/jit_test, out/jit_bench
CLEVER_BIN=/path/to/clever bash tools/build_unkernel.sh   # out/unkernel_host

# Linux x86_64: verified x86_64 JIT + fiber_x86_64.S runner
CLEVER_BIN=/path/to/clever bash tools/build_unkernel.sh   # out/unkernel_host
```

**x86_64 at HEAD `ea71cb2`:** `clever c src/jit_x86_64_api.clvr` does not compile at this commit.
The merge dropped `JitState.fpCallerEnd` from the shared `src/arm64_state.clvr`, while
`src/x86_64_*.clvr` still use it. Until `src/` is fixed, emit the x86_64 JIT from the Zen 5
parent commit. Its x86-specific sources (`x86_64_*.clvr`, `jit_x86_64_*.clvr`) and the
interpreter are identical to HEAD; only the shared `arm64_state.clvr` and `jit_cfg.clvr` differ:

```sh
mkdir -p out/x86_src && git archive e9981bc src | tar -x -C out/x86_src
CLEVER_BIN=/path/to/clever X86_SRC=out/x86_src/src bash tools/build_unkernel.sh
```

The Zen 5 receipts below used C emitted this way with CleverLang 0.3.1 on macOS (0 trap sites,
`--require-noabort`) and compiled on the Linux box. Running the script's `emit()` step on the
Linux box itself reached the CleverLang call, but the only Linux compiler there (0.3.0) was
OOM-killed. That step has therefore not completed end-to-end on Linux.

`CLEVER_BIN` is optional when the generated C already exists: `$JIT_OUT/jit/cw_{interp,jit}.{c,h}`
for ARM64, or `$JIT_OUT/jit_x86_64/cw_{interp,jit_x86_64}.{c,h}` for x86_64. That lets you
generate the C on a Mac and build on a Linux box without CleverLang. `JIT_OUT` (default `out`)
keeps one output root per host OS. `CC` and `CPU_FLAGS` (default `-mcpu=native` /
`-march=native`) cover cross builds. `X86_SRC` selects the CleverLang source root for the
x86_64 JIT.

## Verification receipts (2026-12-16)

`tests/conformance/run_jit_diff.py`: ARM64 JIT against the verified interpreter, bit-exact
status, results, memory and globals.

| Host | calls | agree | disagreements | OOB guard traps (status 4) |
|---|---|---|---|---|
| macOS 27.3, Apple Silicon | 58,990 | 58,990 | 0 | 1,508 |
| Linux 7.2 aarch64, glibc 2.41, clang 19 (OrbStack) | 58,990 | 58,990 | 0 | 1,508 |
| Linux 7.2 aarch64, musl (Alpine 3.23), clang 21 (OrbStack) | 58,990 | 58,990 | 0 | 1,508 |
| Android Bionic aarch64 (termux-docker, `/system/bin/linker64`), clang 21, API 24 | 58,990 | 58,990 | 0 | 1,508 |

A W^X audit on Linux aarch64 (glibc and Bionic) compiles a module, takes an OOB guard trap (rc 4) and scans
`/proc/self/maps`. It finds 0 writable+executable mappings: the image is `r-xp`, linear
memory is the memfd (`rw-s` active, `---s` guard).

Booting real Linux 7.3.8 (`unkernel.wasm`, BusyBox initramfs) to a shell, running commands,
then `poweroff -f`:

| Host | JIT | native funcs | JIT time | boot-to-prompt | peak RSS | exit |
|---|---|---|---|---|---|---|
| macOS 27.3 Apple Silicon (kwemu JIT) | ARM64 | 15931/15932 | 3.9 s | 51 ms | 124 MiB | 0 |
| macOS 27.3 Apple Silicon (`--no-kwemu-jit`) | ARM64 | 15931/15932 | 4.3 s | 51 ms | 123 MiB | 0 |
| Linux aarch64 glibc (OrbStack) | ARM64 | 15931/15932 | 4.1 s | 63 ms | 122 MiB | 0 |
| Linux aarch64 musl (OrbStack) | ARM64 | 15931/15932 | 4.2 s | 53 ms | 122 MiB | 0 |
| Android Bionic aarch64 (termux-docker) | ARM64 | 15931/15932 | 5.0 s | 65 ms | 123 MiB | 0 |
| Linux x86_64, AMD EPYC 9B45 (Zen 5) | x86_64 | 15932/15932 | 0.47 s | 36 ms | 121 MiB | 0 |

A stress script runs 300 forked `/bin/true` processes, `seq | md5sum`, `dd | sha256sum`, awk
arithmetic, 200-digit `bc` pi and a background job. It produces byte-identical guest output on
every host (output md5 `05c6b15090420e8b4830c600553e0861`). Guest runtime: macOS with the kwemu
JIT 3.7 s, macOS with `--no-kwemu-jit` 12.5 s, Zen 5 x86_64 10.4 s, Linux aarch64 (OrbStack VM)
13.7 s. All 374 forks were served by native fibers.

**Android scope.** The Bionic receipts are real Bionic binaries (`/system/bin/linker64`,
`libc.so` from `/system/lib64`, NDK-style `.note.android.ident`, API 24) running in the Termux
docker userland. That userland runs on OrbStack's stock Linux 7.2 kernel, not on a phone, so
the Android app sandbox (seccomp app filter, SELinux `untrusted_app`) has not been exercised on
a device.
