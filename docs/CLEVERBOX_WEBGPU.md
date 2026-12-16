# WebGPU in CleverBox: a desktop compositor on Metal

Guest programs draw with WebGPU. Every call passes a state machine written in CleverLang and every
WGSL shader is compiled to Metal's language by a CleverLang compiler. Both are free of trap sites, and
the arithmetic that keeps a guest inside its own memory is proven. This document covers what is needed
to draw a desktop: textures, depth, blending, indexed meshes, and a way in for Linux programs.

**What runs today.** An Omarchy-style compositor (`desktop/guest/compositor.c`) with tiled and floating
windows, glass blur, shadows, a Waybar and a textured 3D window. The same C file runs as a Wasm guest,
as a native process, and as a static aarch64 Linux program inside unkernel. All three produce the same
bytes.

**What does not.** Hyprland, Mesa and existing Vulkan or Wayland programs do *not* run on this. They
need a Vulkan driver in the guest that speaks to this layer, and nobody has written it. The compositor
here has no Wayland socket; its clients are functions in the same program. What it shows is that the
rendering such a driver would ask for is there, correct and fast enough. `docs/CLEVERBOX.md` lists
textures, depth, blending, index buffers, indirect draws and multiple targets as missing; that list
is out of date with this change.

## The parts

```
 Wasm guest ── imports "wgpu" ───────────────┐
                                             ├─ cleverbox_bridge.c ─ webgpu_state.clvr ─ metal_shim.m ─ GPU
 Linux guest ─ clever_wgpu_client.c          │      (one table        (every check)       (Metal calls)
     └─ frames over a ring file on 9P,       │       per guest)
        a Unix socket or vsock ── wgpu_linux_bridge.c     └─ webgpu_wgsl_msl.clvr (WGSL → MSL)
```

| File | What it does |
| --- | --- |
| `src/webgpu_state.clvr` | Resource table, handles, usages, ranges, pipelines, passes, draws, frame and ring checks |
| `src/webgpu_wgsl_msl.clvr` | WGSL parser, type checker and MSL generator, no allocation |
| `src/webgpu_laws.clvr` | 39 laws about the arithmetic of both |
| `desktop/metal_shim.m` | Executes what was validated. Trusted. |
| `desktop/cleverbox_bridge.c` | Wasm imports; moves data between guest memory and the shim. Trusted. |
| `desktop/wgpu_linux_bridge.{h,c}` | Server for Linux clients, and the command `cleverbox-wgpu`. Trusted. |
| `desktop/guest/wgpu.h`, `clever_wgpu_client.{h,c}` | The guest's API; the same functions in Wasm and Linux |

### State machine

- **Textures**: 2D, one level, 13 formats (8-bit colour with and without sRGB, `rgba16float`,
  `r32float`, `r32uint`, `rgb10a2unorm`, depth and depth-stencil), each with its WebGPU usages. New
  textures are zero. Uploads and copies check the rectangle, the pitch and the source length.
- **Samplers**: nearest or linear, clamp, repeat or mirror, optional comparison.
- **Pipelines**: up to 8 colour targets with write masks, blending with all factors and operations
  but dual-source, depth compare/write/bias, stencil per face, culling, strips, lines and points.
- **Draws**: direct, indexed (`uint16`, `uint32`, base vertex, strips with restart) and indirect;
  indirect dispatch. Scissor rectangles are cut to the target, viewports must be finite.
- A pass cannot sample what it renders to. Resources destroyed after they were bound are noticed at the draw.

Index values and indirect arguments live in GPU memory, where the host cannot check them. So vertex
attributes are not fetched by Metal's fixed function but by generated shader code that limits each
index to the last whole element in the buffer. A wild index reads the last vertex, never other memory.

### WGSL

New: textures (sampled, depth, storage) and samplers with all their built-in functions, `f16`, packed
vectors, bit fields, `modf`/`frexp`/`ldexp`, compare-exchange, `workgroupUniformLoad`, derivatives,
`@align`/`@size`/`@id`, interpolation modes, constant expressions in attributes and array sizes,
`continuing`, `enable` and `requires`.

Measured against all shaders of Naga's test suite (wgpu commit `c1581b3`), each compiled by us and then
by Apple's compiler:

| | Compile | Before | Rejected by Metal |
| --- | --- | --- | --- |
| Naga's inputs | 122 of 192 | 62 | 0 |
| WGSL written by Naga | 127 of 180 | 86 | 0 |

This is not full Naga compatibility. Most of the rest use extensions of wgpu that WebGPU does not have:
ray tracing, mesh shaders, 64-bit and 16-bit integers, `f64`, binding arrays, `var<immediate>`,
cooperative matrices, multiview, external textures, early depth tests. Also refused, although they are
WebGPU or an optional feature of it:

- subgroups, dual-source blending, `clip_distances`
- `override` without a default (the API has no pipeline constants)
- abstract constants outside 32 bits, abstract arrays used with two element types, and `i32()` as a `case`
- texture offsets on 1D textures
- more than 32 module variables, 32 bindings, 16 buffers per stage or 16 vertex inputs

A refused shader returns an error with line and column. The compiler never hands on what it does not
understand.

The state machine accepts only 2D single-sample textures, so there are no mipmaps, cube maps, arrays,
3D textures or multisampling at run time, although the compiler knows their types. Indexed indirect
draws, render bundles, queries and timestamps are missing too.

### Linux bridge

A call is a frame: size, operation, flags, the handle number the client chose, 64-bit arguments, then
bytes. Calls that return nothing are queued until a submit, so a frame of the desktop costs two round
trips. The server never reads the client's memory while it checks: frames are copied first, then
`cw_gpu_frame_ok` decides and the call takes the same path as a Wasm import. (Only the contents of
buffers in the shared arena can change at any time, and they are never trusted.) Each client has its own
table, so it cannot name another's resources, and its own memory budget.

