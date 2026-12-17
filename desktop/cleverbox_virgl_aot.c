/* The 3D renderer of the AOT mode: desktop/wasmdroid_virgl.c with virglrenderer compiled ahead of time.
 *
 * In the other modes virgl.wasm runs in the JIT. Here wasm2c has turned the same file into C and
 * clang into ARM64 (tools/build_cleverbox.sh), so that the mode keeps its promise: no executable
 * memory beside signed files. Everything above and below stays as it is: the same commands from the
 * guest, the same import handler, the same ANGLE on Metal, and the same saved state, so a machine
 * moves between the modes with its windows.
 *
 * The generated code checks each of its memory accesses. A trap ends the renderer and not the
 * machine, as in the JIT. */
#include <stdint.h>
#define cw_jit_call_fn virgl_call_fn /* the kernel's are in desktop/cleverbox_aot.c */
#define cw_jit_free virgl_free
#define CW_VIRGL_AOT 1
#include "wasmdroid_virgl.c"
#undef cw_jit_call_fn
#undef cw_jit_free

#include <setjmp.h>
#include "virgl.h"

typedef struct VirglAot VirglAot;
struct w2c_virgl_env { VirglAot *a; };
struct w2c_virgl_wasi { VirglAot *a; };
struct VirglAot {
    w2c_virgl inst;
    struct w2c_virgl_env env;
    struct w2c_virgl_wasi wasi;
    WdVirgl *v;
    jmp_buf *out; /* where a trap goes */
};
static _Thread_local VirglAot *running;

/* From the runtime's trap handler, which the kernel shares (desktop/cleverbox_aot.c). */
void virgl_aot_trap(int code) { if (running && running->out) longjmp(*running->out, code ? code : 1); }

static uint64_t virgl_import(VirglAot *a, uint32_t func, const uint64_t *args, uint32_t np, uint32_t nr) {
    uint64_t res[1] = {0};
    uint32_t trap = import_call(a->v, func, args, np, res, nr);
    if (trap) longjmp(*a->out, (int)trap);
    return res[0];
}
static uint64_t bits_f32(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }
static uint64_t bits_f64(double d) { uint64_t b; memcpy(&b, &d, 8); return b; }
static double f64_bits(uint64_t b) { return D(b); }
#include "virgl_imports.inc"

uint32_t virgl_call_fn(CwJit *j, const CwJitFn *fn, const uint64_t *x, uint32_t n, uint64_t *results, uint32_t *nresults) {
    VirglAot *a = (VirglAot *)(void *)j->block;
    w2c_virgl *i = &a->inst;
    jmp_buf here, *outer = a->out; /* an import may call the module again: malloc, free */
    VirglAot *before = running;
    (void)n;
    int trap = setjmp(here);
    if (trap) { a->out = outer; running = before; return (uint32_t)trap; }
    a->out = &here;
    running = a;
    uint32_t r = 0;
#define A(k) ((uint32_t)x[k])
    switch (fn->func) {
    case E___wasm_call_ctors: w2c_virgl_0x5F_wasm_call_ctors(i); break;
    case E_malloc: r = w2c_virgl_malloc(i, A(0)); break;
    case E_free: w2c_virgl_free(i, A(0)); break;
    case E_kw_virgl_init: r = w2c_virgl_kw_virgl_init(i, A(0)); break;
    case E_kw_vgpu_set_profile: r = w2c_virgl_kw_vgpu_set_profile(i, A(0)); break;
    case E_kw_vgpu_command: r = w2c_virgl_kw_vgpu_command(i, A(0), A(1), A(2), A(3)); break;
    case E_kw_vgpu_capset: r = w2c_virgl_kw_vgpu_capset(i, A(0), A(1), A(2), A(3)); break;
    case E_kw_vgpu_format: r = w2c_virgl_kw_vgpu_format(i, A(0)); break;
    case E_kw_vgpu_fence: r = w2c_virgl_kw_vgpu_fence(i); break;
    case E_kw_vgpu_fences_done: r = w2c_virgl_kw_vgpu_fences_done(i); break;
    case E_kw_vgpu_present: r = w2c_virgl_kw_vgpu_present(i, A(0), A(1), A(2), A(3), A(4)); break;
    case E_kw_vgpu_save: r = w2c_virgl_kw_vgpu_save(i); break;
    case E_kw_vgpu_save_ptr: r = w2c_virgl_kw_vgpu_save_ptr(i); break;
    case E_kw_vgpu_save_len: r = w2c_virgl_kw_vgpu_save_len(i); break;
    case E_kw_vgpu_save_free: w2c_virgl_kw_vgpu_save_free(i); break;
    case E_kw_vgpu_restore: r = w2c_virgl_kw_vgpu_restore(i, A(0), A(1)); break;
    default: break;
    }
#undef A
    a->out = outer;
    running = before;
    results[0] = r;
    *nresults = 1;
    return 0;
}

/* In place of the module's file: it is in this program. */
static int module_open(WdVirgl *v, char *why, size_t size) {
    double t = now_ms();
    VirglAot *a = calloc(1, sizeof *a);
    CwJitCtx *ctx = calloc(1, sizeof *ctx);
    if (!a || !ctx) { free(a); free(ctx); snprintf(why, size, "out of memory"); return -1; }
    if (!wasm_rt_is_initialized()) wasm_rt_init(); /* the kernel's instance came first */
    a->v = v;
    a->env.a = a->wasi.a = a;
    v->jit.block = (uint64_t *)(void *)a;
    v->jit.ctx = ctx;
    v->nimports = sizeof virgl_import_names / sizeof *virgl_import_names;
    _Static_assert(sizeof virgl_import_names / sizeof *virgl_import_names <= 256, "imports");
    for (uint32_t i = 0; i < v->nimports; i++) {
        uint32_t k = 0;
        while (k < NIMPORTS && strcmp(import_names[k], virgl_import_names[i])) k++;
        if (k == NIMPORTS) { snprintf(why, size, "virglrenderer needs %s", virgl_import_names[i]); return -1; }
        v->import[i] = (uint16_t)k;
    }
    jmp_buf here;
    int trap = setjmp(here);
    if (trap) { running = NULL; a->out = NULL; snprintf(why, size, "virglrenderer trapped (%d)", trap); return -1; }
    a->out = &here;
    running = a;
    wasm2c_virgl_instantiate(&a->inst, &a->env, &a->wasi);
    running = NULL;
    a->out = NULL;
    /* All the memory it may grow to, at once: pages cost nothing before they are used. */
    wasm_rt_memory_t *m = w2c_virgl_memory(&a->inst);
    if (m->pages < m->max_pages) wasm_rt_grow_memory(m, m->max_pages - m->pages);
    if (m->pages != m->max_pages) { snprintf(why, size, "out of memory"); return -1; }
    v->jit.mem = m->data;
    ctx->reserved[0] = m->size;
    for (uint32_t i = 0; i < NEXPORTS; i++) v->fn[i].func = i;
    v->stats.load_ms = now_ms() - t;
    return 0;
}

void virgl_free(CwJit *j) {
    VirglAot *a = (VirglAot *)(void *)j->block;
    if (j->mem) wasm2c_virgl_free(&a->inst);
    free(j->ctx);
    free(a);
    memset(j, 0, sizeof *j);
}
