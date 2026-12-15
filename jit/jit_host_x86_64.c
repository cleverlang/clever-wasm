/* clever-wasm x86_64 JIT host runtime: strict W^X mmap image, entry, and exact runtime thunks. */
#define _POSIX_C_SOURCE 200809L
#include "x86_64_jit.h"
#include "cw_interp.h"     /* clever header src/api.clvr            (verified interpreter) */
#include "cw_jit_x86_64.h" /* clever header src/jit_x86_64_api.clvr (verified x86_64 JIT)  */

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#if !defined(__x86_64__)
#error "The clever-wasm x86_64 JIT host requires x86_64"
#endif

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

#define WASM_PAGE 65536u
#define HDR_NUM_FUNCS 2u
#define HDR_MEM_PAGES 5u
#define HDR_LAST_NRES 13u
#include "jit_host_imports.h"

static uint64_t *ctx_vm(CwJitCtx *ctx) { return (uint64_t *)(void *)ctx + CW_JIT_CTX_WORDS; }

static void refresh_memlim(CwJitCtx *ctx) {
    uint64_t bytes = ctx_vm(ctx)[HDR_MEM_PAGES] * WASM_PAGE;
    if (bytes > ctx->mem_len) bytes = ctx->mem_len;
    ctx->memlim = (int64_t)bytes - 8;
}

/* ---- thunks called from JIT code (System V AMD64; rbx/rbp/r12..r15 preserved) ---- */

static uint32_t h_call(uint32_t f, uint64_t fp, uint64_t depth, CwJitCtx *ctx) {
    uint64_t *vm = ctx_vm(ctx);
    uint64_t sig = vm[OFF_FUNCS + 2u * f + 1u];
    uint32_t np = (uint32_t)((sig >> 16) & 0xFFFFu);
    if (f < vm[HDR_NUM_IMPORTED_FUNCS])
        return call_import(ctx, f, fp, depth, np, (uint32_t)(sig >> 48));
    uint64_t args[8], res[8] = {0};
    memcpy(args, ctx->args, sizeof args);
    uint32_t rc = clever_wasm_jit_x86_64_interp_call(vm, ctx->vm_words, ctx->mem, ctx->mem_len, f, args, 8,
                                                     np > 8 ? 8 : np, (uint32_t)fp, (uint32_t)depth, res, 8);
    rc = finish_imports(ctx, vm, rc, res);
    memcpy(ctx->results, res, sizeof res);
    refresh_memlim(ctx);
    return rc;
}

static uint64_t h_grow(uint32_t delta, CwJitCtx *ctx) {
    uint64_t r = clever_wasm_jit_x86_64_mem_grow(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, delta);
    refresh_memlim(ctx);
    return r;
}

static uint32_t h_copy(uint32_t d, uint32_t s, uint32_t n, CwJitCtx *ctx) {
    return clever_wasm_jit_x86_64_mem_copy(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, d, s, n);
}

static uint32_t h_fill(uint32_t d, uint32_t v, uint32_t n, CwJitCtx *ctx) {
    return clever_wasm_jit_x86_64_mem_fill(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, d, v, n);
}

/* ---- image ---- */

int cw_jit_image_build(CwJitImage *img, const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words) {
    size_t bytes = CW_JIT_DEFAULT_CODE_BYTES;
    void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) {
        img->status = 22u;
        return -1;
    }
    uint32_t *work = calloc(CW_JIT_WORK_WORDS, sizeof(uint32_t));
    if (!work) {
        munmap(map, bytes);
        img->status = 22u;
        return -1;
    }
    uint32_t rc = clever_wasm_jit_x86_64_compile(wasm, len, vm, vm_words, (uint8_t *)map, bytes, img->meta,
                                                 CW_JIT_META_WORDS, work, CW_JIT_WORK_WORDS);
    free(work);
    img->status = rc;
    if (rc != 0) {
        munmap(map, bytes);
        return -1;
    }
    if (mprotect(map, bytes, PROT_READ | PROT_EXEC) != 0) {
        munmap(map, bytes);
        img->status = 22u;
        return -1;
    }
    img->code = (uint8_t *)map;
    img->code_bytes = bytes;
    return 0;
}

void cw_jit_image_free(CwJitImage *img) {
    if (img->code) munmap(img->code, img->code_bytes);
    img->code = NULL;
}

/* ---- instances ---- */

int cw_jit_init(CwJit *j, uint64_t vm_words, uint64_t mem_len) {
    memset(j, 0, sizeof *j);
    void *block = NULL;
    if (posix_memalign(&block, 64, (CW_JIT_CTX_WORDS + vm_words) * sizeof(uint64_t))) return -1;
    memset(block, 0, (CW_JIT_CTX_WORDS + vm_words) * sizeof(uint64_t));
    uint8_t *mem = calloc(mem_len ? mem_len : 1, 1);
    if (!mem) {
        free(block);
        return -1;
    }
    j->block = block;
    j->ctx = (CwJitCtx *)block;
    j->vm = (uint64_t *)block + CW_JIT_CTX_WORDS;
    j->vm_words = vm_words;
    j->mem = mem;
    j->mem_len = mem_len;
    j->ctx->mem = mem;
    j->ctx->mem_len = mem_len;
    j->ctx->vm_words = vm_words;
    j->ctx->h_call = (void *)h_call;
    j->ctx->h_grow = (void *)h_grow;
    j->ctx->h_copy = (void *)h_copy;
    j->ctx->h_fill = (void *)h_fill;
    return 0;
}

