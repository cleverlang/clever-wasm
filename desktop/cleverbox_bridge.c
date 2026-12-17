#include "cleverbox_bridge.h"
#include "arm64_jit.h"
#include "cw_gpu.h"
#include "cw_interp.h"
#include "cw_wgsl.h"
#include "wgpu_linux_bridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { K_DEVICE = 1, K_BUFFER, K_TEXTURE, K_SHADER, K_GROUP, K_COMPUTE, K_RENDER, K_ENCODER, K_SAMPLER };
enum { E_LIMIT = 7, E_WGSL = 100, E_METAL = 200 };
enum { USAGE_COPY_SRC = 4, USAGE_COPY_DST = 8 };
enum { TEX_SURFACE = 1 | 4 | 16 };      /* COPY_SRC, TEXTURE_BINDING, RENDER_ATTACHMENT */
#define WGSL_MAX (256u * 1024u)
#define MSL_MAX (1024u * 1024u)
#define REFL_WORDS 1024u
#define LAYOUT_WORDS 512u
#define REFL_ENTRY 272u          /* 64 words per entry point, see webgpu_wgsl_msl.clvr */
#define MAX_ENTRIES 11u
#define PIPELINE_WORDS 48u
#define PASS_WORDS 72u
#define NAME_MAX_LEN 120u

struct CbGpu {
    uint64_t *state, words;
    MsShim *shim;
    uint32_t device, surface;
    uint32_t *refl[MS_SLOTS];      /* reflection of each shader slot */
    char (*names[MS_SLOTS])[128];  /* MSL entry point names, per reflection entry */
    uint32_t *arena;
    uint8_t *wgsl, *msl;
    uint32_t error_pos;
};
#define ST g->state, g->words

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

CbGpu *cb_gpu_create(uint64_t max_bytes) {
    CbGpu *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->words = cw_gpu_words();
    g->state = calloc(g->words, 8);
    g->arena = calloc(cw_wgsl_arena_words(), 4);
    g->wgsl = malloc(WGSL_MAX);
    g->msl = malloc(MSL_MAX);
    g->shim = ms_create();
    if (!g->state || !g->arena || !g->wgsl || !g->msl || !g->shim || !(g->device = cw_gpu_init(ST, max_bytes))) {
        cb_gpu_free(g);
        return NULL;
    }
    return g;
}

static void drop_shader(CbGpu *g, uint32_t slot) {
    free(g->refl[slot]);
    free(g->names[slot]);
    g->refl[slot] = NULL;
    g->names[slot] = NULL;
}

void cb_gpu_free(CbGpu *g) {
    if (!g) return;
    ms_free(g->shim);
    for (uint32_t i = 0; i < MS_SLOTS; i++) drop_shader(g, i);
    free(g->state); free(g->arena); free(g->wgsl); free(g->msl);
    free(g);
}

MsShim *cb_gpu_shim(CbGpu *g) { return g->shim; }
uint32_t cb_gpu_live(const CbGpu *g) { return cw_gpu_live(ST); }
uint64_t cb_gpu_bytes(const CbGpu *g) { return cw_gpu_bytes(ST); }

static uint32_t slot_of(uint32_t handle) { return handle & 0xFFFu; }

/* Undo a table entry whose Metal object could not be made. */
static uint32_t settle(CbGpu *g, uint32_t handle, int failed) {
    if (!handle || !failed) return handle;
    cw_gpu_destroy(ST, handle);
    cw_gpu_host_error(ST, E_METAL);
    return 0;
}

/* ---- Operations with more than one step ---- */

