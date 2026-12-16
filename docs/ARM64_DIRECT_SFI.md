# Direct ARM64 → ARM64 execution in a software sandbox

`--exec-mode arm64-sfi` runs the guest's ARM64 programs on the host's ARM64 cores without going
through WebAssembly, and without a hypervisor. The guest's own instructions are copied, one to one
where possible, into code that can reach nothing but the machine's linear memory. The Linux kernel
is still the unmodified `unkernel.wasm`, compiled by the cleverWASM JIT.

```
out/unkernel_host unkernel.wasm --exec-mode arm64-sfi --cpus 8 --cmd 'uname -a'
CW_EXEC_MODE=arm64-sfi python3 tests/conformance/test_omarchy.py      # for programs that have no such option
```

The default is unchanged: `--exec-mode wasm`. The new mode needs Apple Silicon.

## Result

Geekbench 6.7.3 for Linux on ARM (a preview build), in Omarchy, 8 vCPUs, 3500 MiB, uploaded by
Geekbench itself:

| | `wasm` (before) | `arm64-sfi` | |
|---|---:|---:|---:|
| **Single-core** | 174 | **1200** | 6.9× |
| integer / floating point | 224 / 108 | 1175 / 1247 | 5.2× / 11.5× |
| **Multi-core** | 695 | **5467** | 7.9× |
| integer / floating point | 607 / 894 | 4920 / 6650 | 8.1× / 7.4× |
| Result | [19605380](https://browser.geekbench.com/v6/cpu/19605380) | [19605805](https://browser.geekbench.com/v6/cpu/19605805) | |

One run each, on an Apple M5 Max that other jobs were using too. During the new run the
one-minute load average was 4 to 8, our own threads included; the load during the old run was not
recorded. The guest's clock was compared with the host's: 16.32 s against 16.32 s of computing, and
3.01 s against 3.01 s of sleep. kwemu's virtual counter counts instructions, not time, but Geekbench's
two programs contain no instruction that reads it.

## What runs where

| Part | `wasm` (default) | `arm64-sfi` |
|---|---|---|
| Linux kernel: system calls, page faults, scheduler, drivers | Wasm, through the cleverWASM JIT | the same |
| kwemu, the kernel's ARM64 CPU emulator | Wasm | the same; it runs only what the engine hands back |
| Hot guest user code | ARM64 → Wasm (kwemu) → ARM64 (our Wasm JIT) | **ARM64 → ARM64, directly** |
| Guest registers | in memory, loaded and stored by each block | in host registers; nine of them in a frame on the host stack |
| NZCV, FPCR, FPSR, V0–V31 | computed | the hardware's |
| Hypervisor, second address space, signal handlers for guest faults | none | none |

kwemu offers its host one hook: "compile this block and put it into table slot *n*". In this mode
every slot leads to the engine instead. The engine takes the guest's pc from kwemu, loads the guest
registers and runs translated code until something needs the kernel: a system call, a page fault, an
interrupt, the end of the time slice, or an instruction it does not know. Then it stores the
registers back and returns to kwemu, whose state is exact at that instruction. Nothing in
`unkernel.wasm` knows about this.

`struct kw_cpu` is private to kwemu, so its layout belongs to one build. The engine looks for known
tables and constants at their places, and at every TLB entry, before it trusts the layout. If
anything is off it says so once and the Wasm path runs instead.

### Registers

| Host | Holds |
|---|---|
| x0–x14, x19–x25 | the same guest registers |
| x15, x26 | guest SP, guest x29 |
| x27, x28, x29 | linear memory, kwemu's data TLBs, instructions left in the slice |
| x16, x17, x30 | temporaries |
| x18 | never touched |
| sp | this vCPU's frame: guest x15–x18, x26–x28, x30, the jump cache and branch cells |

### Memory accesses

An access looks its page up in kwemu's own software TLB (direct-mapped, 16,384 entries):

```
ubfx x17, xB, #12, #14          index
add  x17, x28, x17, lsl #4
ldp  x17, x30, [x17]            tag and addend
add  x30, x30, xB               linear address
add  x16, xB, #7                last byte (accesses wider than one byte)
eor  x17, x17, x16, lsr #12     both ends in this page?
cbnz x17, miss
ldr  xT, [x27, w30, uxtw]       the guest's load
```

That is 6 or 7 instructions before the access, and one more for a store. The plan asked for 3 to 5;
a tag, an addend and the page-crossing test do not fit in that. The cost comes down another way:
accesses off the same base register are checked once, together, and the later ones are one
instruction each (two if the checked address had to be kept in the frame).

### Branches

Direct branches inside a page become direct branches. Branches to another page go through a cell
that the engine can take back. Indirect ones look in a 65,536-entry jump cache. Calls and returns
keep the host's return-address predictor in step with the guest's.

## Isolation

What has to hold: whatever the guest program is, and whatever its kernel does, the generated code
reads and writes only the machine's linear memory, besides its own frame and the tables in it.

1. **By construction.** Every access is `[x27, wN, uxtw]`, or a small constant off an address made
   that way. A 32-bit offset cannot leave the 4 GiB behind x27, and the host keeps the 64 KiB after
   them unmapped. No TLB content, not even one forged by a hostile guest kernel, can point elsewhere.
2. **By a whitelist.** Only encodings the decoder knows are emitted. Everything else goes to kwemu.
   No guest system call, exception or system-register access is ever emitted, apart from NZCV, FPCR
   and FPSR; TPIDR_EL0 is a field in the frame.
3. **By a verifier.** A second piece of code checks every translation word by word before it can
   run, without asking the translator what it meant. It tracks what x16, x17 and x30 can hold,
   refuses writes to x18, x27, x28 and sp, and checks every branch target. A refusal stops the
   process. Seven translator bugs planted to break out of the sandbox were all refused, among them
   one that development had really produced.
4. **In the C helpers.** A TLB miss is resolved by walking the guest's page tables, with every
   address checked against the size of linear memory.

What it does not promise:

- The verifier shows that code stays in the machine. It does not show that the code does what the
  guest's program says, or that a guest address was checked against the right guest page. Those
  rest on the translator and on the comparisons below.
- The engine, the verifier and the C helpers are trusted and are not formally verified. cleverWASM's
  formal proofs cover its Wasm engine, not this mode.
- The memory behind x27 is the whole machine, guest kernel included. Guest programs are kept from
  the guest kernel by kwemu's TLB and page permissions, which the translated check enforces.
- There is no defence against Spectre-style side channels.
- Accesses that reach the unmapped part of the reservation stop the process. That takes a
  corrupted TLB, so a broken guest kernel; a program cannot cause it.

## Keeping translations honest

Translated code must not outlive the mapping or the bytes it came from.

- **Changed code.** A page's translations remember the words they came from. When a page comes into
  use again they are compared with memory, and thrown away if they differ. In a kernel for several
  CPUs, `IC IVAU` on any CPU moves kwemu's code epoch, which drops every page.
- **Changed mappings.** The kernel flushes a CPU's TLB on that CPU, so only after `kw_run()` has
  returned. Each page in use therefore has a TLB entry that vouches for it; when a new `kw_run()`
  enters the engine, pages whose entry is gone are dropped. If kwemu has run guest code in between,
  an entry could have been cleared and filled again. Its instruction count tells, and then every
  page is dropped.
- **Stores into code** are found by kwemu's own marks and left to kwemu.

## What is left to kwemu

| Case | Why |
|---|---|
| `SVC`, page faults, interrupts, end of slice | the kernel's work |
| `MRS`/`MSR` of other system registers (`CNTVCT_EL0`, ID registers), `IC IVAU`, `BRK`, undefined encodings | rare, and kwemu defines what they do |
| 16-byte conditional stores (`STXP`, `CASP`) with several CPUs | kwemu does them in two steps under a lock; a single host instruction would not be atomic against that |
| Unaligned atomics and ordered accesses | kwemu decides how they fault |
| Stores into pages with decoded code | it has to invalidate |
| A block entered with fewer than 64 instructions left in the slice | not worth entering |

Exclusives of up to 8 bytes run in a C helper, with kwemu's own rules.

## Checks

All with the build that made the Geekbench result.

| Check | Result |
|---|---|
| Object files and programs from Clang 19 and GCC 14 (`-O2`, `-O3`; one file, 8 at once, link and run), 1 and 8 CPUs | identical to `wasm` |
| SHA-2, MD5, BLAKE2, gzip, bzip2, xz, zstd, sort, awk, Python, Perl, OpenSSL in Omarchy (20 results), 1, 4 and 8 CPUs | identical to `wasm` |
| Random integer, FP, NEON, crypto and memory instructions and programs, 1, 4 and 8 CPUs | identical to `wasm` |
| Random programs that keep changing their base registers: 6 sets of 400 functions, 1 and 4 CPUs | identical to a native ARM64 Linux |
| Atomics, rewritten and remapped code, `mprotect`, copy-on-write, code patched by another thread: 8 runs each with 1, 4 and 8 CPUs | pass |
| `tests/conformance/test_unkernel.py` | 19/19, also in `wasm` mode |
| `tests/conformance/test_omarchy.py` (desktop, snapshots, restore) | 9/9, also in `wasm` mode |
| `desktop/test_linux.py` | 17/17, also in `wasm` mode |
| `tools/build_unkernel.sh` with CleverLang 0.3.2 | passes |

The set with changing base registers exists because the older random programs missed a planted bug
of that kind. It catches all five that were tried.

With the code area cut from 64 MB to about 3 MB in a test build, so that all translations are thrown
away over and over (16,075 times on one CPU), the compiler results are still identical.

### One known difference

`--exec-mode wasm` with several CPUs gets `CASB` and `CASH` wrong when the compare register has bits
set above the byte or halfword: the comparison then never succeeds. Hardware ignores those bits, and
so does `arm64-sfi`. The cause is in `jit/unkernel_smp.c` ("An expected value wider than the cell
never matches"), which also disagrees with this repository's own law `cmpxchg_expected_wrapped` in
`src/wasm3_eh_threads_laws.clvr`. It is not fixed here, as that file is outside this change. The
random-program comparison leaves these two instructions out when there are several CPUs.

## Speed in detail

Small programs, 4 CPUs, best of 5, host load 5 to 11. "Native" is the same program in a native ARM64
Linux VM on the same Mac, measured earlier.

| Program | ms | against `wasm` | time against native |
|---|---:|---:|---:|
| integer ALU | 48.6 | 1.4× faster | 0.82× |
| scalar FP | 143.2 | 8.6× | 0.85× |
| ray tracer | 81.4 | 24× | 1.28× |
| tree | 437.9 | 1.7× | 1.36× |
| indirect calls | 112.8 | 3.9× | 1.43× |
| interpreter loop | 126.4 | 3.2× | 1.53× |
| LZ compression | 106.7 | 2.2× | 1.91× |
| calls | 147.1 | 2.5× | 2.06× |
| quicksort | 183.5 | 3.4× | 2.58× |
| matrix product | 39.3 | 4.6× | 2.59× |
| pointer chase | 144.4 | 1.4× | 2.73× |
| `snprintf` | 711.0 | 8.1× | 2.80× |
| page faults | 225.3 | **1.0×** | **8.44×** |

Over all 17 programs (four are not shown) the time is 1.8× native, as a geometric mean. Clang and GCC
jobs ran roughly 10 times faster than in `wasm` mode.

Page faults are no faster, because the kernel still runs in Wasm. The same holds for any program
that spends its time in system calls. After that, the largest cost is the TLB check on loads and stores.
