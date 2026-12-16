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
#define MS_SIZES_INDEX 30u   /* [[buffer(30)]]: byte sizes of the bound ranges, for arrayLength */
#define MS_VERTEX_BASE 16u   /* vertex buffers follow the 16 resource slots */

typedef struct MsShim MsShim;

typedef struct {
    uint32_t stride, per_instance, nattr;
    struct { uint32_t location, format, offset; } attr[16];  /* format: scalar kind * 8 + components */
} MsVertexBuffer;

/* Resolved bindings of one shader stage: slot + 1 (0: unused), offset, size, for 16 Metal slots. */
typedef const uint64_t *MsBindings;

MsShim *ms_create(void);                       /* NULL without a Metal device */
void ms_free(MsShim *s);                       /* waits for the GPU, then drops every object */
const char *ms_device_name(const MsShim *s);

int ms_buffer(MsShim *s, uint32_t slot, uint64_t size);
/* Zero-copy: the MTLBuffer's storage is the caller's page-aligned memory. */
int ms_buffer_nocopy(MsShim *s, uint32_t slot, void *pages, uint64_t size);
int ms_buffer_is_nocopy(const MsShim *s, uint32_t slot, const void *pages);
int ms_write_buffer(MsShim *s, uint32_t slot, uint64_t off, const void *src, uint64_t len);
int ms_read_buffer(MsShim *s, uint32_t slot, uint64_t off, void *dst, uint64_t len); /* waits */
int ms_texture(MsShim *s, uint32_t slot, uint32_t w, uint32_t h, uint32_t format);
int ms_library(MsShim *s, uint32_t slot, const uint8_t *msl, size_t len, char *err, size_t errlen);
int ms_compute_pipeline(MsShim *s, uint32_t slot, uint32_t lib, const char *fn, const uint32_t wg[3]);
int ms_render_pipeline(MsShim *s, uint32_t slot, uint32_t vlib, const char *vfn, uint32_t flib, const char *ffn,
                       const MsVertexBuffer *vb, uint32_t nvb, uint32_t format);
void ms_drop(MsShim *s, uint32_t slot);

int ms_encoder(MsShim *s, uint32_t slot);
int ms_begin_compute(MsShim *s, uint32_t enc);
int ms_begin_render(MsShim *s, uint32_t enc, uint32_t tex, int load, const double rgba[4]);
int ms_end_pass(MsShim *s, uint32_t enc);
int ms_dispatch(MsShim *s, uint32_t enc, uint32_t pipe, MsBindings b, const uint32_t n[3]);
int ms_draw(MsShim *s, uint32_t enc, uint32_t pipe, MsBindings v, MsBindings f, const uint64_t *vb,
            uint32_t vcount, uint32_t icount, uint32_t vfirst, uint32_t ifirst);
int ms_copy_texture(MsShim *s, uint32_t enc, uint32_t tex, uint32_t buf, uint64_t off, uint32_t pitch);
int ms_submit(MsShim *s, uint32_t enc);
int ms_wait(MsShim *s);                        /* nonzero: some command buffer failed on the GPU */

/* Display. Without a layer the surface is an offscreen texture of the given size. */
void ms_set_layer(MsShim *s, void *cametal_layer);
void ms_surface_size(MsShim *s, uint32_t w, uint32_t h);
int ms_surface_acquire(MsShim *s, uint32_t slot);       /* next drawable; nonzero: none right now */
int ms_surface_present(MsShim *s, uint32_t slot);
void ms_surface_get(const MsShim *s, uint32_t *w, uint32_t *h);

typedef struct {
    uint64_t presented;      /* frames that reached the display (offscreen: finished on the GPU) */
    double fps;              /* from the display's own presentation times over the last second */
    double gpu_ms;           /* GPU time of the latest submitted encoder */
    uint64_t gpu_errors;
} MsStats;
void ms_stats(const MsShim *s, MsStats *out);

#ifdef __cplusplus
}
#endif
#endif
