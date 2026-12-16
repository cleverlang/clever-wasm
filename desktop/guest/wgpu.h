/* Guest-side declarations of the CleverBox WebGPU imports (ABI: desktop/cleverbox_bridge.h).
 * Outside Wasm the same functions come from clever_wgpu_client.c, which sends them to the host. */
#ifndef GUEST_WGPU_H
#define GUEST_WGPU_H
#include <stddef.h>
#include <stdint.h>

#ifdef __wasm__
#define IMPORT(name) __attribute__((import_module("wgpu"), import_name(#name))) extern
#define EXPORT(name) __attribute__((export_name(#name)))
#else
#define IMPORT(name) extern
#define EXPORT(name)
#endif

IMPORT(device) uint32_t wgpu_device(void);
IMPORT(create_buffer) uint32_t wgpu_create_buffer(uint32_t dev, uint64_t size, uint32_t usage);
IMPORT(map_guest_buffer) uint32_t wgpu_map_guest_buffer(uint32_t dev, const void *ptr, uint32_t len, uint32_t usage);
IMPORT(write_buffer) uint32_t wgpu_write_buffer(uint32_t buf, uint64_t off, const void *src, uint32_t len);
IMPORT(read_buffer) uint32_t wgpu_read_buffer(uint32_t buf, uint64_t off, void *dst, uint32_t len);
IMPORT(create_texture) uint32_t wgpu_create_texture(uint32_t dev, uint32_t w, uint32_t h, uint32_t format);
IMPORT(create_shader) uint32_t wgpu_create_shader(uint32_t dev, const char *wgsl, uint32_t len);
IMPORT(create_compute_pipeline) uint32_t wgpu_create_compute_pipeline(uint32_t shader, const char *name, uint32_t len);
IMPORT(create_render_pipeline) uint32_t wgpu_create_render_pipeline(uint32_t vs, const char *vname, uint32_t vlen, uint32_t fs, const char *fname,
                                                                    uint32_t flen, const uint32_t *layout, uint32_t words, uint32_t format);