| Transport | State |
| --- | --- |
| Ring file on a 9P mount | Works in unkernel as it is. This is what the Linux numbers below use. |
| Unix socket | Works for processes on the Mac. Adds a shared arena, where buffers need no copy. |
| vsock | Compiled into the client, **never run**: the unkernel host accepts only its own port 564 |

```sh
cleverbox-wgpu --ring DIR/ring --size 1920x1200 --window &
out/unkernel_host unkernel.wasm --mount DIR:/mnt/gpu --cmd '/mnt/gpu/compositor ring:/mnt/gpu/ring --frames 1200'
```

## The compositor

One frame: the clients draw text into memory and upload one rectangle per changed row; the 3D client
draws two indexed cubes with depth test into a colour and a face-number target, textured with the
terminal's live surface; wallpaper, shadows and tiles are composed; a dual-Kawase chain of five passes
blurs the result; the bar and the floating window are drawn over it with glass that shows that blur.
The wallpaper comes from one compute dispatch into a storage texture. Eight passes, about 80 calls, all
shaders in `desktop/shaders/compositor.wgsl`.

`python3 desktop/test_omarchy_compositor_webgpu.py --save DIR` writes pictures of it.

## Proofs

`src/webgpu_laws.clvr`: 39 of 39 proven, 0 failed, 0 vacuous. The new ones say that

- a texture's size is exact, an accepted rectangle has every texel inside, an accepted copy every byte;
- a scissor rectangle is the intersection with the target; an accepted viewport is finite;
- an accepted index range lies in its buffer; the last element a shader can fetch ends inside its buffer;
- a blend word means exactly one choice of factors and operations;
- a handle of one kind never resolves as another;
- an accepted frame holds its header, arguments and payload without overlap; ring copies stay in the ring.

The laws are about these functions. That the callers use them in every place is by construction of the
code and by test, not by proof. That generated MSL means the same as the WGSL is tested, not proven. The C
and Objective-C files are outside the proofs.

## Tests

| `desktop/test_webgpu_metal.py` | 23,408 checks |
| --- | --- |
| Drawing | 14 cases, each with hand-written WGSL and with Naga's output: filtering, 8 blend states, 8 depth comparisons, stencil, indexes, restart, indirect, 3 targets, copies, 7 formats. Every pixel equals a model computed in Python; linear filtering may differ by 1/255. |
| Shader semantics | 43 values and 6,000 random expressions, bit for bit; 48 values of the texture and other built-ins |
| Attacks | 89 calls refused with the expected error, no GPU error, the sandbox works afterwards |
| Shaders | 47 files; of their mutants, Metal accepts each one that we accept |

| `desktop/test_omarchy_compositor_webgpu.py` | 2,892 checks |
| --- | --- |
| Whole desktop, 512×320 | 158,975 pixels against a second implementation in Python: largest error 1/255. The shaded inside of the cubes is left out. |
| 3D scene | Face numbers at 3 times equal a ray caster, about 165,000 pixels each, edges included |
| Text | 1,716 characters read back from the framebuffer, no error |
| Three routes | 28 drawing results and 3 desktops, byte for byte the same from Wasm, native and Linux |
| Hostile clients | 13 crafted streams, 300 mutated sessions, 3 rings with false counters. Also run once with the address and undefined-behaviour sanitizers: clean. |

Seven deliberate errors in the shim (blend factor, depth write, base vertex, stencil reference, mirror
mode, write mask, scissor) and one in the blur shader each made these tests fail.

## Measurements

Apple M5 Max, macOS 27.3, 2026-12-16, load average about 16 from other jobs, which explains the spread.

| What | Frames per second |
| --- | --- |
| Desktop offscreen, Wasm guest, 1920×1200 | 4,880 to 4,964 (GPU 0.17 ms a frame) |
| Desktop offscreen, Wasm guest, 3456×2234 | 1,011 to 1,548 (GPU 0.7 to 1.4 ms) |
| Desktop offscreen, native process, 1920×1200 | 3,784 to 4,547 by socket, 2,380 to 3,402 by ring |
| Desktop offscreen, Linux guest, 1920×1200 | 579 to 1,760 |

**120 Hz on the display is not confirmed.** The Mac's screen was locked during this work. macOS then
shows no frames, and the display's timestamps, which are the only real evidence, do not exist. What was
measured is the pace at which the 120 Hz display's layer took frames: 120.0 a second from the Wasm
guest in every run, and 100 to 120 from the Linux guest depending on the load. The test prints
`NOT MEASURED` in this case. Run it with the screen unlocked: it then requires 98% of the display's
rate, by the display's own timestamps, from both guests.

A Linux guest's slow frames are those where the terminal scrolls: its CPU work runs translated, and
the whole surface is uploaded.

## Building and running

```sh
export CLEVER_BIN=.../cleverlang-031-flow-switch/.lake/build/bin/clever    # prints "clever 0.3.0" all the same
python3 desktop/test_webgpu_metal.py
NAGA_TESTS=.../wgpu/naga/tests python3 desktop/test_webgpu_metal.py        # with Naga's whole suite
UNKERNEL_WASM=.../unkernel.wasm python3 desktop/test_omarchy_compositor_webgpu.py
bash tools/verify_all_proofs.sh src/webgpu_laws.clvr
```

Needs `zig` for the guests. The tests build what they use, with `--require-noabort`, into
`out/cleverbox`. They do not use `tools/build_cleverbox.sh lib`, which at the base commit of this work already
fails: `desktop/cleverbox_linux.c` and `desktop/kwemu_snapshot.c` do not match the current `jit/unkernel_*.c`.