static uint32_t create_shader(CbGpu *g, uint32_t dev, const uint8_t *mem, uint64_t mem_len, uint32_t ptr, uint32_t len) {
    if (len > WGSL_MAX) { cw_gpu_host_error(ST, E_LIMIT); return 0; }
    if (!cw_gpu_guest_ok(ST, ptr, len, mem_len, 1)) return 0;
    memcpy(g->wgsl, mem + ptr, len);        /* the GPU may be writing guest memory: compile a copy */
    uint32_t h = cw_gpu_shader(ST, dev);
    if (!h) return 0;
    uint32_t s = slot_of(h), *r = malloc(REFL_WORDS * 4);
    char(*names)[128] = calloc(MAX_ENTRIES, 128);
    uint32_t rc = r && names ? cw_wgsl_compile(g->wgsl, len, g->msl, MSL_MAX, g->arena, cw_wgsl_arena_words(), r, REFL_WORDS) : 1;
    char err[2048] = "";
    if (rc) {
        g->error_pos = r ? r[5] << 16 | (r[6] & 0xFFFFu) : 0;
        cw_gpu_host_error(ST, E_WGSL + rc);
    } else {
        for (uint32_t i = 0; i < r[3] && i < MAX_ENTRIES; i++) {
            uint32_t off = r[REFL_ENTRY + i * 64 + 1], n = r[REFL_ENTRY + i * 64 + 2];
            if (off <= len && n <= len - off && n < NAME_MAX_LEN) snprintf(names[i], 128, "ep_%.*s", (int)n, g->wgsl + off);
        }
        if (ms_library(g->shim, s, g->msl, r[1], err, sizeof err)) {
            fprintf(stderr, "[cleverbox] Metal rejected translated WGSL: %s\n", err);
            cw_gpu_host_error(ST, E_METAL);
            rc = 1;
        }
    }
    if (rc) { free(r); free(names); cw_gpu_destroy(ST, h); return 0; }
    g->refl[s] = r;
    g->names[s] = names;
    return h;
}

/* Reflection index of the entry point named by guest memory; MAX_ENTRIES (never valid) if there is none. */
static uint32_t entry_index(CbGpu *g, uint32_t shader, const uint8_t *mem, uint64_t mem_len, uint32_t ptr, uint32_t len) {
    char name[128];
    if (len >= NAME_MAX_LEN || !cw_gpu_guest_ok(ST, ptr, len, mem_len, 1)) return MAX_ENTRIES;
    uint32_t s = cw_gpu_slot(ST, shader, K_SHADER);
    if (!s) return MAX_ENTRIES;
    snprintf(name, sizeof name, "ep_%.*s", (int)len, mem + ptr);
    for (uint32_t i = 0; i < g->refl[s - 1][3] && i < MAX_ENTRIES; i++)
        if (!strcmp(name, g->names[s - 1][i])) return i;
    return MAX_ENTRIES;
}

static uint32_t compute_pipeline(CbGpu *g, uint8_t *mem, uint64_t ml, const uint64_t *a) {
    uint32_t e = entry_index(g, (uint32_t)a[0], mem, ml, (uint32_t)a[1], (uint32_t)a[2]), s = cw_gpu_slot(ST, (uint32_t)a[0], K_SHADER);
    if (!s) return 0;
    uint32_t h = cw_gpu_compute_pipeline(ST, (uint32_t)a[0], g->refl[s - 1], REFL_WORDS, e);
    return settle(g, h, h && ms_compute_pipeline(g->shim, slot_of(h), s - 1, g->names[s - 1][e], g->refl[s - 1] + REFL_ENTRY + e * 64 + 3));
}

/* Copy `n` words of guest memory, where the GPU or another thread may be writing, for validation. */
static int guest_words(CbGpu *g, const uint8_t *mem, uint64_t ml, uint32_t ptr, uint32_t n, uint32_t *out) {
    if (!cw_gpu_guest_ok(ST, ptr, (uint64_t)n * 4, ml, 4)) return 0;
    memcpy(out, mem + ptr, (size_t)n * 4);
    return 1;
}

