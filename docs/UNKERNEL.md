# clever-unkernel: Linux sandboxes on the verified JIT

`clever-unkernel` runs the `unkernel` bundle (Linux 7.3.8 compiled to WebAssembly, with a
BusyBox userland) on cleverWASM's native JIT. It starts in about a millisecond once the
kernel has been compiled, copies running machines, shares host folders, and runs several
virtual CPUs in parallel.

```sh
tools/clever_unkernel.sh shell                                # interactive shell, Ctrl-] ends it
tools/clever_unkernel.sh shell --mount ~/code:/mnt/code:ro    # with a host folder
tools/clever_unkernel.sh run 'uname -a'                       # one command, then power off
tools/clever_unkernel.sh snapshot                             # boot and save the machine
tools/clever_unkernel.sh restore --cmd 'echo hello'           # continue from there
tools/clever_unkernel.sh parallel 4 'echo sandbox {}'         # 4 isolated machines at once
tools/clever_unkernel.sh bench                                # the tables below
```

The script builds `out/unkernel_host` when it is missing (that needs `CLEVER_BIN`) and looks
for the kernel in `$UNKERNEL_WASM`, the repository, `~/.cache/clever-wasm/unkernel/` and
`node_modules/unkernel/dist/`. `out/unkernel_host --help` lists every option.
[WASMDROID.md](WASMDROID.md) is about Android 17 on the same runner.

## Measured

Apple M5 Max (18 cores: 6 "super", 12 "performance"), macOS 27.3, 256 MiB guests, 2026-12-16.
Other programs were running (load average 7 to 12). Milliseconds, 20 runs unless noted.

| | min | median | max |
|---|---|---|---|
| Cold start: load, compile and store the kernel (1 run) | | 2340 | |
| Warm start: until the kernel's first instruction | 0.57 | 0.83 | 1.13 |
| Warm start: until the shell prompt | 37.9 | 40.0 | 43.8 |
| Snapshot: time the guest is paused | 0.41 | 0.51 | 0.88 |
| Snapshot: written to a file while the guest runs on | 8.1 | 8.9 | 14.1 |
| Fork from memory: until the kernel resumes | 0.08 | 0.10 | 0.12 |
| Fork from memory: command run, machine powered off | 2.3 | 2.5 | 3.0 |
| Restore from a file: until the kernel resumes | 0.11 | 0.14 | 0.23 |
| Restore from a file: command run, machine powered off | 2.1 | 2.6 | 3.4 |

**A warm start is not a booted machine.** The cache removes the 2 s compile. Linux then still
boots, which takes about 40 ms. To get a prompt in a few milliseconds, restore a snapshot.

Whole processes, from exec to exit:

| | wall, median | peak RSS |
|---|---|---|
| `--no-cache --cmd 'uname -a'` (3 runs) | 2203 ms | 167.5 MiB |
| `--cmd 'uname -a'`, warm | 46.9 ms | 34.0 MiB |
| `--restore FILE --cmd 'uname -a'` | 8.1 ms | 13.9 MiB |
| `--cpus 4 --cmd 'uname -a'`, warm | 115.9 ms | 86.1 MiB |
| `--cpus 4 --restore FILE --cmd 'uname -a'` | 34.5 ms | 31.1 MiB |

In separate processes the kernel resumes about 0.2 ms after the restore begins. That rises to
1.4 to 1.8 ms while the whole snapshot file is in the page cache, for example after copying it.

A snapshot of a 256 MiB machine at its prompt takes 14.4 MiB on disk. Taking one of a 4-CPU
machine pauses it for 2.0 ms (median).

### Many sandboxes at once

Each sandbox is a 1-CPU machine forked from one snapshot that runs a shell loop of 40,000
steps. "Plain threads" is an arithmetic loop that shares nothing, run right after: what the
cores themselves deliver, since they differ in speed and other programs use them.

| sandboxes | wall ms | loop steps/s | scaling | plain threads | MiB per sandbox |
|---|---|---|---|---|---|
| 1 | 980 | 40,831 | 1.00x | 1.00x | 9.4 |
| 2 | 1074 | 74,477 | 1.82x | 1.95x | 9.5 |
| 4 | 1279 | 125,133 | 3.06x | 3.78x | 9.5 |
| 6 | 1469 | 163,402 | 4.00x | 4.92x | 9.4 |
| 8 | 1541 | 207,628 | 5.09x | 6.66x | 9.3 |
| 12 | 1771 | 270,988 | 6.64x | 9.51x | 9.4 |
| 16 | 2517 | 254,298 | 6.23x | 10.43x | 9.4 |
| 18 | 2221 | 324,153 | 7.94x | 12.02x | 9.2 |