uint32_t cw_jit_load(CwJit *j, const uint8_t *wasm, size_t len) {
    uint32_t rc = clever_wasm_load(wasm, len, j->vm, j->vm_words, j->mem, j->mem_len);
    return finish_imports(j->ctx, j->vm, rc, j->ctx->results);
}

uint32_t cw_jit_compile(CwJit *j, const uint8_t *wasm, size_t len) {
    if (j->image) {
        cw_jit_cache_release(j->image);
        j->image = NULL;
    }
    const CwJitImage *img = cw_jit_cache_get(wasm, len, j->vm, j->vm_words);
    if (!img) return 22u;
    if (img->status != 0) {
        uint32_t st = img->status;
        cw_jit_cache_release(img);
        return st;
    }
    j->image = img;
    return 0;
}

void cw_jit_free(CwJit *j) {
    if (j->image) cw_jit_cache_release(j->image);
    free(j->block);
    free(j->mem);
    memset(j, 0, sizeof *j);
}

void cw_jit_reset(CwJit *j) {
    if (j->image) cw_jit_cache_release(j->image);
    j->image = NULL;
    uint64_t bytes = j->vm[HDR_MEM_PAGES] * WASM_PAGE;
    if (bytes > j->mem_len || j->vm[HDR_MEM_PAGES] > 65536u) bytes = j->mem_len;
    memset(j->mem, 0, bytes);
    memset(j->vm, 0, j->vm_words * sizeof(uint64_t));
    CwJitCtx *ctx = j->ctx;
    memset(ctx->args, 0, sizeof ctx->args);
    memset(ctx->results, 0, sizeof ctx->results);
    ctx->memlim = 0;
    ctx->entry_sp = 0;
    ctx->depth = 0;
    ctx->vfp = 0;
}

int cw_jit_native(const CwJit *j, uint32_t func) {
    const CwJitImage *img = j->image;
    if (!img || func >= img->meta[CW_META_NFUNCS]) return 0;
    return (img->meta[CW_META_FLAGS(func)] & CW_FLAG_NATIVE) != 0;
}

typedef uint32_t (*cw_trampoline_fn)(CwJitCtx *ctx, uint64_t func);

uint32_t cw_jit_call(CwJit *j, uint32_t func, const uint64_t *args, uint32_t nargs,
                     uint64_t fuel, uint64_t *results, uint32_t *nresults) {
    const CwJitImage *img = j->image;
    if (img && fuel == 0 && func < img->meta[CW_META_NFUNCS]) {
        uint32_t flags = img->meta[CW_META_FLAGS(func)];
        uint32_t np = (flags >> 8) & 0xFFu, nr = (flags >> 16) & 0xFFu, mask = flags >> 24;
        uint64_t sig = j->vm[OFF_FUNCS + 2u * func + 1u];
        int ok = np == nargs && np <= 8 && nr <= 8 &&
                 np == ((sig >> 16) & 0xffffu) && nr == (sig >> 48);
        for (uint32_t k = 0; ok && k < np; k++)
            if (((mask >> k) & 1u) && (args[k] >> 32) != 0) ok = 0; /* not canonical i32 */
        if (ok) {
            CwJitCtx *ctx = j->ctx;
            memset(ctx->args, 0, sizeof ctx->args);
            if (np) memcpy(ctx->args, args, np * sizeof(uint64_t));
            refresh_memlim(ctx);
            cw_trampoline_fn tramp = (cw_trampoline_fn)(void *)img->code;
            uint32_t rc = tramp(ctx, func);
            if (rc == 0) {
                if (nr) memcpy(results, ctx->results, nr * sizeof(uint64_t));
                if (nresults) *nresults = nr;
                j->vm[HDR_LAST_NRES] = nr;
            }
            return rc;
        }
    }
    uint64_t none = 0;
    uint64_t out[8] = {0};
    uint32_t rc = clever_wasm_call(j->vm, j->vm_words, j->mem, j->mem_len, func, nargs ? args : &none, nargs,
                                   nargs, fuel ? fuel : UINT64_MAX, out, 8);
    rc = finish_imports(j->ctx, j->vm, rc, out);
    uint32_t nr = (uint32_t)j->vm[HDR_LAST_NRES];
    if (rc == 0) {
        if (nr > 8) nr = 8;
        memcpy(results, out, nr * sizeof(uint64_t));
        if (nresults) *nresults = nr;
    }
    return rc;
}
