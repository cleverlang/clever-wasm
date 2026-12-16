# CleverBox

A native macOS app that runs two kinds of sandbox side by side: a Linux 7.3.8 system
(`unkernel.wasm`) and WebGPU programs, both as WebAssembly in the cleverWASM ARM64 JIT. The WebGPU
implementation is written in CleverLang and draws through Metal.

```sh
tools/build_cleverbox.sh          # out/CleverBox.app
tools/build_cleverbox.sh test     # build, prove, run every test and the app's smoke test
open out/CleverBox.app
```

It also runs Android 17 with 4 or 8 CPUs: see [WASMDROID.md](WASMDROID.md).

The build needs an Apple Silicon Mac, `CLEVER_BIN` (CleverLang 0.3.2), clang and swiftc; there is no
Xcode project. `zig` is needed only for the tests and for rebuilding the demo guest. The Linux kernel is not in this
repository: point `UNKERNEL_WASM` at an `unkernel.wasm` and the script copies it into the bundle
(GPL-2.0, from [unkernel.dev](https://unkernel.dev)). Without it the app builds and says that it has
no kernel.

## Structure

```
CleverBox.app
  CleverBox (Swift)                                        cleverbox-linux (helper process)
  ├─ terminal, sidebar, HUD      <-- pty, control socket -->  unkernel.wasm in the JIT
  ├─ viewport thread             <-- shared /dev/fb0 pages --  + snapshots, virtio-gpu 2D
  │    demo_shader.wasm in the JIT
  │      │ import module "wgpu"
  │    desktop/cleverbox_bridge.c      signatures, guest memory access
  │      ├─ src/webgpu_state.clvr      is this request legal?  (handles, bounds, usages, budgets)
  │      ├─ src/webgpu_wgsl_msl.clvr   WGSL -> Metal Shading Language
  │      └─ desktop/metal_shim.m       does it
  └─ CAMetalLayer
```

| File | Role |
| --- | --- |
| `src/webgpu_state.clvr` | Resource table and validation: 512 slots in one caller-owned array |
| `src/webgpu_wgsl_msl.clvr` | WGSL compiler and shader reflection |
| `src/webgpu_laws.clvr` | 22 laws about the helpers that the table uses |
| `desktop/metal_shim.{h,m}` | Metal objects by slot. Trusts its caller; only the bridge calls it |
| `desktop/cleverbox_bridge.{h,c}` | Loads a guest, serves its imports; draws `/dev/fb0` |
| `desktop/cleverbox_linux.c` | Linux helper: `jit/unkernel_host.c` with a control socket |
| `desktop/CleverBoxApp.swift`, `Machines.swift`, `Terminal.swift` | The app |
| `desktop/guest/` | Guest programs (C, freestanding wasm32) |
| `desktop/wgslc.m` | Command-line WGSL compiler, Metal acceptance check, fuzzer |

## Guest ABI

The complete list of imports is at the top of `desktop/cleverbox_bridge.h`; `desktop/guest/wgpu.h`
declares them for C. It follows WebGPU's object model with `u32` handles:

- A handle is `generation << 16 | kind << 12 | slot`. A failed creation returns 0. Other calls return
  0 on success. `last_error()` returns the first error since it was last called.
- `map_guest_buffer(dev, ptr, len, usage)` makes a buffer **out of the guest's own pages**
  (`newBufferWithBytesNoCopy`). Nothing is copied: the GPU reads and writes Wasm linear memory. `ptr`
  and `len` must be multiples of 16 KiB.
- An unknown import, or a known one with the wrong Wasm signature, fails the load.

## What is checked, and by what

**By the CleverLang compiler.** Both modules compile with `--require-noabort`: 0 trap sites, no
`unsafe`, no heap allocation. They cannot crash, loop forever or read outside their arrays, whatever bytes a guest sends.
The build script counts trap sites and `unsafe` again on every build, stops if either is not 0,
and puts the counts into the bundle. The HUD shows those counts, not a fixed string.

**By proof** (`src/webgpu_laws.clvr`, `tools/verify_all_proofs.sh src/webgpu_laws.clvr`): 22/22, none
vacuous. 21 are decided by bit-vector reasoning over all inputs, one by a Lean proof.

| Laws | Statement |
| --- | --- |
| `gpu_range_*` | An accepted range lies inside its buffer with no wraparound, also as a sub-range and after memory grows |
| `gpu_zero_copy_*`, `gpu_aligned_*` | A zero-copy mapping covers whole pages inside the guest's memory and exposes no byte outside it |
| `gpu_word_in_arena`, `gpu_slots_disjoint`, `gpu_fields_disjoint` | Table accesses stay in the table; slots and fields never overlap |
| `gpu_handle_*`, `gpu_free_slot_dead` | Handles are unique and resolve only to what they were made for |
| `gpu_use_after_free`, `gpu_stale_handle_dead`, `gpu_generation_no_wrap` | A destroyed resource's handle never becomes valid again |
| `gpu_vertex_*`, `gpu_copy_first_last_row` | Every vertex fetch and every copied row stays inside its buffer |
| `wgsl_round_up` | Layout rounding is exact |

The laws cover these helpers. They do not prove that every call site uses them, that
the WGSL translation preserves meaning, or anything about the C, Objective-C and Swift code, Metal or
the GPU driver. Those are covered by tests.

**In the generated shader.** A guest's shader is untrusted code on the GPU, so the MSL is made
total: indexes are clamped to the bound range, division and shifts and float-to-int conversions are
defined for all inputs, all variables start at zero, and every loop draws on a budget of 268,435,455
iterations per invocation.

**By tests** (`tools/build_cleverbox.sh test`):

- `desktop/test_webgpu_metal.py`, on the real GPU through the real JIT: WGSL semantics bit-exact for
  hand-written and Naga-emitted source; 3 × 1,048,576 words hashed in place; 6,000 random typed
  expressions against an independent evaluator; a framebuffer equal to a CPU model; the demo scene;
  35 attacks, each refused with the expected error.
- `desktop/test_linux.py`: boot, snapshot and restore, resize, `/dev/fb0` pixels, input events.
- `wgslc --fuzz`: mutated shaders never crash the compiler, and Metal accepts everything it accepts.
- `CleverBox --smoke-test [--screenshot DIR]`: the app itself, with a real window. Prints its
  measurements as JSON and exits with 0 only if every step worked.

Two bugs that these tests found are worth knowing about:

- The compiler dropped parentheses around a last right operand, so `a - (b - c)` became `a - b - c`.
  The fixed semantic tests and the fuzzer did not notice; the white screen of the demo did. The random expression
  test was added for this class of error.
- Apple's Metal compiler computes `C / y` wrongly when `C` is a constant in
  `0xFFFFFF80..0xFFFFFFFF` (`0xFFFFFFFFu / 7u` gives `0x2492490a` on an M5 Max, macOS 27.3; a runtime
  dividend is exact). `cw_udiv` in the prelude halves the dividend and corrects the quotient.

## WGSL subset

Accepted: structs with exact host-shareable layout, `uniform` / `storage` / `workgroup` / `private` /
`function` variables, runtime-sized arrays, atomics, vectors and matrices, all control flow, functions
in any order, `const`, `override` (default value only), `ptr` parameters, barriers, derivatives, user
`@location` and `@builtin` inputs and outputs, vertex + fragment and compute entry points. The style
that Naga emits (a wrapper entry point, `var` temporaries, `loop` with `continuing`) is tested with
real Naga 31.0.1 output.

Rejected with an error: textures and samplers, `f16`, subgroups, `firstLeadingBit`,
`firstTrailingBit`, `extractBits`, `insertBits`, `frexp`, `modf`, `ldexp`, `quantizeToF16`,
`dot4U8Packed` and its relatives, and the `pack2x16*` / `unpack2x16*` family. Fixed table sizes also
apply: 16,384 tokens, 1,024 symbols, 16 resource bindings and 8 entry points per module.

## Other limits

- The API has no sampled textures, depth buffers, blending, indexed or indirect draws. A render pass has one colour
  target; topology is a triangle list.
- A rejected command is skipped and reported. WebGPU would invalidate the whole encoder.
- Binding one buffer as both read-only and writable in one pass is not rejected. The result of such a
  race is undefined but stays inside the guest's own buffers.
- The loop budget bounds each loop, not a frame. A shader can still keep the GPU busy until macOS
  resets it; the command buffer then fails and `ms_stats.gpu_errors` counts it.
- The app is signed ad hoc with the hardened runtime and `com.apple.security.cs.allow-jit`. It does not use the
  macOS App Sandbox. Guests are confined by the JIT's software fault isolation. The WebGPU
  guest shares the app's process; Linux has its own.

## Linux

`cleverbox-linux KERNEL.wasm --control FD [--shm FD] [--cpus N] [--mem MiB] [--disk FILE]` runs the kernel with a pty as its
console. The line protocol on the control socket is described at the top of
`desktop/cleverbox_linux.c`.

**Boot time.** The helper compiles all 15,849 kernel functions when the app starts, which takes about two
seconds. *Boot* then runs an already compiled kernel, so the boot time in the HUD goes from kernel
entry to the shell prompt and does not include compilation. The HUD's tooltip shows both.

**Snapshot and restore** keep the machine in its process. Guest memory is copied with
`mach_vm_remap(copy)`, so only pages that change later cost anything; the host's and emulator's own
state is about 1 MiB and is copied. There is one snapshot, held in memory. The app takes one at the
first prompt, so *Restore* works immediately; that first one is slower because it creates the mappings.

**`/dev/fb0`.** The helper answers `wasm_driver_fb_init` and friends. When a program opens the
device, its pixels are copied once into pages shared with the app and drawn from there by
`desktop/shaders/framebuffer.wgsl`, through the same checks and WGSL compiler as a guest's shader. The
viewport switches to it and back by itself. There is one buffer, so a frame can tear. While it is shown, the viewport sends
keyboard and absolute pointer events to the guest's evdev devices (`wasm_driver_input_init`).

```sh
# in the guest
exec 3<>/dev/fb0; head -c 1228800 /dev/urandom >&3      # noise in the viewport
exec 3>&-                                               # the demo comes back
```

## Guest 3D: from Linux to the CleverLang WebGPU core

**No 3D from the Linux guest works in CleverBox today.** Route A (2D scanout) exists, in
`jit/unkernel_host.c`; it runs the Omarchy desktop ([OMARCHY.md](OMARCHY.md)), which draws with the CPU. It is C, not the
CleverLang module that step 2 asks for. Route B is a design: what it builds on (the core, the WGSL compiler, the shim) exists and is tested.

Upstream unkernel has two separate routes to a GPU, and only one of them uses virtio-gpu:

| | Vulkan | OpenGL and KMS |
| --- | --- | --- |
| Guest driver | `libvulkan_kw.so` (Vulkan 1.2) | stock Mesa `virgl` on `/dev/dri` |
| Transport | **AF_VSOCK**, host CID 2, port 1018 | **virtio-gpu** over `kwvirtio` |
| Kernel imports | `wasm_driver_vsock_*`, IRQ 6 | `wasm_driver_virtio_*`, IRQ 10 |
| Payload | JSON commands + binary, SPIR-V | virtio-gpu control queue; virgl command stream |
| Upstream host | `vk-host.ts` on WebGPU, SPIR-V → WGSL with Naga | `virtio-gpu.ts`; virglrenderer on **WebGL2** |

So "Vulkan → Naga → WebGPU" arrives over vsock. virtio-gpu carries scanout and
virgl, and virgl does not produce WGSL.

### Route A: virtio-gpu 2D (scanout)

The smallest step. It gives the guest `/dev/dri/card0` with mode setting, shown in the viewport.

1. **Transport.** In `cleverbox_linux.c`, next to the framebuffer hooks, answer:

   | Import | Host action |
   | --- | --- |
   | `wasm_driver_virtio_init(index)` | device ID 16 (GPU) for index 0, otherwise 0 |
   | `wasm_driver_virtio_features(dev)` | `VIRTIO_F_VERSION_1` (bit 32) |
   | `wasm_driver_virtio_set_features(dev, f)` | accept a subset of the offer, otherwise `-EINVAL` |
   | `wasm_driver_virtio_config(dev, off, buf, len, write)` | 16-byte config: events, clear, `num_scanouts = 1`, `num_capsets = 0` |
   | `wasm_driver_virtio_status(dev, s)` | 0 resets the device and its queues |
   | `wasm_driver_virtio_queue_max(dev, q)` | ring sizes: queue 0 control, 1 cursor |
   | `wasm_driver_virtio_queue_set(dev, q, num, desc, avail, used)` | store the ring addresses |
   | `wasm_driver_virtio_notify(dev, q)` | process available chains |
   | `wasm_driver_virtio_interrupt(dev)` | return and clear the interrupt status; completions raise IRQ 10 |

   The rings are ordinary split virtqueues. Every address is an offset into the kernel's linear
   memory, so a ring and each descriptor need the check that the laws already cover:
   `gpuRangeOk(addr, len, memory_size)`. A chain must also be cut off after `num` descriptors, as
   a guest can link it into a circle.

2. **Commands.** `RESOURCE_CREATE_2D` (0x0101), `ATTACH_BACKING` (0x0106), `SET_SCANOUT` (0x0103),
   `TRANSFER_TO_HOST_2D` (0x0105), `RESOURCE_FLUSH` (0x0104), plus `GET_DISPLAY_INFO`, `GET_EDID`,
   and unref/detach. This parser reads guest bytes, so it belongs in a new `--require-noabort` CleverLang module.

3. **Pixels.** Backing pages are scattered, so `TRANSFER_TO_HOST_2D` gathers them into the shared
   pages that `/dev/fb0` already uses. `RESOURCE_FLUSH` then increments the frame counter, and
   `cb_screen_draw` shows the frame. Two such buffers, swapped on flush, remove tearing.

### Route B: Vulkan over vsock

This is the route that uses the WGSL compiler.

```
app → Vulkan loader → libvulkan_kw.so
  → AF_VSOCK 2:1018 → wasm_driver_vsock_send                        kernel memory → helper
  → frames: u32 total, u32 json length, JSON, binary                vk/PROTOCOL.md
  → SPIR-V ─ kwvk-naga.wasm in the cleverWASM JIT ─→ WGSL           in a sandbox of its own
  → cw_wgsl_compile ─→ MSL                                          src/webgpu_wgsl_msl.clvr
  → cw_gpu_* ─→ Metal                                               src/webgpu_state.clvr, metal_shim.m
  → present: texture → CAMetalLayer, or pixels back to the guest
```

| Vulkan message | WebGPU core |
| --- | --- |
| `vkCreateBuffer`, `writeBuffer`, `readBuffer` | `create_buffer`, `write_buffer`, `read_buffer` |
| `vkCreateShaderModule` + pipeline stage | Naga, then `create_shader` (one per stage and specialization) |
| `vkCreateComputePipelines`, `vkCreateGraphicsPipelines` | `create_compute_pipeline`, `create_render_pipeline` |
| `vkUpdateDescriptorSets` | `create_bind_group`; Vulkan binding `b` is WGSL binding `2b` |
| `vkCmdPushConstants` | a uniform buffer in the group after the last descriptor set |
| `vkQueueSubmit` with `cmds` | one encoder: `begin_*`, `set_*`, `draw` / `dispatch`, `end_pass`, `submit` |
| reply to `r` | when the Metal command buffer completes |
| `present` | `surface_acquire`, copy, `present` |

Each vsock stream should get its own `CbGpu`, with its own handles and memory budget, so that one guest program cannot name another's resources.

What has to be added, in this order:

1. The vsock device in the helper (send, receive queue, credit, IRQ 6).
2. The message decoder, as a CleverLang module, and the Naga guest in the JIT.
3. **Compute first.** Buffers and compute pipelines map one to one. The missing pieces are the WGSL
   built-ins listed above, the features Naga's output declares with `enable`, and indirect dispatch.
4. **Then graphics**, which needs what the core does not have: sampled textures and samplers (WGSL
   types, binding kinds and table entries), depth and stencil, blending, index buffers, indirect
   draws, and multiple colour targets. Real Vulkan programs need most of these.

Vulkan memory stays in the guest driver, which sends changed ranges as `writeBuffer`. The zero-copy
path (`map_guest_buffer`) could replace that for page-aligned allocations that are contiguous in kernel
memory, with a new protocol message. That is an optimisation for later.

virgl (OpenGL) is not planned: it needs a TGSI-to-shader translator and GL semantics that WebGPU
lacks, for which upstream chose WebGL2. Mesa's Zink on route B is blocked upstream for the same reason.

## Measurements

Apple M5 Max, macOS 27.3, 120 Hz display, 2026-12-16. Other jobs kept the machine at a load average of 8
to 15, so the times are on the high side.

| What | Result |
| --- | --- |
| WebGPU demo in the app, 1164×1440 pixels | 117.6 to 121.6 frames/s averaged over 10 s in six runs with the window visible throughout; usual reading 120 |
| `/dev/fb0` in the app | 120 frames/s |
| Demo offscreen at 1280×720, no display sync | 1,595 frames/s |
| Demo guest | 3/3 functions native, JIT 0.3 to 0.7 ms |
| Linux boot to prompt, kernel already compiled | 35 ms from `test_linux.py`; 36 to 63 ms in the app |
| Kernel compilation, once per launch | 1.8 to 2.7 s, 15,849/15,849 functions native, 15.4 MiB of code |
| Snapshot | first 1.3 ms; then median 0.22 ms, maximum 0.77 ms (40 rounds) |
| Restore | median 0.20 ms, maximum 0.43 ms (40 rounds); 0.47 to 0.81 ms in the app |
| Linux helper, resident | 54 to 62 MiB once booted |
| Proofs | 22/22, 0 vacuous, 33 s |
| WebGPU tests on the GPU | 6,537/6,537 |
| Linux tests | 17/17 |

The frame rates come from the display's own presentation times (`addPresentedHandler`), not from counting draw calls.
macOS presents no frames for a window that is covered; the HUD then shows 0.