/* `desc`: PIPELINE_WORDS words, already copied. */
static uint32_t render_pipeline(CbGpu *g, uint8_t *mem, uint64_t ml, const uint64_t *a, const uint32_t *desc) {
    uint32_t layout[LAYOUT_WORDS] = {0}, words = (uint32_t)a[7], constants[24] = {0};
    if (words > LAYOUT_WORDS) { cw_gpu_host_error(ST, E_LIMIT); return 0; }
    if (!guest_words(g, mem, ml, (uint32_t)a[6], words, layout)) return 0;
    uint32_t ve = entry_index(g, (uint32_t)a[0], mem, ml, (uint32_t)a[1], (uint32_t)a[2]);
    uint32_t fe = entry_index(g, (uint32_t)a[3], mem, ml, (uint32_t)a[4], (uint32_t)a[5]);
    uint32_t vs = cw_gpu_slot(ST, (uint32_t)a[0], K_SHADER), fs = cw_gpu_slot(ST, (uint32_t)a[3], K_SHADER);
    if (!vs || !fs) return 0;
    uint32_t h = cw_gpu_render_pipeline(ST, (uint32_t)a[0], g->refl[vs - 1], REFL_WORDS, ve, (uint32_t)a[3], g->refl[fs - 1], REFL_WORDS, fe,
                                        layout, LAYOUT_WORDS, desc, PIPELINE_WORDS);
    if (!h) return 0;
    cw_gpu_vertex_constants(ST, h, constants, 24);
    return settle(g, h, ms_render_pipeline(g->shim, slot_of(h), vs - 1, g->names[vs - 1][ve], fs - 1, g->names[fs - 1][fe], constants, desc));
}

static uint32_t bind_group(CbGpu *g, const uint8_t *mem, uint64_t ml, const uint64_t *a) {
    uint32_t e[128] = {0}, n = (uint32_t)a[2];
    if (n > 32) { cw_gpu_host_error(ST, E_LIMIT); return 0; }
    if (!guest_words(g, mem, ml, (uint32_t)a[1], n * 4, e)) return 0;
    return cw_gpu_bind_group(ST, (uint32_t)a[0], e, 128, n);
}

static uint32_t begin_render(CbGpu *g, uint32_t enc, const uint32_t *desc) {
    uint32_t rc = cw_gpu_begin_render(ST, enc, desc, PASS_WORDS);
    return rc ? rc : (uint32_t)ms_begin_render(g->shim, slot_of(enc), desc);
}

static uint32_t surface_acquire(CbGpu *g, uint32_t dev) {
    uint32_t w, h;
    if (g->surface) return g->surface;
    ms_surface_get(g->shim, &w, &h);
    uint32_t t = cw_gpu_texture(ST, dev, w, h, 2, TEX_SURFACE);
    if (!t) return 0;
    if (ms_surface_acquire(g->shim, slot_of(t))) { cw_gpu_destroy(ST, t); return 0; }   /* no drawable: skip the frame */
    return g->surface = t;
}

static uint32_t destroy(CbGpu *g, uint32_t h) {
    uint32_t s = cw_gpu_destroy(ST, h);
    if (!s) return 2;
    if (h == g->surface) g->surface = 0;
    ms_drop(g->shim, s - 1);
    drop_shader(g, s - 1);
    return 0;
}

/* ---- Import table ---- */

enum {
#define X(n, s) OP_##n,
    WGPU_OPS(X)
#undef X
    OP_COUNT
};
static const struct { const char *name, *sig; } imports[OP_COUNT] = {
#define X(n, s) {#n, s},
    WGPU_OPS(X)
#undef X
};

const char *cb_gpu_op_signature(int op) { return op >= 0 && op < OP_COUNT ? imports[op].sig : NULL; }

/* Handles and guest pointers are i32 in Wasm. */
static int same_signature(const char *sig, const char *wasm) {
    for (; *sig && *wasm; sig++, wasm++)
        if ((*sig == 'h' || *sig == 'p' ? 'i' : *sig) != *wasm) return 0;
    return *sig == *wasm;
}

int cb_gpu_import(const char *name, size_t len, const char *sig) {
    for (int i = 0; i < OP_COUNT; i++)
        if (strlen(imports[i].name) == len && !memcmp(name, imports[i].name, len)) return same_signature(imports[i].sig, sig) ? i : -1;
    return -1;
}

static uint32_t f32_bits(uint64_t v) {
    uint32_t u = (uint32_t)v;
    return (u & 0x7FFFFFFFu) > 0x7F800000u ? 0 : u;          /* a NaN clears to 0 */
}

