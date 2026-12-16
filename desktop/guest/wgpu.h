/* Guest-side declarations of the CleverBox WebGPU imports (ABI: desktop/cleverbox_bridge.h). */
#ifndef GUEST_WGPU_H
#define GUEST_WGPU_H
#include <stddef.h>
#include <stdint.h>

#define IMPORT(name) __attribute__((import_module("wgpu"), import_name(#name))) extern
#define EXPORT(name) __attribute__((export_name(#name)))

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
__attribute__((import_module("cleverbox"), import_name("log"))) extern void host_log(const char *s, uint32_t len);

enum { COPY_SRC = 4, COPY_DST = 8, VERTEX = 32, UNIFORM = 64, STORAGE = 128 };
enum { RGBA8 = 1, BGRA8 = 2 };
enum { FLOAT2 = 34, FLOAT3 = 35, FLOAT4 = 36, UINT1 = 25 };
#define NAME(s) (s), (uint32_t)(sizeof(s) - 1)
#define LOG(s) host_log(NAME(s))
#endif
