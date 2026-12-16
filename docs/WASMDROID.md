# Android 17 on cleverWASM

[wasmdroid](https://github.com/Aditya1404Sal/wasmdroid) is LineageOS 24 (Android 17, ARM64) on a Linux kernel
compiled to WebAssembly, made for the browser. Here the same release files run natively on macOS, without a
browser: 4 or 8 CPUs, a 1080x1920 screen drawn by the Mac's GPU, touch, keyboard, and copy-on-write snapshots.

![Home screen, app drawer, a calculation and Settings on the 8-CPU phone](wasmdroid.png)

```sh
tools/build_unkernel.sh && tools/build_cleverbox.sh lib     # CLEVER_BIN: CleverLang 0.3.2
tools/fetch_wasmdroid.sh                                    # download, check, unpack, import (5 GB on disk)
tools/run_wasmdroid.sh --cpus 8 info                        # uname, nproc, Android's properties
tools/run_wasmdroid.sh --cpus 8 exec 'service list' out.png # any command as root, and the screen after it
tools/run_wasmdroid.sh --cpus 8 demo DIR                    # touch it: a PNG of every step
tools/run_wasmdroid.sh --cpus 8 bench                       # the numbers below
tools/run_wasmdroid.sh --cpus 8 boot out.png                # a cold boot instead of a resume
python3 tests/conformance/test_wasmdroid.py                 # 56 checks on both phones
tools/build_cleverbox.sh && open out/CleverBox.app          # "Android 17 (wasmdroid SMP)" in the sidebar
```

Needs macOS on Apple silicon and an installed Chromium- or Electron-based app that is not too old (VS Code, for
example): its ANGLE library is used to reach Metal. `CW_ANGLE_DIR` names another directory with `libEGL.dylib` and
`libGLESv2.dylib`. None of the downloaded files belongs in this repository; they stay in
`~/.cache/clever-wasm/wasmdroid`.

## Measured

Apple M5 Max (18 cores), macOS 27.3, 2026-12-16. **Other programs kept the Mac busy**; each table says how much.
Single runs moved by up to 2x with that.

| Resume, from the start of the process (load average 10) | 4 CPUs | 8 CPUs |
|---|---|---|
| Kernel running again (from the restore) | 1.7 ms (1.4 to 2.1) | 2.1 ms (1.4 to 2.2) |
| A command in the root shell has answered | 217 ms (159 to 295) | 192 ms (171 to 268) |
| **First lit picture** | **417 ms** (376 to 456) | **468 ms** (445 to 484) |
| A 100 ms swipe, begun at that picture, shows on the screen | 553 ms (511 to 591) | 607 ms (580 to 627) |
| Resident memory by then, peak | 1055 MiB | 1240 MiB |
| ... after a whole benchmark run with apps and compilers | 1670 MiB | 1514 MiB |

Medians (min to max) of 10 runs. Earlier sets gave 370 to 808 ms (4 CPUs) and 392 to 622 ms (8 CPUs), with the
higher ones at a load of 17 to 29. The first run after a build also compiles the kernel and takes about 5.5 s.

For comparison, the browser version is quoted at about 2.6 s to a resumed phone and 3 GB of memory. Those two
figures were given to us. We did not measure them, and not on this Mac, so the factor of 4 to 6 in time and of 2 to 3 in
memory is an indication, not a benchmark of one against the other.

| Snapshots of the running phone | 4 CPUs | 8 CPUs |
|---|---|---|
| Taking one (load 10 to 29): the phone stands still for | 5.8 to 7.6 ms | 5.1 ms |
| Going back: kernel running | 0.6 to 0.7 ms | 0.7 ms |
| Going back: picture on the screen | 267 to 384 ms | 214 ms |

Going back to a snapshot restores memory, the data disk and the GPU. The GPU is nearly all of the time: the
renderer starts again and fills 100 textures and buffers.

| Display and touch | 4 CPUs | 8 CPUs |
|---|---|---|
| Frames per second while a finger drags the app drawer (display: 60 Hz), load 20 to 29 | 45 (36 to 49) | 46 (43 to 49) |
| ... at a load of about 10 | 54 (48 to 56) | not measured |
| From moving a finger to the drawer moving in the shown pixels | 40 to 61 ms | 63 ms |
| From touching a calculator key to the key lighting up | 260 ms | 274 ms |

The second latency contains Android's own wait: a touch could be the start of a scroll.

**Several CPUs.** 16 equal jobs inside Android, on 1, 4 or 8 CPUs of the 8-CPU phone (`taskset`), all with the same
answers. The sizes took turns; best of 5 runs, for `dex2oat` best of 2.

| Work in the guest | 1 CPU | 4 CPUs | 8 CPUs |
|---|---|---|---|
| Arithmetic in `sh`, 16 processes | 16.90 s | 4.89 s (3.5x) | 3.02 s (**5.6x**) |
| `sha256sum` of 16 x 16 MB | 3.66 s | 1.08 s (3.4x) | 0.72 s (**5.1x**) |
| `dex2oat`, ART's compiler, on the calculator app | 77.0 s | 27.2 s (2.8x) | 19.3 s (**4.0x**) |

| Cold boot from the disk image (1 run each) | 1 CPU | 4 CPUs | 8 CPUs |
|---|---|---|---|
| `sys.boot_completed` | 71.6 s | 44.8 s | 32.8 s |
| Launcher in front and at rest | 107 s | 61 s | 41 s |

A cold boot works at any CPU count and needs no snapshot, but a resume is 60 to 100 times faster. The release's own
snapshots record 33 s for the cold boot they were made from, on an unknown machine. We are not faster there.

## How it works

```
android.img (read-only)   data-*.img (a clone per machine)   phone-*.snap (mapped copy-on-write)
          └──────────────────────┬───────────────────────────────────┘
 unkernel.wasm (Linux + SMP, 18,566 functions) in the cleverWASM ARM64 JIT, one thread per CPU
   │ kwemu: Android's ARM64 programs     jit/unkernel_kwemu_jit.c compiles their hot code
   │ virtio-gpu rings                    vsock 1022: root shell         input devices
   ▼                                                                         ▲
 desktop/wasmdroid_machine.h   renderer thread: fences, scanout, GPU state in snapshots
   ▼                                                                         │
 desktop/wasmdroid_virgl.c     virgl.wasm (virglrenderer) in the same JIT, its WebGL2 calls to ANGLE → Metal
   ▼                                                                         │
 shared memory  ──►  CleverBox.app's Metal viewport, or a PNG  ──  mouse, trackpad, keyboard
```

* **The release files.** The page serves the system image with its chunks in another order, so that a browser can
  stream it. `desktop/wasmdroid_unpack.py` puts them back and checks the SHA-256 that the page has for the result.
  `.kwsparse` files (`KWSPARS1`: a size, a list of block numbers, the blocks) become sparse files.
* **`.kwsnap` snapshots** are read once by `unkernel_host --import-kwsnap` and written as a snapshot of ours
  (3.5 to 4.5 s), which machines then map instead of reading.
* **Copy-on-write.** Memory is mapped privately from the snapshot file. A disk given as `FILE:cow` is cloned with
  APFS's `clonefile`, so every machine and every snapshot has its own disk and only changes take space.
* **3D.** Android draws with OpenGL ES through Mesa's `virgl` driver and virtio-gpu. The release's `virgl.wasm`
  turns that into WebGL2 calls; all 584 of its functions compile to native code, and ANGLE does on Metal
  what it does in the browser. Finished pictures go through an `IOSurface` into the shared memory.
* **The root shell** is the release's own vsock service on port 1022, the one the page's terminal uses.

### What the kernel asks of its host

`unkernel.wasm` imports its memory and 75 functions.

| Imports | Answer |
|---|---|
| `memory`, `wasm_switch_to`, `wasm_snapshot_point`, `wasm_dump_stacktrace` | fibers, snapshots |
| WASI: `random_get`, `clock_time_get`, `proc_exit`, `fd_*`, `poll_oneoff`, `sched_yield`, `args_*`, `path_open` | console, clock, random numbers |
| `kw_host_jit_{caps,compile,free}` | native code for hot guest code |
| `wasm_driver_block_*` | disks, with `DISCARD` and `WRITE_ZEROES` since Android needs them |
| `wasm_driver_virtio_*` | virtio-gpu: 2D, and 3D with `--virgl` |
| `wasm_driver_input_*`, `wasm_driver_vsock_*`, `wasm_driver_console_size`, `wasm_driver_fb_*` | touchscreen and keyboard, root shell, sizes, `/dev/fb0` |
| `wasm_driver_net_*` | no card; a restored phone that has one finds its cable unplugged |
| `wasm_driver_{usb,camera,sound,serial,shm}_*` | "no such device"; 0 from functions that only an existing device would call |

## In CleverBox.app

The sidebar has the phone with 4 and with 8 CPUs. The mouse is a finger, two fingers on the trackpad scroll, a right
click or Esc is Back, a middle click is Home. The terminal runs each line as root. *Snapshot* and *Restore* work as
for the other machines; before the first snapshot, *Restore* goes back to the phone as it was resumed.

## What was checked, and what was not

`tests/conformance/test_wasmdroid.py` (56 of 56) resumes both phones and checks the CPUs, properties and
services, the PNG without any window, that each touch changes the picture, that tapping `12 × 72 =` leaves 864 in
the calculator's history, and that a restore brings back screen, disk and CPUs.

`CleverBox --smoke-test android4|android8` does the same in the app with real AppKit mouse and key events. It
passes on both, but **the Mac's screen was locked while this was made**. macOS shows nothing of any window then, so
the frame rate of the window and a screenshot of the whole window are missing. `androidN-viewport.png` is what the
app's viewport code draws from the live phone, into a texture instead of the window. Scrolling with two fingers and the
middle click have not been tried by hand.

## Limits

* No network, sound, camera, USB or Bluetooth.
* Programs run much slower than on a phone: Android's ARM64 code is emulated inside WebAssembly. Resuming is fast,
  computing is not; `dex2oat` on 8 CPUs compiled the Settings app in 86 s.
* In one of four 8-CPU benchmark runs, one drag of about 150 had no visible effect within 5 s. It did not
  happen again, and the cause is not known.
* Snapshots are trusted input. The renderer checks its part; do not import one from somebody you do not trust.
