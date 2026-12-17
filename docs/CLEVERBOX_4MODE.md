# CleverBox: one desktop, four execution modes

CleverBox.app runs workspaces: Omarchy (Arch Linux ARM64 with Hyprland), a bare Linux, or Android 17.
Any number can run at once, each in a process of its own. Omarchy and the bare Linux run in four modes,
and in all four Omarchy's OpenGL is drawn by the Mac's GPU.

| Mode | Kernel | Guest programs | Helper |
|---|---|---|---|
| Wasm Turbo | Linux 7.3.8 as WebAssembly, in the Tier-2 JIT | translated by kwemu, then the same JIT | `cleverbox-linux` |
| ARM64 SFI | the same | checked ARM64 code in a software sandbox, on the CPU directly | `cleverbox-linux` |
| Hypervisor | native ARM64 Linux 7.3.9 | on the CPU, in Hypervisor.framework | `cleverbox-hv` |
| AOT Zero-JIT | Linux 7.3.8, compiled ahead of time by wasm2c and clang | interpreted | `cleverbox-aot` |

Android runs in the Wasm mode only.

## How the guest's OpenGL reaches Metal

    program or Hyprland ─ Mesa (virgl) ─ virtio-gpu ─ virglrenderer ─ ANGLE ─ Metal ─ shared memory ─ the app's window

- `virtio-gpu` offers `VIRTIO_GPU_F_VIRGL` and two capsets. Its 3D commands are handled in one place for
  all modes, `desktop/wasmdroid_machine.h`. The Hypervisor mode has its own queues around it
  (`gl_queues()` in `desktop/cleverbox_hv.c`). The renderer has a thread of its own, so no guest CPU waits for it.
- virglrenderer is `virgl.wasm`. The JIT compiles it, also in the Hypervisor mode. For AOT
  `tools/build_cleverbox.sh` makes C of it and links it (`desktop/cleverbox_virgl_aot.c`).
- ANGLE is copied into the app from an Electron app in `/Applications`.
- Finished pictures are copied to shared memory, where the app's own Metal code draws them
  (`desktop/shaders/framebuffer.wgsl`, through the verified WebGPU core). That is one copy for each picture.
- `PIPE_FORMAT_B10G10R10X2` is not offered to guests: virglrenderer cannot save it, and a machine that
  used it could be neither saved nor moved to another mode.

Without `virgl.wasm` or ANGLE the app still builds. The guests' CPUs draw then, and the app says `CPU 2D`.

## What the bar shows

- **Metal 3D (virgl)** or **CPU 2D**: what the helper reports. The tooltip has ANGLE's name of the device.
- **Guest … FPS**: pictures that the guest gave its display in the last second, not the window's refresh.
  A still desktop draws none and shows `idle`.
- **0 PROT_EXEC · 0 MAP_JIT** (AOT): every two seconds the helper walks the kernel's list of its memory and
  counts executable mappings that are not signed files. Its signature has no `allow-jit`.
- **0 traps · 0 unsafe**: counted by the CleverLang compiler in the WebGPU core, which draws the window.

## Measured

2026-12-17, Apple M5 Max, macOS 27.3, 8 guest CPUs, 3 GiB. Other work ran on the Mac at the time.

Without a window (`desktop/test_modes.py`, 1280×800 at 60 Hz, `eglgears_wayland`):

| Mode | `+virgl` in dmesg | Guest's OpenGL | Pictures/s | Executable maps | Saved or restored | Shutdown |
|---|---|---|---|---|---|---|
| Hypervisor | yes | virgl | 59 | 1 | yes | clean |
| ARM64 SFI | yes | virgl | 58 | 17 | yes | clean |
| Wasm Turbo | yes | virgl | 59 | 17 | yes | clean |
| AOT | yes | virgl | 59 | **0** | yes | clean |

In the app (`--smoke-test omarchy`, about 2416×1704 at 120 Hz):

| Mode | Desktop | Guest pictures/s | Drawn in the window/s |
|---|---|---|---|
| Hypervisor | 4.2 s from the kernel | 120 | 119 |
| ARM64 SFI | 14.5 s from the kernel, then kept for later workspaces | 120 | 120 |
| Wasm Turbo | 2.4 s, moved over from another mode | 117 | 117 |
| AOT | 1.7 s, moved over from another mode | 101 | 101 |

With the Mac under heavy load (load average over 30) SFI fell to 58–83 pictures/s in some runs.
eglgears measures the path, not the GPU: it is a light program. Guests see OpenGL ES 3.0, and OpenGL 2.1.

## Limits

- The Hypervisor mode has another kernel, so a session does not move between it and the other three.
  Each side keeps its own.
- The other three have just under 4 GiB, because their kernel is wasm32.
- AOT interprets guest programs: pictures are fast, starting programs is not. The first desktop of a new
  shape is prepared once with SFI.
- Vulkan and video decoding do not use the GPU, and there is no sound.
- The helpers are compiled for the CPU that builds them, and signed ad hoc: not for distribution as they are.

## Shortcuts

| | |
|---|---|
| ⌘N | new workspace |
| ⌘1–9, ⌘⇧[ and ⌘⇧] | go to a workspace |
| ⌘D | next view: Desktop, Split, Terminal |
| ⌘\\ | sidebar |
| ⌘⇧H | presentation mode |
| ⌥⌘1–4 | Wasm, SFI, Hypervisor, AOT |
| ⌥⌘S, ⌥⌘Z | snapshot, restore |
| ⌘R, ⌥⌘P | start or save and stop, pause |
| ⌃⌘K | give every key to the guest |
| ⌘V, ⌘C | paste the Mac's clipboard into Omarchy, copy out of it |

Command is the guest's Super key; the right one always is.

## Build

    tools/build_cleverbox.sh          # out/CleverBox.app
    tools/build_cleverbox.sh lib      # out/cleverbox: the helpers alone
    tools/build_cleverbox.sh test     # everything, and all tests; the last one opens a window

The header of the script lists what it takes from elsewhere. None of it is in git: the Linux kernels
(`UNKERNEL_WASM`, and `HV_GUEST` from `desktop/hv/build_guest.sh`), the ahead-of-time kernel
(`CLEVERBOX_AOT`), `virgl.wasm` (`tools/fetch_wasmdroid.sh`), ANGLE, and the Omarchy image
(`tools/build_omarchy_rootfs.sh`). What is missing turns off its mode or feature with a message.