uint64_t cb_gpu_call(CbGpu *g, int op, uint8_t *mem, uint64_t ml, const uint64_t *a) {
#define U(i) ((uint32_t)a[i])
    uint32_t h, rc;
    uint64_t d[MS_DRAW_WORDS];
    switch (op) {
    case OP_device: return g->device;
    case OP_create_buffer:
        h = cw_gpu_buffer(ST, U(0), a[1], U(2));
        return settle(g, h, h && ms_buffer(g->shim, slot_of(h), a[1]));
    case OP_map_guest_buffer:
        /* Linear memory never moves and never shrinks (fixed reservation), so the pages stay valid
         * for the life of the module; cb_module_free waits for the GPU before unmapping them. */
        h = cw_gpu_buffer_guest(ST, U(0), U(1), U(2), U(3), ml, (uint64_t)getpagesize());
        return settle(g, h, h && ms_buffer_nocopy(g->shim, slot_of(h), mem + U(1), U(2)));
    case OP_write_buffer:
        if (!cw_gpu_guest_ok(ST, U(2), U(3), ml, 1) || !cw_gpu_buffer_access(ST, U(0), a[1], U(3), USAGE_COPY_DST)) return 4;
        return (uint32_t)ms_write_buffer(g->shim, slot_of(U(0)), a[1], mem + U(2), U(3));
    case OP_read_buffer:
        if (!cw_gpu_guest_ok(ST, U(2), U(3), ml, 1) || !cw_gpu_buffer_access(ST, U(0), a[1], U(3), USAGE_COPY_SRC)) return 4;
        if (!ms_read_buffer(g->shim, slot_of(U(0)), a[1], mem + U(2), U(3))) return 0;
        cw_gpu_host_error(ST, E_METAL);
        return E_METAL;
    case OP_create_texture:
        h = cw_gpu_texture(ST, U(0), U(1), U(2), U(3), TEX_SURFACE);
        return settle(g, h, h && ms_texture(g->shim, slot_of(h), U(1), U(2), U(3), TEX_SURFACE));
    case OP_texture_create:
        h = cw_gpu_texture(ST, U(0), U(1), U(2), U(3), U(4));
        return settle(g, h, h && ms_texture(g->shim, slot_of(h), U(1), U(2), U(3), U(4)));
    case OP_texture_write:      /* tex, x, y, w, h, ptr, len, bytes per row */
        if (!cw_gpu_guest_ok(ST, U(5), U(6), ml, 1)) return 4;
        rc = cw_gpu_texture_write(ST, U(0), U(1), U(2), U(3), U(4), U(7), U(6));
        if (!rc) return 4;
        return (uint32_t)ms_write_texture(g->shim, slot_of(U(0)), U(1), U(2), U(3), U(4), mem + U(5), U(7), rc);
    case OP_sampler_create:
        h = cw_gpu_sampler(ST, U(0), U(1));
        return settle(g, h, h && ms_sampler(g->shim, slot_of(h), U(1)));
    case OP_create_shader: return create_shader(g, U(0), mem, ml, U(1), U(2));
    case OP_create_compute_pipeline: return compute_pipeline(g, mem, ml, a);
    case OP_create_render_pipeline: {
        uint32_t w[PIPELINE_WORDS] = {1, [16] = U(8), 15};
        return render_pipeline(g, mem, ml, a, w);
    }
    case OP_render_pipeline_create: {
        uint32_t w[PIPELINE_WORDS];
        return guest_words(g, mem, ml, U(8), PIPELINE_WORDS, w) ? render_pipeline(g, mem, ml, a, w) : 0;
    }
    case OP_create_bind_group: return bind_group(g, mem, ml, a);
    case OP_create_encoder:
        h = cw_gpu_encoder(ST, U(0));
        return settle(g, h, h && ms_encoder(g->shim, slot_of(h)));
    case OP_begin_compute:
        rc = cw_gpu_begin_compute(ST, U(0));
        return rc ? rc : (uint32_t)ms_begin_compute(g->shim, slot_of(U(0)));
    case OP_begin_render: {
        uint32_t w[PASS_WORDS] = {1, [8] = U(1), U(2) != 0, f32_bits(a[3]), f32_bits(a[4]), f32_bits(a[5]), f32_bits(a[6])};
        return begin_render(g, U(0), w);
    }
    case OP_begin_render_pass: {
        uint32_t w[PASS_WORDS];
        return guest_words(g, mem, ml, U(1), PASS_WORDS, w) ? begin_render(g, U(0), w) : 4;
    }
    case OP_end_pass:
        rc = cw_gpu_end_pass(ST, U(0));
        return rc ? rc : (uint32_t)ms_end_pass(g->shim, slot_of(U(0)));
    case OP_set_pipeline: return cw_gpu_set_pipeline(ST, U(0), U(1));
    case OP_set_bind_group: return cw_gpu_set_bind_group(ST, U(0), U(1), U(2));
    case OP_set_vertex_buffer: return cw_gpu_set_vertex_buffer(ST, U(0), U(1), U(2), a[3]);
    case OP_set_index_buffer: return cw_gpu_set_index_buffer(ST, U(0), U(1), U(2), a[3], a[4]);
    case OP_set_viewport: return cw_gpu_set_viewport(ST, U(0), U(1), U(2), U(3), U(4), U(5), U(6));
    case OP_set_scissor_rect: return cw_gpu_set_scissor(ST, U(0), U(1), U(2), U(3), U(4));
    case OP_set_blend_constant: return cw_gpu_set_blend_constant(ST, U(0), U(1), U(2), U(3), U(4));
    case OP_set_stencil_reference: return cw_gpu_set_stencil_reference(ST, U(0), U(1));
    case OP_dispatch: {
        uint32_t n[3] = {U(1), U(2), U(3)};
        rc = cw_gpu_dispatch(ST, U(0), n[0], n[1], n[2], d, MS_DRAW_WORDS);
        return rc ? rc : (uint32_t)ms_dispatch(g->shim, slot_of(U(0)), d, n);
    }
    case OP_dispatch_indirect:
        rc = cw_gpu_dispatch_indirect(ST, U(0), U(1), a[2], d, MS_DRAW_WORDS);
        return rc ? rc : (uint32_t)ms_dispatch_indirect(g->shim, slot_of(U(0)), d, a[2]);
    case OP_draw:
        rc = cw_gpu_draw(ST, U(0), U(1), U(2), U(3), U(4), d, MS_DRAW_WORDS);
        return rc ? rc : (uint32_t)ms_draw(g->shim, slot_of(U(0)), d, U(1), U(2), U(3), U(4));
    case OP_draw_indexed:       /* enc, indexes, instances, first index, base vertex, first instance */
        rc = cw_gpu_draw_indexed(ST, U(0), U(1), U(2), U(3), U(5), d, MS_DRAW_WORDS);
        return rc ? rc : (uint32_t)ms_draw_indexed(g->shim, slot_of(U(0)), d, U(1), U(2), (int32_t)U(4), U(5));
    case OP_draw_indirect:
        rc = cw_gpu_draw_indirect(ST, U(0), U(1), a[2], d, MS_DRAW_WORDS);
        return rc ? rc : (uint32_t)ms_draw_indirect(g->shim, slot_of(U(0)), d, a[2]);
    case OP_copy_buffer_to_texture:     /* enc, buf, offset, bytes per row, tex, x, y, w, h */
        rc = cw_gpu_copy_to_texture(ST, U(0), U(1), a[2], U(3), U(4), U(5), U(6), U(7), U(8));
        return rc ? rc : (uint32_t)ms_copy_to_texture(g->shim, slot_of(U(0)), slot_of(U(1)), a[2], U(3), slot_of(U(4)), U(5), U(6), U(7), U(8));
    case OP_copy_texture_to_texture:    /* enc, from, x, y, to, x, y, w, h */
        rc = cw_gpu_copy_texture_texture(ST, U(0), U(1), U(2), U(3), U(4), U(5), U(6), U(7), U(8));
        return rc ? rc : (uint32_t)ms_copy_texture_texture(g->shim, slot_of(U(0)), slot_of(U(1)), U(2), U(3), slot_of(U(4)), U(5), U(6), U(7), U(8));
    case OP_copy_texture_to_buffer:
        rc = cw_gpu_copy_texture(ST, U(0), U(1), U(2), a[3], U(4));
        return rc ? rc : (uint32_t)ms_copy_texture(g->shim, slot_of(U(0)), slot_of(U(1)), slot_of(U(2)), a[3], U(4));
    case OP_submit:
        rc = cw_gpu_submit(ST, U(0));
        return rc ? rc : (uint32_t)ms_submit(g->shim, slot_of(U(0)));
    case OP_wait:
        if (!ms_wait(g->shim)) return 0;
        cw_gpu_host_error(ST, E_METAL);
        return E_METAL;
    case OP_surface_acquire: return surface_acquire(g, U(0));
    case OP_surface_size: {
        uint32_t w, sh;
        ms_surface_get(g->shim, &w, &sh);
        return w << 16 | sh;
    }
    case OP_present:
        if (!cw_gpu_slot(ST, U(0), K_TEXTURE)) return 2;
        if (U(0) != g->surface) { cw_gpu_host_error(ST, 2); return 2; }
        g->surface = 0;
        rc = (uint32_t)ms_surface_present(g->shim, slot_of(U(0)));
        cw_gpu_destroy(ST, U(0));
        return rc;
    case OP_destroy: return destroy(g, U(0));
    case OP_last_error: return cw_gpu_take_error(ST);
    case OP_shader_error_pos: return g->error_pos;
    default: return 0;
    }
#undef U
}