IMPORT(create_bind_group) uint32_t wgpu_create_bind_group(uint32_t dev, const uint32_t *entries, uint32_t count);
IMPORT(create_encoder) uint32_t wgpu_create_encoder(uint32_t dev);
IMPORT(begin_compute) uint32_t wgpu_begin_compute(uint32_t enc);
IMPORT(begin_render) uint32_t wgpu_begin_render(uint32_t enc, uint32_t tex, uint32_t load, float r, float g, float b, float a);
IMPORT(end_pass) uint32_t wgpu_end_pass(uint32_t enc);
IMPORT(set_pipeline) uint32_t wgpu_set_pipeline(uint32_t enc, uint32_t pipe);
IMPORT(set_bind_group) uint32_t wgpu_set_bind_group(uint32_t enc, uint32_t index, uint32_t group);
IMPORT(set_vertex_buffer) uint32_t wgpu_set_vertex_buffer(uint32_t enc, uint32_t index, uint32_t buf, uint64_t off);
IMPORT(dispatch) uint32_t wgpu_dispatch(uint32_t enc, uint32_t x, uint32_t y, uint32_t z);
IMPORT(draw) uint32_t wgpu_draw(uint32_t enc, uint32_t vertices, uint32_t instances, uint32_t first_vertex, uint32_t first_instance);
IMPORT(copy_texture_to_buffer) uint32_t wgpu_copy_texture_to_buffer(uint32_t enc, uint32_t tex, uint32_t buf, uint64_t off, uint32_t pitch);
IMPORT(submit) uint32_t wgpu_submit(uint32_t enc);
IMPORT(wait) uint32_t wgpu_wait(void);
IMPORT(surface_acquire) uint32_t wgpu_surface_acquire(uint32_t dev);
IMPORT(surface_size) uint32_t wgpu_surface_size(void);
IMPORT(present) uint32_t wgpu_present(uint32_t tex);
IMPORT(destroy) uint32_t wgpu_destroy(uint32_t handle);
IMPORT(last_error) uint32_t wgpu_last_error(void);
IMPORT(shader_error_pos) uint32_t wgpu_shader_error_pos(void);
IMPORT(texture_create) uint32_t wgpu_texture_create(uint32_t dev, uint32_t w, uint32_t h, uint32_t format, uint32_t usage);
IMPORT(texture_write) uint32_t wgpu_texture_write(uint32_t tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *src, uint32_t len, uint32_t pitch);
IMPORT(sampler_create) uint32_t wgpu_sampler_create(uint32_t dev, uint32_t desc);
IMPORT(set_viewport) uint32_t wgpu_set_viewport(uint32_t enc, float x, float y, float w, float h, float z0, float z1);
IMPORT(set_scissor_rect) uint32_t wgpu_set_scissor_rect(uint32_t enc, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
IMPORT(set_blend_constant) uint32_t wgpu_set_blend_constant(uint32_t enc, float r, float g, float b, float a);
IMPORT(set_stencil_reference) uint32_t wgpu_set_stencil_reference(uint32_t enc, uint32_t v);
IMPORT(set_index_buffer) uint32_t wgpu_set_index_buffer(uint32_t enc, uint32_t buf, uint32_t format, uint64_t off, uint64_t size);
IMPORT(draw_indexed) uint32_t wgpu_draw_indexed(uint32_t enc, uint32_t indexes, uint32_t instances, uint32_t first, int32_t base_vertex, uint32_t first_instance);
IMPORT(draw_indirect) uint32_t wgpu_draw_indirect(uint32_t enc, uint32_t buf, uint64_t off);
IMPORT(dispatch_indirect) uint32_t wgpu_dispatch_indirect(uint32_t enc, uint32_t buf, uint64_t off);
IMPORT(copy_buffer_to_texture) uint32_t wgpu_copy_buffer_to_texture(uint32_t enc, uint32_t buf, uint64_t off, uint32_t pitch, uint32_t tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
IMPORT(copy_texture_to_texture) uint32_t wgpu_copy_texture_to_texture(uint32_t enc, uint32_t from, uint32_t fx, uint32_t fy, uint32_t to, uint32_t tx, uint32_t ty, uint32_t w, uint32_t h);

/* Render pipeline descriptor: 48 words. Fields left 0 are the WebGPU defaults, except that a depth
 * format needs a compare function and a target needs a write mask. */
typedef struct {
    uint32_t targets, depth_format, depth_write, depth_compare, topology, cull, front_face;
    int32_t depth_bias;
    float depth_bias_slope, depth_bias_clamp;
    uint32_t stencil_read, stencil_write, stencil_front, stencil_back, zero[2];
    struct { uint32_t format, write_mask, blend, zero; } target[8];
} WgpuPipelineDesc;

/* Render pass descriptor: 72 words. `load`: 0 clear, 1 keep. */
typedef struct {
    uint32_t colors, depth, depth_load;
    float depth_clear;
    uint32_t stencil_load, stencil_clear, depth_read_only, zero;
    struct { uint32_t texture, load; float clear[4]; uint32_t zero[2]; } color[8];
} WgpuPassDesc;
_Static_assert(sizeof(WgpuPipelineDesc) == 48 * 4 && sizeof(WgpuPassDesc) == 72 * 4, "descriptor sizes");

IMPORT(render_pipeline_create) uint32_t wgpu_render_pipeline_create(uint32_t vs, const char *vname, uint32_t vlen, uint32_t fs, const char *fname,
                                                                    uint32_t flen, const uint32_t *layout, uint32_t words, const WgpuPipelineDesc *desc);
IMPORT(begin_render_pass) uint32_t wgpu_begin_render_pass(uint32_t enc, const WgpuPassDesc *desc);

#ifdef __wasm__
__attribute__((import_module("cleverbox"), import_name("log"))) extern void host_log(const char *s, uint32_t len);
#else
#include "clever_wgpu_client.h"
#endif

/* Buffer usage */
enum { COPY_SRC = 4, COPY_DST = 8, INDEX = 16, VERTEX = 32, UNIFORM = 64, STORAGE = 128, INDIRECT = 256 };
/* Texture usage */
enum { TEX_COPY_SRC = 1, TEX_COPY_DST = 2, TEX_BINDING = 4, TEX_STORAGE = 8, TEX_RENDER = 16 };
/* Texture formats */
enum { RGBA8 = 1, BGRA8 = 2, DEPTH24PLUS = 3, DEPTH32F = 4, RGBA16F = 5, R8 = 6, R32F = 7, R32U = 8, RGBA8_SRGB = 9, BGRA8_SRGB = 10, RG8 = 11, RGB10A2 = 12,
       DEPTH24PLUS_STENCIL8 = 13 };
/* Vertex formats: scalar kind * 8 + components */
enum { SINT1 = 17, UINT1 = 25, UINT2 = 26, UINT3 = 27, UINT4 = 28, FLOAT1 = 33, FLOAT2 = 34, FLOAT3 = 35, FLOAT4 = 36, UNORM8X4 = 44, HALF2 = 50, HALF4 = 52 };
enum { INDEX_U16 = 1, INDEX_U32 = 2 };
/* Depth and stencil comparison */
enum { CMP_NEVER = 1, CMP_LESS, CMP_EQUAL, CMP_LESS_EQUAL, CMP_GREATER, CMP_NOT_EQUAL, CMP_GREATER_EQUAL, CMP_ALWAYS };
enum { TRIANGLES = 0, TRIANGLE_STRIP, LINES, LINE_STRIP, POINTS };
enum { CULL_NONE = 0, CULL_FRONT, CULL_BACK };
enum { ST_KEEP = 0, ST_ZERO, ST_REPLACE, ST_INVERT, ST_INC_CLAMP, ST_DEC_CLAMP, ST_INC_WRAP, ST_DEC_WRAP };
#define STENCIL(cmp, fail, depth_fail, pass) ((cmp) | (fail) << 4 | (depth_fail) << 8 | (pass) << 12)
/* Sampler word */
enum { SAMP_NEAREST = 0, SAMP_LINEAR = 3, SAMP_REPEAT = 1 << 2 | 1 << 4, SAMP_MIRROR = 2 << 2 | 2 << 4 };
#define SAMP_COMPARE(cmp) ((uint32_t)(cmp) << 8)
/* Blend word */
enum { BF_ZERO = 0, BF_ONE, BF_SRC, BF_ONE_MINUS_SRC, BF_SRC_ALPHA, BF_ONE_MINUS_SRC_ALPHA, BF_DST, BF_ONE_MINUS_DST, BF_DST_ALPHA, BF_ONE_MINUS_DST_ALPHA,
       BF_SRC_ALPHA_SATURATED, BF_CONSTANT, BF_ONE_MINUS_CONSTANT };
enum { BO_ADD = 0, BO_SUBTRACT, BO_REVERSE_SUBTRACT, BO_MIN, BO_MAX };
#define BLEND(src, dst, op, srca, dsta, opa) \
    (0x80000000u | (uint32_t)(src) | (uint32_t)(dst) << 5 | (uint32_t)(op) << 10 | (uint32_t)(srca) << 13 | (uint32_t)(dsta) << 18 | (uint32_t)(opa) << 23)
#define BLEND_PREMULTIPLIED BLEND(BF_ONE, BF_ONE_MINUS_SRC_ALPHA, BO_ADD, BF_ONE, BF_ONE_MINUS_SRC_ALPHA, BO_ADD)        /* Porter-Duff over */
#define BLEND_STRAIGHT BLEND(BF_SRC_ALPHA, BF_ONE_MINUS_SRC_ALPHA, BO_ADD, BF_ONE, BF_ONE_MINUS_SRC_ALPHA, BO_ADD)
#define BLEND_ADDITIVE BLEND(BF_ONE, BF_ONE, BO_ADD, BF_ONE, BF_ONE, BO_ADD)
#define NAME(s) (s), (uint32_t)(sizeof(s) - 1)
#define LOG(s) host_log(NAME(s))
#endif
