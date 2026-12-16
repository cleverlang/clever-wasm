/* wasmdroid's 3D renderer on macOS: virglrenderer, compiled to wasm by the unkernel project
 * (virgl.wasm), runs in the cleverWASM ARM64 JIT. Its WebGL2 imports go to ANGLE, which draws
 * with Metal. One renderer belongs to the thread that created it. */
#ifndef WASMDROID_VIRGL_H
#define WASMDROID_VIRGL_H
#include <stddef.h>
#include <stdint.h>

typedef struct WdVirgl WdVirgl;

typedef struct {
    const char *virgl_wasm; /* virgl.wasm */
    const char *angle_dir;  /* where libEGL.dylib and libGLESv2.dylib are; NULL: look for them */
    void (*log)(const char *line);
} WdConfig;

typedef struct {
    double load_ms, jit_ms, gl_ms, restore_ms, save_ms;
    uint64_t frames, commands, gl_calls;
    uint32_t native, total;
    char renderer[128];
} WdStats;

/* NULL, with the reason in `why`. */
WdVirgl *wd_create(const WdConfig *cfg, char *why, size_t why_size);
void wd_destroy(WdVirgl *v);
const WdStats *wd_stats(const WdVirgl *v);

/* Room for a transfer's packed data, until the next call. NULL: too large. */
uint8_t *wd_buffer(WdVirgl *v, uint32_t n);
/* Run a virtio-gpu 3D command whose data is in wd_buffer(). 0, or the virtio-gpu error. */
uint32_t wd_command(WdVirgl *v, const uint8_t *cmd, uint32_t len, uint32_t data_len);
/* A capset's bytes: how many, or 0. */
uint32_t wd_capset(WdVirgl *v, uint32_t id, uint8_t *out, uint32_t cap);
/* A format's block: width | height << 8 | bytes << 16, or 0. */
uint32_t wd_format(WdVirgl *v, uint32_t format);
/* Fence the work so far, and the newest fence the GPU has passed. */
uint32_t wd_fence(WdVirgl *v);
uint32_t wd_fences_done(WdVirgl *v);

/* Start to draw a picture: wd_picture() has it once its fence (the result, 0: error) passed. */
uint32_t wd_present(WdVirgl *v, uint32_t resource, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
/* Copy that picture as rows of XRGB8888. */
int wd_picture(WdVirgl *v, uint32_t *out, uint32_t w, uint32_t h);

/* Everything the renderer holds. The contexts and resources are made again by the caller. */
int wd_save(WdVirgl *v, uint8_t **blob, uint64_t *len); /* 0, 1: ask again soon, -1 */
int wd_restore(WdVirgl *v, const uint8_t *blob, uint64_t len);
/* The renderer trapped or lost its context: nothing works any more. */
int wd_dead(const WdVirgl *v);
#endif