/* ---- Wasm module in the JIT ---- */

#define MAX_IMPORTS 64u
#define OP_LOG 1000

struct CbModule {
    CwJit jit;
    CbGpu *gpu;
    uint8_t *wasm;
    size_t len;
    uint32_t nimports;
    int op[MAX_IMPORTS];
    CbModuleInfo info;
};

static uint32_t host_call(void *ud, uint32_t f, const uint64_t *args, uint32_t nargs, uint64_t *results, uint32_t nresults) {
    CbModule *m = ud;
    (void)nargs;
    if (f >= m->nimports) return 21;
    uint8_t *mem = m->jit.mem;
    uint64_t len = m->jit.ctx->reserved[0];       /* current linear memory size */
    if (m->op[f] == OP_LOG) {
        uint64_t p = (uint32_t)args[0], n = (uint32_t)args[1];
        if (cw_gpu_guest_ok(m->gpu->state, m->gpu->words, p, n, len, 1)) fprintf(stderr, "[guest] %.*s\n", (int)(n > 4096 ? 4096 : n), mem + p);
        return 0;
    }
    uint64_t r = cb_gpu_call(m->gpu, m->op[f], mem, len, args);
    if (nresults) results[0] = r;
    return 0;
}

static int uleb(const uint8_t **p, const uint8_t *end, uint32_t *v) {
    *v = 0;
    for (unsigned s = 0; s < 35 && *p < end; s += 7) {
        uint8_t b = *(*p)++;
        *v |= (uint32_t)(b & 127u) << s;
        if (b < 128) return 1;
    }
    return 0;
}

