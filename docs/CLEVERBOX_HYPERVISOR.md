# CleverBox on Hypervisor.framework: `--exec-mode hv`

CleverBox runs the Omarchy ARM64 machine in two ways, and both use the same disk image:

| | `--exec-mode wasm` (mode 0, the default of `out/unkernel_host`) | `--exec-mode hv` (mode 3, `out/cleverbox_hv`) |
|---|---|---|
| kernel | Linux 7.3.8 compiled to WebAssembly (`unkernel.wasm`) on the cleverWASM JIT | Linux 7.3.9 for arm64, built by `tools/build_hv.sh` |
| user programs | ARM64 code translated by kwemu inside that kernel, software MMU | the host's own cores at EL0, the MMU's own page tables |
| isolation | the Wasm sandbox | the hardware: stage-2 page tables, a VM per machine |
| runs on | macOS, Linux (arm64, x86_64) | macOS on Apple silicon |
| Geekbench 6.7.3, Omarchy, upload | 174 single-core / 695 multi-core (8 CPUs) | see [Geekbench](#geekbench-6) |

```sh
tools/build_hv.sh                                   # kernel + initramfs (Docker), out/cleverbox_hv (signed)
out/cleverbox_hv --cpus 8 --net                     # a shell in Omarchy; Ctrl-] ends it
out/cleverbox_hv --cpus 16 --mem 8192 --cmd 'nproc; uname -a'
out/cleverbox_hv --mount ~/code:/mnt/code:ro --cmd 'ls /mnt/code'
out/unkernel_host --exec-mode hv --cmd 'uname -r'   # the same: unkernel_host hands over to cleverbox_hv
out/cleverbox_hv --exec-mode wasm unkernel.wasm --cmd 'uname -r'   # and back: mode 0 in the same binary
tools/run_omarchy_hv_geekbench.sh --cpus "8 16"     # Geekbench 6, scores uploaded to browser.geekbench.com
python3 tests/conformance/test_hv.py --online       # 20 checks on 1, 8 and 16 vCPUs
```

`out/cleverbox_hv --help` lists every option. The kernel `Image`, the initramfs and Geekbench
stay in `~/.cache/clever-wasm/` and never go into the repository.

## Which path, and why

The first idea was a hybrid: keep the Wasm kernel, and run only its user programs (EL0) on
Hypervisor.framework vCPUs, with a small EL1 trampoline that installs the guest's page tables
and returns to `unkernel.wasm` on every system call, fault and timer interrupt. It does not
fit the kernel we have. `unkernel.wasm` is Linux built for a `wasm` architecture: its memory
manager keeps no ARM64 page tables. kwemu, the ARM64 emulator inside it, translates user code
to Wasm and checks each access in software. There is nothing that a hardware MMU could walk.
Making that so means changing the kernel, and the bundle comes prebuilt from npm. Every system
call would also cross from a vCPU to the JIT and back, which costs more than the call itself.

So mode 3 is a whole machine: an arm64 Linux kernel in a VM. The kernel is native too, and the
host keeps what CleverBox owns, its devices.

## What runs where

```
 out/cleverbox_hv (one macOS process, signed with com.apple.security.hypervisor)
 ┌──────────────────────────────────────────────────────────────────────────────────────┐
 │ vCPU threads ×N ── hv_vcpu_run ──▶ ┌──────────── the VM (Apple silicon) ───────────┐ │
 │  (QoS user-interactive)            │ Linux 7.3.9 arm64 at EL1                      │ │
 │                                    │ Omarchy: bash, Geekbench, … at EL0            │ │
 │                                    │ stage 1: guest page tables (16 KiB pages)     │ │
 │                                    │ stage 2: hv_vm_map of the guest RAM           │ │
 │                                    └──┬────────────────────────────────────────────┘ │
 │   Hypervisor.framework handles itself: GICv3 (hv_gic_create), virtual timer, WFI,     │
 │   IPIs between vCPUs. Only these exits reach this process:                           │
 │     HVC      PSCI: CPU_ON / CPU_OFF / AFFINITY_INFO / SYSTEM_OFF / SYSTEM_RESET       │
 │     MMIO     SBSA UART (console) · CleverBox page (exit status, ready mark) ·         │
 │              virtio-mmio v2: blk (the Omarchy EROFS image), net, 9P, rng               │
 │     MSR/MRS  debug and PMU registers, which read as 0                                │
 │                                                                                      │
 │ host device plane, shared with --exec-mode wasm:                                     │
 │   virtio-net  ─▶ jit/unkernel_net.c: user-mode TCP/UDP/DNS, 10.0.2.15 → 10.0.2.2    │
 │   virtio-9p   ─▶ jit/unkernel_host.c's 9P2000.L server (included, not copied)        │
 │   --mount, --net, --cmd, --timeout, exit status: the same options and meanings       │
 └──────────────────────────────────────────────────────────────────────────────────────┘
```

In detail:

* **On the hardware.** Every guest instruction runs on the core itself, EL1 and EL0 alike. The
  guest sees the M5 Max's features (`/proc/cpuinfo`: atomics, sha3, i8mm, bf16, PAC, BTI, SME2).
  Geekbench reports `neon aes sha1 sha2 neon-fp16 neon-dotprod i8mm sme-i8i32 sme-f32f32 sme2`.
  Translation is the MMU's, in two stages. The GIC, the virtual timer and WFI are the
  framework's, so a running guest leaves the VM only for its devices. A whole Geekbench run
  (4 to 5 minutes, 8 or 16 vCPUs) makes about 81,000 exits. Most come from copying Geekbench's
  378 MiB into the guest over 9P before it starts; the rest are console characters. The timer
  and WFI make none (`vtimer 0, WFI 0` in the runner's statistics). Until the run script copied
  the workload archives into the guest, Geekbench read them over 9P while it ran: 665 MiB in
  170,000 requests and 519,000 exits.
* **In this process.** `jit/unkernel_hv.c` (about 1,200 lines) builds the device tree, loads
  the kernel and initramfs, and starts one host thread per vCPU. It answers PSCI and emulates
  the UART and the virtio-mmio devices. The network is `jit/unkernel_net.c`, and the shares
  are `jit/unkernel_host.c`'s own 9P server. `unkernel_hv.c` includes `unkernel_host.c` as
  `desktop/cleverbox_linux.c` does, so both modes have one host device plane. The binary also
  contains mode 0 (`--exec-mode wasm`).
* **In the guest.** The initramfs of `tools/build_hv.sh` holds a static BusyBox and an init
  script. It mounts the Omarchy image (`/dev/vda`, EROFS with zstd) read-only under a tmpfs
  overlay, mounts the shares (virtio-9p, `aname` = the share), and configures eth0 statically
  as the wasm mode's DHCP would (10.0.2.15/24, gateway 10.0.2.2, DNS 10.0.2.3). Then it runs
  the command, or a login shell, with bash in a chroot of that root, and gives the exit status
  to the host. The machine has no RTC. The host passes the time on the kernel command line, so
  that TLS sees valid certificates.

Not in mode 3 yet: snapshots and restore (the wasm mode's park protocol is a kernel feature of
`unkernel.wasm`), and the display/WebGPU→Metal path of `CleverBox.app`. Both stay in mode 0.

### The machine

| | |
|---|---|
| physical map | GICD `0x0800_0000`, UART `0x0900_0000`, CleverBox page `0x0901_0000`, virtio-mmio `0x0a00_0000` (0x200 apart), GICR `0x1000_0000`, RAM `0x4000_0000` |
| interrupts | GICv3 of the framework; UART SPI 1, virtio SPI 16 onwards; virtual timer PPI 11 |
| vCPUs | 1 to 64 (`hv_vm_get_max_vcpu_count`: 64 here); MPIDR Aff0 = index mod 16, Aff1 = index / 16 |
| IPA | 40 bits (the framework's maximum here) |
| kernel | arm64 `defconfig` + virtio-mmio/EROFS/overlayfs/9P/SBSA UART built in, no modules, 16 KiB pages (`HV_PAGE_SIZE=4k` for 4 KiB) |
| console | `ttyAMA0`; `--verbose` shows the kernel's messages and the VMM's notes |

The guest is not trusted. Every guest address is checked against its RAM, queue sizes and
descriptor chains are bounded, and 9P names resolve below the share, as in mode 0.

### Signing

`hv_vm_create()` needs the entitlement `com.apple.security.hypervisor`
(`desktop/cleverbox_hv.entitlements`). `tools/build_hv.sh` signs ad hoc:

```sh
codesign -s - -f --entitlements desktop/cleverbox_hv.entitlements out/cleverbox_hv
codesign -d --entitlements - out/cleverbox_hv    # [Key] com.apple.security.hypervisor  [Value] true
```

On this Mac (`kern.hv_support: 1`) that is enough: `hv_vm_create` returns `HV_SUCCESS`. Signed
without it, the runner stops with exit status 255 and names the missing entitlement.
`test_hv.py` checks both.

## Measured

Apple M5 Max (18 cores: 6 "super", 12 "performance"), 48 GiB, macOS 27.3, 2026-12-16. Other
sessions kept the machine busy throughout, at load averages of 8 to 37. Boot times come from
`test_hv.py`, 8 boots per row, 2 GiB guests.

| vCPUs | boot-to-prompt, min | median | max | process, `--cmd 'uname -a'` | peak RSS |
|---|---|---|---|---|---|
| 1 | 71.0 ms | 73.4 ms | 78.8 ms | 123 ms | 327 MiB |
| 8 | 99.0 ms | 108.5 ms | 129.8 ms | 163 ms | 343 MiB |
| 16 | 127.8 ms | 146.5 ms | 157.7 ms | 276 ms | 349 MiB |

*Boot-to-prompt* runs from the kernel's first instruction to the init's ready mark, with the
root, shares and network mounted and up. Creating the VM before it takes 12 to 20 ms. *Peak
RSS* includes the guest RAM that the guest touched (4 GiB guests). Mode 0 needs 318 ms to its
prompt with 8 CPUs. Its 1-CPU warm start is 40 ms, but that boots BusyBox, not Omarchy.

A busy loop in bash on every vCPU (test_hv.py, under the load above): 5.4x of 8 on 8 vCPUs,
6.9x of 16 on 16. Each vCPU is a host thread, so the scheduling of macOS decides how much of
each core a vCPU gets.

### Geekbench 6

Geekbench 6.7.3 for Linux/AArch64 (preview) in Omarchy. It is uploaded through `--net`
(`jit/unkernel_net.c`), which is how this build computes its scores.
`tools/run_omarchy_hv_geekbench.sh`, 12 GiB guest:

Every upload this mode made on 2026-12-16 is listed below, and none was left out. *Load* is
the host's 1-minute load average at the start and end of the run, from other sessions' work.

| vCPUs | guest pages | archives | load | single-core | multi-core | result |
|---|---|---|---|---|---|---|
| 8 | 4 KiB | read over 9P | 8 → 17 | 3,217 | 13,955 | https://browser.geekbench.com/v6/cpu/19605463 |
| 16 | 4 KiB | read over 9P | 13 | 3,297 | **21,219** | https://browser.geekbench.com/v6/cpu/19605472 |
| 16 | 16 KiB | read over 9P | 35 → 37 | 1,983 | 8,137 | https://browser.geekbench.com/v6/cpu/19605514 |
| 8 | 16 KiB | in guest RAM | 9 → 7 | 3,342 | 14,909 | https://browser.geekbench.com/v6/cpu/19605595 |
| 16 | 16 KiB | in guest RAM | 7 → 33 | 2,339 | 8,595 | https://browser.geekbench.com/v6/cpu/19605615 |
| 16 | 16 KiB | in guest RAM | 7 → 21 | **3,372** | 17,087 | https://browser.geekbench.com/v6/cpu/19605726 |

Against mode 0 (`unkernel.wasm`, 8 CPUs, https://browser.geekbench.com/v6/cpu/19605380):

| | mode 0, wasm | mode 3, hv (best) | factor |
|---|---|---|---|
| single-core | 174 | 3,372 | 19.4x |
| multi-core | 695 (8 CPUs) | 14,909 (8 vCPUs), 21,219 (16 vCPUs) | 21.5x, 30.5x |
| wall time of the run | 35 min | 4 to 5 min | |

How close this is to the M5 Max without a VM was not measured: this Mac has no native
Geekbench to compare with. The single-core score stayed at 3,200 to 3,400 in every run that the
other work left alone, short of the 3,500 to 4,000 this mode was aimed at. Multi-core depends
most on what else runs: 21,219 when the load stayed near 13, and 8,137 to 17,087 when it rose.
16 KiB pages made a memory-heavy Python task 6% faster than 4 KiB pages (2.48 s against
2.65 s, three runs each, interleaved), so they are the default. The Geekbench runs were too
disturbed to show that difference.


## Files

| file | what |
|---|---|
| `jit/unkernel_hv.h`, `jit/unkernel_hv.c` | the VMM: device tree, PSCI, UART, virtio-mmio blk/net/9p/rng, vCPU threads, `--exec-mode` |
| `desktop/cleverbox_hv.entitlements` | `com.apple.security.hypervisor` |
| `tools/build_hv.sh` | kernel (Linux 7.3.9, pinned sha256, Docker), initramfs (BusyBox + init), `out/cleverbox_hv` |
| `tools/run_omarchy_hv_geekbench.sh` | Geekbench 6 in Omarchy on 8 and 16 vCPUs, scores and URL to JSON |
| `tests/conformance/test_hv.py` | boot, SMP, exit status, timeout, 9P ro/rw, net, entitlement, wasm mode |
| `jit/unkernel_host.c` | one function (`exec_mode`): `--exec-mode hv` execs `cleverbox_hv` next to it |