These numbers move with the machine's load: a quieter run the same day gave 3.78x for 4
sandboxes and 9.63x for 18.

### One machine with several CPUs

24 parallel shell loops in one guest, best of 3:

| `--cpus` | 1 | 2 | 4 | 6 | 8 | 12 | 16 |
|---|---|---|---|---|---|---|---|
| ms | 10844 | 7499 | 3605 | 3056 | 2554 | 1976 | 1907 |
| speedup | 1.00x | 1.45x | 3.01x | 3.55x | 4.25x | 5.49x | 5.69x |

The 1-CPU column runs the bundle's single-CPU kernel, which has no locking to pay for.

## How it works

**Code cache** (`--cache-dir`, default `~/.cache/clever-wasm/unkernel`, off with `--no-cache`).
The first run stores the machine code in one file and everything else (tables, the
interpreter's buffer, initial memory) in another. Later runs map both. Nothing is relocated:
the JIT's code does not depend on its address or its instance. The key is the SHA-256 of the
kernel bundle, the cache format, the kind of kernel (1 or more CPUs) and a digest of the
runner's own sources and compiler, so another build never loads it. Processes that start
together with an empty cache compile once.

On macOS the code file carries an ad-hoc signature, because only signed files can be mapped
executable. The system checks a new file once, which is slow (23 to 330 ms here); the cold
run pays for it. If the mapping is refused, the code is copied instead.

**Snapshots** use the kernel's own park protocol. The host raises interrupt 8, Linux parks
every task so that the whole machine is in its RAM, and calls the import
`wasm_snapshot_point(result, blocker, free_map, free_bits)`. The host answers with a
copy-on-write view of the RAM (`mach_vm_remap` on macOS, a private mapping on Linux) and lets
the guest go on; a file is written from that view afterwards, without free pages. A restore
maps the saved RAM `MAP_PRIVATE` into a new instance and calls the export `kw_resume`. Linux
then steps its clock and reseeds its random generator, so copies do not share random numbers.

A task in an uninterruptible sleep can make Linux give up on parking after 2 s. The runner
then asks again, up to 8 times.

**Mounts** (`--mount HOST:GUEST[:ro]`) are a 9P2000.L file server inside the runner, which
the guest reaches over vsock. **Terminal**: `--shell` puts the terminal in raw mode, so Ctrl+C
and everything else goes to the guest. Window size changes are passed on, and the settings are
restored on every way out, signals included (except SIGKILL).

**Several CPUs** (`--cpus N`, up to 16) boot the SMP kernel that the bundle holds as a patch.
Each virtual CPU is a host thread with its own instance, and all of them use one linear memory.

## SMP: what the kernel asks of its host

The proposal for this runner named two imports. The kernel in the bundle already has an
interface that does the same, so the runner implements that one and needs no kernel change:

| Proposed | What unkernel uses |
|---|---|
| `wasm_smp_start_cpu(cpu, entry_arg)` | `wasm_cpu_start(cpu: i32, idle: i64) -> i32`. The host makes a new instance over the same memory and calls its export `kw_secondary_entry(idle)`, or `kw_secondary_resume(idle)` in a restored machine. 0 or a negative errno. |
| `wasm_smp_send_ipi(cpu, vector)` | No import. The sender does `i32.atomic.rmw.or` on the target's pending word, then `memory.atomic.notify`. Bits: 24 reschedule, 25 call function, 26 stop, 27 kick. |
| `0xFE` atomics | Used directly: `memory.atomic.wait32` / `notify`, atomic loads, stores, read-modify-write and compare-exchange. |
| (not in the proposal) | `wasm_cpu_count() -> i32`, read once at boot. |
| (not in the proposal) | `wasm_stack_drop(task: i64)`: a task moved to another CPU, so this CPU's host frees its stack. |
| (not in the proposal) | `wasm_init_flag() -> i64`: the address of the module's "memory is initialised" word, which Linux must not hand out. |

The kernel needs no import for IPIs: the atomics already deliver them, and a CPU that is running
only has to find the bit in its pending word. What a host must get right:

* **CPU 0 sleeps in `poll_oneoff`, not in an atomic wait**, since it also waits for devices. A
  `notify` on `wasm_host_irqs` must end that sleep. The other CPUs sleep in `wait32`.
* **A task's stack stays with the CPU that started it.** Linux keeps tasks there, and restarts
  one on a fresh stack when it has to move.
* CPUs other than 0 normally come up at the first long idle period. The runner adds
  `kw.smp=boot` to the command line, so that the first program already sees all of them.
* A snapshot restores only with the same number of CPUs.

**The engine does not run `0xFE` itself.** cleverWASM's validator rejects shared memories and
atomics, and this work leaves the verified sources alone. `jit/unkernel_smp.c` therefore rewrites
the module before loading it: the memory becomes an ordinary one, and each atomic becomes a
call to a small helper function. On ARM64 the helpers' code is then replaced with the CPU's
own atomic instructions; on x86_64, and for wait and notify everywhere, they call the host.
**This rewriting and these helpers are not covered by the engine's proofs.** The module the
engine validates and compiles is the rewritten one.

All CPUs are threads of one process and use one mapping, so no `MAP_SHARED` memory is
involved. That would only matter for virtual CPUs in separate processes.

## What is trusted

* **The guest** can reach the host only through the imports. By default there is no network, disk
  or display. Sandboxes in one process share no writable memory, but they do share the process:
  an engine bug that let a guest write outside its memory would reach the others.
* **`--net`** lets the guest connect to whatever this Mac can reach, including its local network
  and services that listen on its LAN address. Only the host's 127.0.0.1 is held back, unless
  `--net=host` opens it. Nobody can connect in. The host's side (`jit/unkernel_net.c`) parses
  every frame the guest sends, in C; a fuzzer runs it under sanitizers in `test_unkernel_net.py`.
* **`--disk`** is read-only unless `:rw` is given.
* **Mounts.** Paths are resolved one component at a time with `openat` and `O_NOFOLLOW` below the
  shared folder. `..` and symbolic links are never followed by the host; the guest
  resolves links itself, in its own tree. Device nodes are refused, only regular files and
  folders can be opened, set-user-ID bits are dropped, and `:ro` is enforced by the host
  whatever the guest mounts. A writable mount gives the guest the runner's rights on
  everything in that folder.
* **The cache and snapshots hold code and memory that will be run.** The runner creates them
  readable by their owner only, and refuses a cache folder that another user owns or can write
  to. It checks headers and sizes, but not every byte: do not restore a snapshot from
  somebody you do not trust. If a cache file is damaged on disk, delete the folder.

## Limits

* With several CPUs, a restored machine takes about 25 ms more before its first prompt. The same
  happens once to any machine saved while its shell was already waiting; the cause is inside
  the guest and was not found. 1-CPU snapshots are taken right at the prompt and avoid it.
* kwemu, which runs the guest's AArch64 programs, compiles to native code only on macOS. On
  Linux hosts it interprets, as with `--no-kwemu-jit`.
* Changes to files are not announced to the guest (no inotify over 9P).
* Mounts cannot be part of a snapshot. Give `--mount` with `--restore`.
* `--net` carries IPv4 TCP, UDP and DNS lookups of addresses (type A). There is no IPv6, no ping
  beyond the gateway, no fragmented packets and nothing inbound. The lease arrives just after the
  first prompt; `/usr/lib/kw/net wait` waits for it. Connections do not survive a restore.

## Tests

`python3 tests/conformance/test_unkernel.py` boots the real kernel for every case: cold and
warm starts, damaged and contested caches, snapshots, 4 and 32 parallel machines, mounts and
escape attempts, the terminal, and SMP. It skips when the kernel is missing; `--require` makes
that a failure. `test_unkernel_net.py` covers `--net` and `test_omarchy.py` the disks and the display.

| Host | Result |
|---|---|
| macOS 27.3, Apple M5 Max | 19/19 |
| same, runner built with ASan and UBSan (stack checks off: fibers reuse stacks) | 19/19 |
| Linux aarch64, glibc, clang (OrbStack) | 19/19 |
| Linux x86_64, glibc, clang (OrbStack, Rosetta on the same Mac) | 19/19 |

x86_64 has not been run on real x86 hardware, and no timings were taken there.