static char type_char(uint8_t t) { return t == 0x7f ? 'i' : t == 0x7e ? 'I' : t == 0x7d ? 'f' : t == 0x7c ? 'F' : '?'; }

/* Match every import with an operation and its exact signature. The module is valid by now. */
static int bind_imports(CbModule *m, char *err, size_t errlen) {
    const uint8_t *p = m->wasm + 8, *end = m->wasm + m->len;
    char (*sig)[48] = NULL;
    uint32_t ntypes = 0;
    int ok = 1;
    while (ok && p < end) {
        uint8_t id = *p++;
        uint32_t size, n;
        if (!uleb(&p, end, &size) || size > (size_t)(end - p)) break;
        const uint8_t *q = p, *e = p + size;
        p = e;
        if (id == 1 && !sig && uleb(&q, e, &n) && n <= 65536u) {
            sig = calloc(n ? n : 1, sizeof *sig);
            for (; sig && ntypes < n && q < e && *q == 0x60; ntypes++) {
                q++;
                uint32_t k = 0, c;
                for (int side = 0; side < 2; side++) {
                    if (!uleb(&q, e, &c) || c > (size_t)(e - q)) break;
                    for (uint32_t i = 0; i < c; i++, q++) if (k < 46) sig[ntypes][k++] = type_char(*q);
                    if (!side) sig[ntypes][k++ < 46 ? k - 1 : 46] = ':';
                }
            }
        } else if (id == 2 && uleb(&q, e, &n)) {
            for (uint32_t i = 0; ok && i < n; i++) {
                uint32_t ml, nl, t;
                if (!uleb(&q, e, &ml) || ml > (size_t)(e - q)) { ok = 0; break; }
                const char *mod = (const char *)q; q += ml;
                if (!uleb(&q, e, &nl) || nl > (size_t)(e - q)) { ok = 0; break; }
                const char *name = (const char *)q; q += nl;
                int op = -1;
                if (q < e && *q++ == 0 && uleb(&q, e, &t) && t < ntypes && m->nimports < MAX_IMPORTS) {
                    if (ml == 4 && !memcmp(mod, "wgpu", 4)) op = cb_gpu_import(name, nl, sig[t]);
                    if (ml == 9 && !memcmp(mod, "cleverbox", 9) && nl == 3 && !memcmp(name, "log", 3) && !strcmp(sig[t], "ii:")) op = OP_LOG;
                }
                if (op < 0) { snprintf(err, errlen, "import %.*s.%.*s is unknown or has the wrong type", (int)ml, mod, (int)nl, name); ok = 0; break; }
                m->op[m->nimports++] = op;
            }
        }
    }
    free(sig);
    return ok;
}

