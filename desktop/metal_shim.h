/* Metal side of the CleverBox WebGPU engine.
 *
 * This file makes no policy decisions. Every call is issued by desktop/cleverbox_bridge.c after
 * src/webgpu_state.clvr has validated it; resources are named by slot index (0..511) of the
 * verified table. Functions return 0 on success unless stated otherwise. One shim belongs to one
 * thread; completion handlers only touch atomics.
 */
#ifndef CLEVERBOX_METAL_SHIM_H
#define CLEVERBOX_METAL_SHIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MS_SLOTS 512u
#define MS_VERTEX_BASE 16u   /* vertex buffers follow the 16 resource buffers */
#define MS_LAST_INDEX 29u    /* [[buffer(29)]]: last element of each vertex buffer, for the vertex fetch */
#define MS_SIZES_INDEX 30u   /* [[buffer(30)]]: byte sizes of the bound ranges, for arrayLength */
#define MS_DRAW_WORDS 320u   /* output of cw_gpu_draw and cw_gpu_dispatch: GO_* in webgpu_state.clvr */

typedef struct MsShim MsShim;

/* A draw or dispatch as resolved by the verified table. */
typedef const uint64_t *MsDraw;

MsShim *ms_create(void);                       /* NULL without a Metal device */
void ms_free(MsShim *s);                       /* waits for the GPU, then drops every object */
const char *ms_device_name(const MsShim *s);

int ms_buffer(MsShim *s, uint32_t slot, uint64_t size);
/* Zero-copy: the MTLBuffer's storage is the caller's page-aligned memory. */
int ms_buffer_nocopy(MsShim *s, uint32_t slot, void *pages, uint64_t size);
int ms_buffer_is_nocopy(const MsShim *s, uint32_t slot, const void *pages);
int ms_write_buffer(MsShim *s, uint32_t slot, uint64_t off, const void *src, uint64_t len);
int ms_read_buffer(MsShim *s, uint32_t slot, uint64_t off, void *dst, uint64_t len); /* waits */
/* `format` and `usage` as in cw_gpu_texture. New textures read as zero. */
int ms_texture(MsShim *s, uint32_t slot, uint32_t w, uint32_t h, uint32_t format, uint32_t usage);
/* Ordered with submitted work like ms_write_buffer; straight into the texture when the GPU is idle. */
int ms_write_texture(MsShim *s, uint32_t slot, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *src, uint32_t pitch, uint32_t bpp);
int ms_sampler(MsShim *s, uint32_t slot, uint32_t desc);      /* word of cw_gpu_sampler */
int ms_library(MsShim *s, uint32_t slot, const uint8_t *msl, size_t len, char *err, size_t errlen);
int ms_compute_pipeline(MsShim *s, uint32_t slot, uint32_t lib, const char *fn, const uint32_t wg[3]);
int ms_render_pipeline(MsShim *s, uint32_t slot, uint32_t vlib, const char *vfn, uint32_t flib, const char *ffn,
                       const uint32_t constants[24], const uint32_t desc[48]);
void ms_drop(MsShim *s, uint32_t slot);

int ms_encoder(MsShim *s, uint32_t slot);
int ms_begin_compute(MsShim *s, uint32_t enc);
int ms_begin_render(MsShim *s, uint32_t enc, const uint32_t desc[72]);   /* words of cw_gpu_begin_render */
int ms_end_pass(MsShim *s, uint32_t enc);
int ms_dispatch(MsShim *s, uint32_t enc, MsDraw d, const uint32_t n[3]);
int ms_dispatch_indirect(MsShim *s, uint32_t enc, MsDraw d, uint64_t off);
int ms_draw(MsShim *s, uint32_t enc, MsDraw d, uint32_t vcount, uint32_t icount, uint32_t vfirst, uint32_t ifirst);
int ms_draw_indexed(MsShim *s, uint32_t enc, MsDraw d, uint32_t count, uint32_t icount, int32_t base, uint32_t ifirst);
int ms_draw_indirect(MsShim *s, uint32_t enc, MsDraw d, uint64_t off);
int ms_copy_texture(MsShim *s, uint32_t enc, uint32_t tex, uint32_t buf, uint64_t off, uint32_t pitch);
int ms_copy_to_texture(MsShim *s, uint32_t enc, uint32_t buf, uint64_t off, uint32_t pitch, uint32_t tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int ms_copy_texture_texture(MsShim *s, uint32_t enc, uint32_t a, uint32_t ax, uint32_t ay, uint32_t b, uint32_t bx, uint32_t by, uint32_t w, uint32_t h);
int ms_submit(MsShim *s, uint32_t enc);
int ms_wait(MsShim *s);                        /* nonzero: some command buffer failed on the GPU */

/* Display. Without a layer the surface is an offscreen texture of the given size. */
void ms_set_layer(MsShim *s, void *cametal_layer);
void ms_surface_size(MsShim *s, uint32_t w, uint32_t h);
int ms_surface_acquire(MsShim *s, uint32_t slot);       /* next drawable; nonzero: none right now */
int ms_surface_present(MsShim *s, uint32_t slot);
void ms_surface_get(const MsShim *s, uint32_t *w, uint32_t *h);
int ms_offscreen_read(MsShim *s, void *bgra);  /* without a layer: the last presented frame, rows of 4 * width bytes */

/* A plain window with a CAMetalLayer as the surface, for tools without an app around them. Main
 * thread only. AppKit is loaded at run time; nonzero: no window could be made. */
int ms_window_open(MsShim *s, uint32_t w, uint32_t h, const char *title);
void ms_window_pump(MsShim *s);                /* handle pending events, never waits */
double ms_window_refresh(MsShim *s);           /* maximum frames per second of its display, 0: no window */

typedef struct {
    uint64_t presented;      /* frames that reached the display (offscreen: finished on the GPU) */
    double fps;              /* from the display's own presentation times over the last second */
    double gpu_ms;           /* GPU time of the latest submitted encoder */
    uint64_t gpu_errors;
    uint64_t direct_uploads, staged_uploads;   /* writes straight into shared memory, and through a blit */
    double steady_fps;                         /* mean rate on the glass since frame 100, by the display's own times */
} MsStats;
void ms_stats(const MsShim *s, MsStats *out);

#ifdef __cplusplus
}
#endif
#endif
