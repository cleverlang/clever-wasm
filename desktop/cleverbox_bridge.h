/* CleverBox host side: runs a Wasm module in the cleverWASM ARM64 JIT and serves its WebGPU imports.
 *
 *   guest wasm --(import "wgpu")--> cleverbox_bridge.c --> src/webgpu_state.clvr    is it legal?
 *                                         |            --> src/webgpu_wgsl_msl.clvr WGSL -> MSL
 *                                         +------------->  desktop/metal_shim.m      do it
 *
 * Guest ABI (import module "wgpu"; i = i32, I = i64, f = f32). Handles are 0 on failure; calls that
 * return a status return 0 on success. `last_error` returns and clears the first error since the
 * last call (GE_* in webgpu_state.clvr, 100 + WGE_* for WGSL errors, 200: Metal refused).
 *
 *   device() i
 *   create_buffer(dev i, size I, usage i) i
 *   map_guest_buffer(dev i, ptr i, len i, usage i) i          zero-copy, 16 KiB pages
 *   write_buffer(buf i, off I, ptr i, len i) i
 *   read_buffer(buf i, off I, ptr i, len i) i                 waits for the GPU
 *   create_texture(dev i, w i, h i, format i) i               1 rgba8unorm, 2 bgra8unorm
 *   create_shader(dev i, wgsl i, len i) i
 *   create_compute_pipeline(shader i, name i, len i) i
 *   create_render_pipeline(vs i, name i, len i, fs i, name i, len i, layout i, words i, format i) i
 *   create_bind_group(dev i, entries i, count i) i            entry: binding, buffer, offset, size (u32)
 *   create_encoder(dev i) i
 *   begin_compute(enc i) i     begin_render(enc i, tex i, load i, r f, g f, b f, a f) i     end_pass(enc i) i
 *   set_pipeline(enc i, pipe i) i     set_bind_group(enc i, index i, group i) i
 *   set_vertex_buffer(enc i, index i, buf i, off I) i
 *   dispatch(enc i, x i, y i, z i) i     draw(enc i, vertices i, instances i, first i, first i) i
 *   copy_texture_to_buffer(enc i, tex i, buf i, off I, bytes_per_row i) i
 *   submit(enc i) i     wait() i
 *   surface_acquire(dev i) i     surface_size() i (width << 16 | height)     present(tex i) i
 *   destroy(handle i) i     last_error() i     shader_error_pos() i (line << 16 | column)
 *
 *   texture_create(dev i, w i, h i, format i, usage i) i      formats and usages: guest/wgpu.h
 *   texture_write(tex i, x i, y i, w i, h i, ptr i, len i, bytes_per_row i) i
 *   sampler_create(dev i, desc i) i
 *   render_pipeline_create(vs i, name i, len i, fs i, name i, len i, layout i, words i, desc i) i     desc: 48 words
 *   begin_render_pass(enc i, desc i) i                        desc: 72 words, up to 8 colour targets + depth/stencil
 *   set_viewport(enc i, x f, y f, w f, h f, z0 f, z1 f) i     set_scissor_rect(enc i, x i, y i, w i, h i) i
 *   set_blend_constant(enc i, r f, g f, b f, a f) i           set_stencil_reference(enc i, v i) i
 *   set_index_buffer(enc i, buf i, format i, off I, size I) i
 *   draw_indexed(enc i, indexes i, instances i, first i, base_vertex i, first_instance i) i
 *   draw_indirect(enc i, buf i, off I) i     dispatch_indirect(enc i, buf i, off I) i
 *   copy_buffer_to_texture(enc i, buf i, off I, bytes_per_row i, tex i, x i, y i, w i, h i) i
 *   copy_texture_to_texture(enc i, from i, x i, y i, to i, x i, y i, w i, h i) i
 * and import module "cleverbox": log(ptr i, len i).
 */
#ifndef CLEVERBOX_BRIDGE_H
#define CLEVERBOX_BRIDGE_H

#include <stddef.h>
#include <stdint.h>
#include "metal_shim.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CbGpu CbGpu;
typedef struct CbModule CbModule;

/* One sandbox's GPU: a verified resource table and the Metal objects behind it. `max_bytes` caps
 * the buffer and texture memory the guest can hold. */
CbGpu *cb_gpu_create(uint64_t max_bytes);
void cb_gpu_free(CbGpu *g);
MsShim *cb_gpu_shim(CbGpu *g);
uint32_t cb_gpu_live(const CbGpu *g);          /* resources in the table, device included */
uint64_t cb_gpu_bytes(const CbGpu *g);

/* Import `name` of module "wgpu" with Wasm signature `sig` ("iI:i"); -1 if unknown or mistyped. */
int cb_gpu_import(const char *name, size_t len, const char *sig);
/* Signature of an operation by number, the order of WGPU_OPS in wgpu_linux_bridge.h; NULL: none. */
const char *cb_gpu_op_signature(int op);
uint64_t cb_gpu_call(CbGpu *g, int import, uint8_t *mem, uint64_t mem_len, const uint64_t *args);

/* Load and compile `wasm` (copied); unknown imports are refused. NULL and a message on failure.
 * The module uses `g`, which must outlive it. */
CbModule *cb_module_open(const uint8_t *wasm, size_t len, CbGpu *g, char *err, size_t errlen);
void cb_module_free(CbModule *m);
/* Call an export with canonical (zero-extended) arguments. Returns 0, or the Wasm trap code. */
uint32_t cb_module_call(CbModule *m, const char *name, const uint64_t *args, uint32_t nargs, uint64_t *result);
uint8_t *cb_module_memory(CbModule *m, uint64_t *len);

typedef struct { double load_ms, jit_ms; uint32_t functions, native; uint64_t memory_bytes; } CbModuleInfo;
void cb_module_info(const CbModule *m, CbModuleInfo *out);

/* Linux /dev/fb0 on a CAMetalLayer. `pixels` is page-aligned XRGB8888 memory shared with the kernel
 * sandbox; it becomes a zero-copy storage buffer, drawn by a WGSL shader through the same checks. */
typedef struct CbScreen CbScreen;
CbScreen *cb_screen_create(CbGpu *g, void *pixels, uint64_t bytes);
int cb_screen_draw(CbScreen *s, uint32_t w, uint32_t h, uint32_t stride);   /* 0: one frame presented */
/* The same for a picture that begins at byte `at` of the region. */
int cb_screen_draw_at(CbScreen *s, uint64_t at, uint32_t w, uint32_t h, uint32_t stride);
void cb_screen_free(CbScreen *s);

#ifdef __cplusplus
}
#endif
#endif