CbModule *cb_module_open(const uint8_t *wasm, size_t len, CbGpu *g, char *err, size_t errlen) {
    CbModule *m = calloc(1, sizeof *m);
    if (!m || !(m->wasm = malloc(len ? len : 1))) { free(m); return NULL; }
    memcpy(m->wasm, wasm, len);
    m->len = len;
    m->gpu = g;
    if (cw_jit_init(&m->jit, CW_JIT_DEFAULT_VM_WORDS, 256ull << 20)) {
        snprintf(err, errlen, "cannot reserve linear memory");
        free(m->wasm); free(m);
        return NULL;
    }
    cw_jit_set_host_fn(&m->jit, host_call, m);
    double t0 = now_ms();
    uint32_t rc = cw_jit_load(&m->jit, m->wasm, len);
    double t1 = now_ms();
    if (rc) snprintf(err, errlen, "module rejected: error %u", rc);
    else if (bind_imports(m, err, errlen)) {
        rc = cw_jit_compile(&m->jit, m->wasm, len);
        if (!rc) {
            m->info = (CbModuleInfo){t1 - t0, now_ms() - t1, m->jit.image->meta[CW_META_NFUNCS] - m->nimports, 0, 0};
            for (uint32_t f = m->nimports; f < m->jit.image->meta[CW_META_NFUNCS]; f++) m->info.native += cw_jit_native(&m->jit, f) != 0;
            return m;
        }
        snprintf(err, errlen, "JIT error %u", rc);
    }
    cb_module_free(m);
    return NULL;
}

void cb_module_free(CbModule *m) {
    if (!m) return;
    ms_wait(m->gpu->shim);      /* zero-copy buffers alias this linear memory */
    cw_jit_free(&m->jit);
    free(m->wasm);
    free(m);
}

uint32_t cb_module_call(CbModule *m, const char *name, const uint64_t *args, uint32_t nargs, uint64_t *result) {
    uint32_t f = clever_wasm_find_export(m->wasm, m->len, m->jit.vm, m->jit.vm_words, (const uint8_t *)name, strlen(name));
    uint64_t r[8] = {0};
    uint32_t nr = 0;
    if (f == UINT32_MAX) return UINT32_MAX;
    uint32_t rc = cw_jit_call(&m->jit, f, args, nargs, 0, r, &nr);
    if (result) *result = r[0];
    return rc;
}

uint8_t *cb_module_memory(CbModule *m, uint64_t *len) {
    *len = m->jit.ctx->reserved[0];
    return m->jit.mem;
}

void cb_module_info(const CbModule *m, CbModuleInfo *out) {
    *out = m->info;
    out->memory_bytes = m->jit.ctx->reserved[0];
}

/* ---- /dev/fb0 ---- */

static const char fb_wgsl[] = {
#embed "shaders/framebuffer.wgsl"
};

/* The screen is a guest of the same engine whose linear memory is the shared framebuffer region:
 * its requests pass the same verified checks as those of a Wasm module. */
struct CbScreen { CbGpu *g; uint8_t *mem; uint64_t len; uint32_t uniform, pixels, pipeline, group; };

