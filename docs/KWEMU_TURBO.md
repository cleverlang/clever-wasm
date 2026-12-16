# kwemu turbo: an optimizing tier for the unmodified `unkernel.wasm`

kwemu is the AArch64 emulator inside `unkernel.wasm`. It translates hot guest code to small Wasm
modules at run time and asks its host to compile them. `jit/unkernel_kwemu_jit.c` is that compiler
on Apple Silicon. It used to have one fast single-pass tier. It now has a second, optimizing tier
in `jit/unkernel_kwemu_opt.c`, and the kernel image is still the published one, byte for byte: no
hypervisor, no kernel patch, no change to kwemu.

## Geekbench 6

Geekbench 6.7.3 Preview for Linux/AArch64 in the Omarchy machine, 8 vCPUs, uploaded by Geekbench
itself. Apple M5 Max, macOS 27.3, other programs running (load average 5 to 8).

| | Single-core | Integer | FP | Multi-core | Integer | FP | Result |
|---|---|---|---|---|---|---|---|
| Earlier baseline, tier 1 | 174 | 224 | 108 | 695 | 607 | 894 | [19605380](https://browser.geekbench.com/v6/cpu/19605380) |
| Tier 1, same night (`CW_KWEMU_OPT=off`) | 217 | 232 | 191 | 1058 | 1038 | 1097 | [19606127](https://browser.geekbench.com/v6/cpu/19606127) |
| **Both tiers** | **364** | 318 | 468 | **1586** | 1314 | 2250 | [**19606331**](https://browser.geekbench.com/v6/cpu/19606331) |

**The second tier brings 1.68x single-core and 1.50x multi-core.** Against the earlier baseline it
is 2.09x and 2.28x, but not all of that is this work: tier 1 alone scored 25% and 52% more on the
same night, probably because the machine was busier during the earlier run. The tier 1 run was not
quite alone either: short tests ran beside its first workloads. Each row is one run. The tier 1 row
is from the build just before the last fix below, which does not touch tier 1.

Seconds per workload, tier 1 of the same night against both tiers:

| | single, tier 1 | both | | multi, tier 1 | both | |
|---|---|---|---|---|---|---|
| File Compression | 56.7 | 43.5 | 1.30x | 18.3 | 16.6 | 1.10x |
| Navigation | 44.8 | 35.0 | 1.28x | 12.7 | 11.3 | 1.13x |
| HTML5 Browser | 16.9 | 13.6 | 1.24x | 14.5 | 13.1 | 1.11x |
| PDF Renderer | 28.9 | 22.3 | 1.30x | 21.9 | 19.6 | 1.12x |
| Photo Library | 45.2 | 35.9 | 1.26x | 32.2 | 27.6 | 1.17x |
| Clang | 108.2 | 105.0 | 1.03x | 234.5 | 219.4 | 1.07x |
| Text Processing | 76.3 | 56.0 | 1.36x | 67.9 | 53.5 | 1.27x |
| Asset Compression | 94.4 | 52.1 | 1.81x | 22.2 | 14.6 | 1.52x |
| Object Detection | 18.3 | 14.9 | 1.23x | 17.4 | 15.2 | 1.14x |
| Background Blur | 123.4 | 44.7 | 2.76x | 26.4 | 12.4 | 2.14x |
| Horizon Detection | 20.0 | 13.1 | 1.53x | 9.2 | 7.7 | 1.19x |
| Object Remover | 85.2 | 31.6 | 2.70x | 24.0 | 14.3 | 1.67x |
| HDR | 65.3 | 39.7 | 1.65x | 15.3 | 11.6 | 1.33x |
| Photo Filter | 37.6 | 23.7 | 1.59x | 15.1 | 12.2 | 1.25x |
| Ray Tracer | 60.3 | 27.0 | 2.23x | 16.6 | 12.3 | 1.35x |
| Structure from Motion | 78.7 | 30.8 | 2.56x | 18.9 | 10.8 | 1.74x |

## How it works

1. **Tier 1** compiles a module in one pass, at once, as before. The guest never waits longer.
2. A copy of the module goes to a **helper thread**, which builds SSA from the Wasm, optimizes it,
   and swaps the new code in. Until then, and if it declines, tier 1's code runs.

The module is the only input. Neither tier looks at guest code or kernel data.

`CW_KWEMU_OPT=off` turns the second tier off, `sync` waits for it on every module, and a number
sets how many helper threads there are.

## The optimizations

| | What | Why it is allowed |
|---|---|---|
| TLB lookups | The index, tag and addend of a lookup are value-numbered and shared until a call or a store to struct `kw_cpu`. A range check is one compare with a shifted operand, and the miss path is out of line. The tag and addend are loaded with two `ldr`, not `ldp`: this CPU predicts the value of the first but not of the second | Compiled code and guest stores never overlap struct `kw_cpu` |
| Addressing | `addend + va`, `wrap` and the memory base fold into `[x27, w, uxtw]` and immediate offsets | Guest RAM is a memory32; traps go to one shared stub |
| Registers | Guest X and V registers and flags live in host registers across the whole region, loops included. The allocator spills by loop frequency, then colours along the dominator tree | |
| Write-back | Each exit stores only the registers that the path to it changed. The epilogue is copied into every exit | An exit sees the same struct x as before |
| Direct loops | kwemu's `loop` + `br_table` dispatcher disappears: a jump to a known member goes straight to it | The index is a constant on those edges |
| Fused conditions | NZCV arithmetic becomes `cmp`/`ccmp`/`b.cond`, `csel`, `cset`. Conjunctions and disjunctions become `ccmp` chains | Only when all the users of the flags are known |
| Idioms | `ubfx`, `sbfx`, `ubfiz`, `sbfiz`, `ror`, `extr`, `madd`, `msub`, `bic`, `orn`, `csinc`, `csinv`, shifted and extended operands | Same bits, checked against V8 |
| FP without guards | kwemu proves before every scalar or vector FP instruction that Wasm's result equals ARM's, and calls the kernel otherwise. Here the *real* ARM instruction runs, with FPCR checked once at the entry. Exceptions collect in the host's FPSR, which is merged into the guest's when the region is left | The host is the same architecture; FPCR = 0 is checked |
| Shared FP guards | For a run of FP instructions under one guard, the arm that does them one by one is taken, and then raised | Both arms compute the same |
| Chaining | A region enters the next through a shared 128-word frame with a direct branch. Pinned x29/x30 hold struct x and struct `kw_cpu`. A raised region enters a raised one 4 instructions earlier and leaves the flags in FPSR | Reinstalled or freed code is unlinked first |
| Layout | Cold exits, misses and calls are moved out of the hot path; constants for them are made there | |

Tried and dropped: keeping a spilled register in struct x instead of the frame ("home slots"). It
brought no speed, and it was wrong (see below).

### What each one brings

Sixteen small programs in the guest (sorting, LZ, CRC, trees, a switch interpreter, IDCT, SHA-256,
strings, RGB, AES, SAXPY, convolution, n-body, matrices, conversions), geometric mean of the speed
over the old compiler, with one optimization off at a time:

| | |
|---|---|
| All on | 2.03x to 2.11x |
| FP guards not raised | **1.56x** |
| No fast chaining | 2.01x |
| No sharing of struct x loads | 2.10x |
| No separate copies for cold paths | 2.02x |
| No near comparisons | 2.06x |
| Second tier off | 1.01x |

Runs differ by about 3%. So only raising the FP guards has an effect of its own that this can show.
The others are small here, or stand in for each other. What every row but the last has (registers
across the region, fused conditions, direct loops) is the rest of the gain, and was not measured
piece by piece.

Single programs: conversions 9.5x, matrices 4.9x, convolution 3.6x, n-body 3.4x, SAXPY 2.4x, switch
2.2x, Fibonacci 1.9x, IDCT 1.9x, SHA-256 1.4x to 1.8x, LZ 1.8x, sorting 1.5x, RGB 1.4x, strings 1.3x,
trees 1.2x to 1.4x, CRC 1.2x. Table-based AES does not gain (0.98x).

## Microbenchmarks

Programs of the Omarchy image, milliseconds, 2 vCPUs, one run each. The baseline was measured earlier
the same day. All output is identical.

| | before | after | |
|---|---|---|---|
| zstd | 530 | 346 | 1.53x |
| awk | 2058 | 1346 | 1.53x |
| xz | 2508 | 1724 | 1.45x |
| Python, integers | 1515 | 1046 | 1.45x |
| Perl | 1229 | 878 | 1.40x |
| gzip | 731 | 554 | 1.32x |
| Python, floating point | 3062 | 2329 | 1.31x |
| gunzip | 1179 | 959 | 1.23x |
| sort | 121 | 106 | 1.14x |
| sha256sum | 244 | 215 | 1.13x |
| ffmpeg | 654 | 652 | 1.00x |

The second tier compiled 675 regions here in 0.9 s of helper time, beside the guest. In the whole
Geekbench run vCPU 0 used 44 s of helper time for 24,894 regions, about 1.8 ms each.

## Correctness

`tests/fuzz/kwemu_diff.mjs` runs region modules from the same random state in V8, in tier 1 and in
tier 2, each chained to its neighbours as in the kernel. Result, struct x, guest memory and exit
code must be equal. The modules are generated, or recorded from a guest with the profiler.

Results for the final code: **936,648 cases, 0 wrong in either tier**: 144,000 from generated
modules, the rest from 191,162 different regions that Geekbench made the kernel compile. Before the
last fix, which concerns 28 of those regions, another 2.8 million recorded cases had 0 wrong.

Also passed: `tests/conformance/test_omarchy.py` (9/9), `desktop/test_linux.py` (17/17),
`tests/conformance/test_unkernel.py` (19/19), and all 32 Geekbench workloads with exit status 0.
No region failed to compile on any of 8 vCPUs in a separate test of 7,441 regions.

One difference is accepted, and counted separately. If a region hands an `FCMP` back to the
interpreter, tier 2 may already have set FPSR.IOC. The interpreter runs that same instruction next,
before anything can look, and sets the same bit.

Three bugs that this test did not find at first, and what changed:

* **A chain lost its target.** Merging the FP flags overwrote the register that held the next
  region's index. The test rarely chained raised regions. Now it does, and it reports 306 failures
  when the bug is put back.
* **A spilled vector register was read from struct x after an exit had changed it** (home slots).
  In Geekbench's Object Detection the detector then found far too many boxes, and the workload did
  not end. All recorded cases had passed, because the recording came from other workloads. Now every
  distinct region of the recorded Geekbench runs is tested. The optimization is gone.
* **A clock that ran 20 times too fast.** Programs find the clock rate of a CPU by timing a run of
  dependent additions. Geekbench does it with 100 per iteration. Tier 2 made one addition of each
  run: the right sum, and a CPU of 78,000 MHz. Geekbench's server answered each of three uploads with
  HTTP 500. Now a run of 16 or more equal steps keeps all of them, and the probe measures 3,550 to
  3,850 MHz, as it does natively. No test of results can find this. The rule is general and does not
  look for Geekbench; none of its workloads was found to depend on it.

## Limits

* **Clang gains 1.03x.** About 85% of its time is in the kernel: page faults, system calls, and above
  all kwemu's interpreter, which runs code that is not hot enough to compile. kwemu decides that. Its
  interface lets the host raise the threshold, not lower it.
* Regions that use atomics on struct `kw_cpu` (about 1 in 1,700) stay on tier 1.
* Hash functions have no idiom of their own. SHA-1 was about a tenth of File Compression.
* If FPCR is not 0, a region whose FP guards were raised runs in tier 1.
* macOS on Apple Silicon only, as before.

## Profiling

```sh
CPU_FLAGS="-mcpu=native -DCW_KWEMU_PROFILE" JIT_OUT=/tmp/prof tools/build_unkernel.sh
CW_KWEMU_PROFILE=/tmp/p /tmp/prof/unkernel_host unkernel.wasm --cmd '...'
tools/kwemu_profile.py /tmp/p                 # where the time went
tools/kwemu_profile.py /tmp/p --show 0:123    # annotated code of one region
node tests/fuzz/kwemu_diff.mjs unkernel.wasm --pack /tmp/p/cpu0.pack    # check its regions
```
