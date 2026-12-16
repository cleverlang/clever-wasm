# Omarchy in CleverBox

The real [Omarchy](https://omarchy.org) desktop (Arch Linux ARM64, Hyprland, Omarchy's Quickshell bar)
on several virtual CPUs, inside `unkernel.wasm`: Linux 7.3.8 compiled to WebAssembly, running in the
cleverWASM JIT. No hypervisor is involved.

```sh
tools/build_omarchy_rootfs.sh            # the disk image; needs Docker. 12 min the first time
tools/build_unkernel.sh && tools/build_cleverbox.sh
open out/CleverBox.app                   # choose "Omarchy ARM64 (SMP)"
```

The image goes to `~/.cache/clever-wasm/omarchy/`, not into this repository. `OMARCHY_IMAGE` names another one.
Without the app:

```sh
K=path/to/unkernel.wasm  I=~/.cache/clever-wasm/omarchy/omarchy-arm64.erofs
out/unkernel_host $K --cpus 4 --mem 3072 --disk $I --append omarchy.boot=text --net --shell
out/unkernel_host $K --cpus 4 --mem 3072 --disk $I --display 1280x800 --screenshot desk.png --timeout 90 --shell
```

## Using it

* The app's first start boots the desktop and saves it once it has come to rest. Later starts
  resume that saved desktop. *Start from scratch* boots again; a changed image or kernel does so by itself.
* Command is the guest's Super key, except Command-Q and Command-H. Super+Return opens a terminal.
* User `omarchy`, password `omarchy`; the app's console is a root shell. `desk COMMAND` runs a command in the desktop session.
* The disk is read-only with a layer in memory above it: **what you change is gone after a
  restart**, except for what the saved desktop contains.
* Boot switches, with `--append`: `omarchy.boot=desktop|console|text`, `omarchy.session=hyprland|sway`.

## How it fits together

| Part | What it does |
| --- | --- |
| `tools/build_omarchy_rootfs.sh`, `tools/omarchy/` | Arch Linux ARM (pinned hash and signature), Omarchy 4.6.1 and its packages as a compressed EROFS image, with the shader and QML caches of a first session |
| `jit/unkernel_host.c` | Disks (`kwblk`), virtio-gpu 2D, `/dev/fb0`, keyboard, pointer, and all of it in snapshots |
| `jit/unkernel_net.c` | `--net`: ARP, DHCP, DNS, TCP and UDP through this process's sockets |
| `jit/unkernel_kwemu_jit.c` | Compiles the guest's hot AArch64 code, including all of its SIMD |
| `desktop/` | The machine in the app's window |

**The root is a disk image and not 9P.** 9P runs over a vsock connection to the host, which
does not survive a snapshot, so a root on it would be gone after every restore. 9P is there for sharing
folders (`--mount`).

**There is no GPU in the guest.** virtio-gpu carries finished pictures only; Mesa draws them
on the CPU with llvmpipe. Animations, blur and transparency are off for that reason. The first use of each
shader takes longest.

## Measured

Apple M5 Max (6 "super" and 12 "performance" cores), macOS 27.3, 2026-12-16. Other work kept the Mac at a
load average of 13 to 60 all day, so every time here is on the high side.

| 4 CPUs, 3 GiB, `test_omarchy.py` (two runs) | |
| --- | --- |
| Text boot to the root prompt | 434 to 476 ms |
| Desktop boot to the root prompt | 2.1 s |
| Desktop ready: bar and wallpaper drawn | 28 to 30 s |
| At rest, everything loaded | 54 to 55 s |
| Snapshot of the running desktop: guest paused | 4.6 to 5.8 ms |
| ... written to a file (1.1 GB) while it runs on | 1.7 s |
| Restore in the same process | 0.7 to 3.3 ms |
| Restore from the file in a new process, with its picture | 5 to 8.5 ms |
| Resident memory after such a restore | 254 MiB |
| Pointer, frames per second | 49 to 52 |
| CPU use of the desktop at rest | 0.5% |

In the app (8 CPUs), a fresh start reached the desktop in 26 to 52 s and a resume took 10 to 18 ms, with 0.3 to 0.7 GB
resident after a resume and up to 2.8 GB after a fresh start. The frame rate in the window is **not measured**: the Mac's screen was locked, and macOS
presents no frames then.

## Geekbench 6

Official scores of Geekbench 6.7.3 Preview for Linux/AArch64 in the Omarchy machine with 8 CPUs and 3,500 MiB:

| | Score | Integer | Floating point |
| --- | --- | --- | --- |
| **Single-core** | **174** | 224 | 108 |
| **Multi-core** | **695** | 607 | 894 |

Result: <https://browser.geekbench.com/v6/cpu/19605380> (2026-12-16). This is one run and not the best of several.
The Mac was not idle: the first eight workloads ran at about 4.3 GHz, then other programs took the fast cores and the
rest ran at 3.1 to 3.9 GHz. An idle Mac should score higher, the floating-point part most of all.

```sh
tools/run_omarchy_geekbench.sh --net --cpus 8      # 35 min; PUBLISHES the result on browser.geekbench.com
tools/run_omarchy_geekbench.sh --cpus "1 8"        # publishes nothing, and gives times instead of scores
```

The free Linux/ARM build computes scores only with an upload. `--no-upload` needs a Geekbench 6 Pro licence, which the
script takes from `GEEKBENCH_EMAIL` and `GEEKBENCH_KEY`. The binary is downloaded to `~/.cache/clever-wasm/geekbench/`.

Time per workload in that run, in seconds. These include Geekbench's pauses; they are not scores, and the
multi-core part does more work for some workloads:

| Workload | single: wall | CPU | multi: wall | CPU |
| --- | --- | --- | --- | --- |
| File Compression | 54.4 | 49.3 | 32.8 | 107.4 |
| Navigation | 42.5 | 37.4 | 25.0 | 78.2 |
| HTML5 Browser | 16.0 | 10.9 | 27.6 | 96.7 |
| PDF Renderer | 27.7 | 22.6 | 44.1 | 173.2 |
| Photo Library | 40.2 | 35.1 | 68.7 | 220.4 |
| Clang | 109.8 | 104.1 | 314.9 | 2041.0 |
| Text Processing | 76.4 | 71.0 | 70.2 | 82.9 |
| Asset Compression | 107.5 | 101.1 | 23.8 | 139.8 |
| Object Detection | 26.8 | 21.4 | 19.8 | 79.4 |
| Background Blur | 230.1 | 199.1 | 31.1 | 192.3 |
| Horizon Detection | 32.5 | 27.3 | 9.7 | 22.9 |
| Object Remover | 184.0 | 174.0 | 28.9 | 132.8 |
| HDR | 109.1 | 100.5 | 17.1 | 86.6 |
| Photo Filter | 62.1 | 56.0 | 15.7 | 41.8 |
| Ray Tracer | 70.2 | 73.3 | 17.8 | 61.0 |
| Structure from Motion | 134.1 | 120.9 | 20.5 | 106.3 |

**What limits it.** The guest's AArch64 code is translated twice: kwemu turns hot blocks into WebAssembly, which our JIT
compiles. A block is compiled only after 2^17 interpreted instructions, so code that keeps changing its path (Clang, Text
Processing) stays in kwemu's interpreter for long: 57 to 60% of the time in compiler-like programs. That threshold and
the interpreter are part of the kernel image. On this side, all SIMD, fused multiply-adds and atomics that kwemu emits are now
compiled; before that File Compression took 156 s instead of 60 s on one CPU.

**Scaling** was measured with one program that computes the same on every CPU: it costs 10.4 billion cycles alone,
83.7 for eight copies on 8 CPUs and 156.1 for sixteen on 16, so the runner itself adds no contention. There are no
official scores for 1, 4 and 16 CPUs.

## Known problems

* **The desktop start hung twice, and the cause is not known.** Hyprland ran but never drew a lit
  picture; the console kept working. It happened once in the app and once in the runner, both while
  the Mac's load average was 40 to 60. 387 later starts, each checked for a lit picture, did not repeat it. *Start
  from scratch* gets out of it.
* Keys can repeat right after a restore: the desktop has no compiled code yet and hears of the release late.
* The bar shows "disconnected" even with `--net`, as it asks NetworkManager, which is not there. The app does
  not turn the network on.
* No sound, and Omarchy's shortcuts for programs that are not in the image do nothing.
* Arch's packages roll: an image built on another day has other versions. Its `.json` lists them.

## Tests

```sh
python3 tests/conformance/test_omarchy.py        # 9 cases, about 105 s; --shots DIR keeps pictures
python3 tests/conformance/test_unkernel_net.py   # 17 cases, and --online for two more
out/CleverBox.app/Contents/MacOS/CleverBox --smoke-test omarchy          # or omarchy-resume
```