CbScreen *cb_screen_create(CbGpu *g, void *pixels, uint64_t bytes) {
    CbScreen *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->g = g; s->mem = pixels; s->len = bytes;
    uint32_t sh = create_shader(g, g->device, (const uint8_t *)fb_wgsl, sizeof fb_wgsl, 0, sizeof fb_wgsl);
    uint64_t args[4] = {g->device, 0, bytes, 128};
    s->pixels = (uint32_t)cb_gpu_call(g, OP_map_guest_buffer, s->mem, bytes, args);
    uint64_t ub[3] = {g->device, 256, 64 | USAGE_COPY_DST};
    s->uniform = (uint32_t)cb_gpu_call(g, OP_create_buffer, NULL, 0, ub);
    struct { char vs[8], fs[8]; uint32_t layout, entries[8]; } c = {"vs_main", "fs_main", 0, {0, s->uniform, 0, 0, 1, s->pixels, 0, 0}};
#define AT(f) offsetof(__typeof__(c), f)
    uint64_t pa[9] = {sh, AT(vs), 7, sh, AT(fs), 7, AT(layout), 1, 2}, ga[3] = {g->device, AT(entries), 2};
#undef AT
    s->pipeline = (uint32_t)cb_gpu_call(g, OP_create_render_pipeline, (uint8_t *)&c, sizeof c, pa);
    s->group = bind_group(g, (uint8_t *)&c, sizeof c, ga);
    if (sh) destroy(g, sh);            /* the pipeline keeps what it needs */
    if (!s->pipeline || !s->group) { cb_screen_free(s); return NULL; }
    return s;
}

int cb_screen_draw(CbScreen *s, uint32_t w, uint32_t h, uint32_t stride) { return cb_screen_draw_at(s, 0, w, h, stride); }

int cb_screen_draw_at(CbScreen *s, uint64_t at, uint32_t w, uint32_t h, uint32_t stride) {
    CbGpu *g = s->g;
    if (!w || !h || stride / 4 < w || stride % 4 || at % 4 || at > s->len || (uint64_t)stride * h > s->len - at) return 1;
    uint32_t t = surface_acquire(g, g->device), vw, vh;
    if (!t) return 1;
    ms_surface_get(g->shim, &vw, &vh);
    struct { uint32_t w, h, stride, base; float view[2]; } u = {w, h, stride, (uint32_t)(at / 4), {(float)vw, (float)vh}};
    uint64_t wr[4] = {s->uniform, 0, 0, sizeof u};
    uint32_t bad = (uint32_t)cb_gpu_call(g, OP_write_buffer, (uint8_t *)&u, sizeof u, wr);
    uint64_t dev = g->device, enc = cb_gpu_call(g, OP_create_encoder, NULL, 0, &dev);
    uint64_t begin[7] = {enc, t, 0, 0, 0, 0, 0}, pipe[2] = {enc, s->pipeline}, grp[3] = {enc, 0, s->group}, dr[5] = {enc, 3, 1, 0, 0}, pr = t;
    bad |= (uint32_t)cb_gpu_call(g, OP_begin_render, NULL, 0, begin);
    bad |= (uint32_t)cb_gpu_call(g, OP_set_pipeline, NULL, 0, pipe);
    bad |= (uint32_t)cb_gpu_call(g, OP_set_bind_group, NULL, 0, grp);
    bad |= (uint32_t)cb_gpu_call(g, OP_draw, NULL, 0, dr);
    bad |= (uint32_t)cb_gpu_call(g, OP_end_pass, NULL, 0, &enc);
    bad |= (uint32_t)cb_gpu_call(g, OP_submit, NULL, 0, &enc);
    bad |= (uint32_t)cb_gpu_call(g, OP_present, NULL, 0, &pr);
    return bad != 0;
}

void cb_screen_free(CbScreen *s) {
    if (!s) return;
    ms_wait(s->g->shim);
    if (s->group) destroy(s->g, s->group);
    if (s->pipeline) destroy(s->g, s->pipeline);
    if (s->pixels) destroy(s->g, s->pixels);
    if (s->uniform) destroy(s->g, s->uniform);
    free(s);
}
