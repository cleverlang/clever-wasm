/* clever-wasm ARM64 JIT host runtime: W^X MAP_JIT image, entry, and exact runtime thunks. */
#define _DARWIN_C_SOURCE
#include "arm64_jit.h"
#include "cw_interp.h" /* clever header src/api.clvr     (verified interpreter) */
#include "cw_jit.h"    /* clever header src/jit_api.clvr (verified ARM64 JIT)  */

#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>

#if !defined(__APPLE__) || !defined(__aarch64__)
#error "The clever-wasm ARM64 JIT host requires Apple Silicon macOS"
#endif

#define WASM_PAGE 65536u
#define CW_JIT_GUARD_BYTES ((8ull << 30) + 65536ull) /* 8 GiB + 64 KiB virtual guard region */
#define HDR_NUM_FUNCS 2u
#define HDR_MEM_PAGES 5u
#define HDR_LAST_NRES 13u
#define CW_JIT_XARGS 1
#include "jit_host_imports.h"

typedef struct {
    uintptr_t code_lo;
    uintptr_t code_hi;
    uintptr_t trap_exit;
    uintptr_t mem_lo;
    uintptr_t mem_hi;
    volatile sig_atomic_t active;
} CwTrapFrame;

static _Thread_local CwTrapFrame cw_tls_trap;
static pthread_once_t cw_trap_once = PTHREAD_ONCE_INIT;

static void cw_segv_handler(int sig, siginfo_t *si, void *uctx) {
    if (cw_tls_trap.active) {
        ucontext_t *uc = (ucontext_t *)uctx;
        uintptr_t pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
        uintptr_t addr = (uintptr_t)si->si_addr;
        if (pc >= cw_tls_trap.code_lo && pc < cw_tls_trap.code_hi &&
            addr >= cw_tls_trap.mem_lo && addr < cw_tls_trap.mem_hi) {
            uc->uc_mcontext->__ss.__x[0] = 4ull; /* TRAP_MEM_OOB */
            uc->uc_mcontext->__ss.__pc = cw_tls_trap.trap_exit;
            return;
        }
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_DFL;
    sigaction(sig, &sa, NULL);
    raise(sig);
}

static void cw_install_trap_handler_impl(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = cw_segv_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}

static void cw_install_trap_handler(void) {
    pthread_once(&cw_trap_once, cw_install_trap_handler_impl);
}

static uint64_t *ctx_vm(CwJitCtx *ctx) { return (uint64_t *)(void *)ctx + CW_JIT_CTX_WORDS; }

/* MEMLIM register value: min(pages * 64 KiB, reserved bytes) - 8 (signed). */
static void refresh_memlim(CwJitCtx *ctx) {
    uint64_t bytes = ctx_vm(ctx)[HDR_MEM_PAGES] * WASM_PAGE;
    if (bytes > ctx->mem_len) bytes = ctx->mem_len;
    ctx->memlim = (int64_t)bytes - 8;
}

/* The interpreter zeroes grown pages before publishing HDR_MEM_PAGES.
 * Give it a shared writable view on first fallback, keeping the JIT guard
 * intact even if an import reenters native code. */
static uint8_t *interp_memory(CwJitCtx *ctx) {
    if (ctx->reserved[0] >= ctx->mem_len) return ctx->mem;
    if (!ctx->interp_mem) {
        mach_vm_address_t addr = 0;
        vm_prot_t cur, max;
        if (mach_vm_remap(mach_task_self(), &addr, ctx->mem_len, 0, VM_FLAGS_ANYWHERE,
                          mach_task_self(), (mach_vm_address_t)ctx->mem, FALSE,
                          &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS)
            return NULL;
        if (mprotect((void *)addr, ctx->mem_len, PROT_READ | PROT_WRITE)) {
            mach_vm_deallocate(mach_task_self(), addr, ctx->mem_len);
            return NULL;
        }
        ctx->interp_mem = (uint8_t *)addr;
    }
    return ctx->interp_mem;
}

static uint32_t publish_growth(CwJitCtx *ctx, uint32_t rc) {
    uint64_t bytes = ctx_vm(ctx)[HDR_MEM_PAGES] * WASM_PAGE;
    uint64_t old = ctx->reserved[0];
    if (bytes > ctx->mem_len) bytes = ctx->mem_len;
    if (bytes > old) {
        if (mprotect(ctx->mem + old, bytes - old, PROT_READ | PROT_WRITE)) return 22u;
        ctx->reserved[0] = bytes;
        refresh_memlim(ctx);
    }
    return rc;
}

/* A suspended interpreter may have grown memory before calling the host.
 * Publish that growth before each callback, including subsequent resumes. */
static uint32_t interp_host(void *ud, uint32_t f, const uint64_t *args, uint32_t np,
                            uint64_t *results, uint32_t nr) {
    CwJitCtx *ctx = ud;
    uint32_t rc = publish_growth(ctx, 0);
    if (rc || !ctx->h_host_call) return rc ? rc : 24u;
    return ctx->h_host_call(ctx->host_ud, f, args, np, results, nr);
}

static __attribute__((noinline)) uint32_t resume_imports(CwJitCtx *ctx, uint8_t *mem, uint64_t *res) {
    CwJitCtx view = *ctx;
    view.mem = mem;
    view.host_ud = ctx;
    view.h_host_call = interp_host;
    return finish_imports(&view, ctx_vm(ctx), 24u, res);
}

/* ---- thunks called from JIT code (AAPCS64; x19..x28 preserved) ---- */

static uint32_t h_call(uint32_t f, uint64_t fp, uint64_t depth, CwJitCtx *ctx) {
    uint64_t *vm = ctx_vm(ctx);
    uint64_t sig = vm[OFF_FUNCS + 2u * f + 1u];
    uint32_t np = (uint32_t)((sig >> 16) & 0xFFFFu);
    if (f < vm[HDR_NUM_IMPORTED_FUNCS])
        return call_import(ctx, f, fp, depth, np, (uint32_t)(sig >> 48));
    uint64_t args[32] = {0}, res[8] = {0};
    memcpy(args, ctx->args, 8u * sizeof(uint64_t));
    if (np > 8u) {
        uint32_t extra = np > 32u ? 24u : (np - 8u);
        memcpy(args + 8, &ctx->reserved[1], extra * sizeof(uint64_t));
    }
    uint8_t *mem = interp_memory(ctx);
    if (!mem) return 22u;
    uint32_t rc = clever_wasm_jit_interp_call(vm, ctx->vm_words, mem, ctx->mem_len, f, args, 32,
                                              np > 32 ? 32 : np, (uint32_t)fp, (uint32_t)depth, res, 8);
    if (rc == 24u) rc = resume_imports(ctx, mem, res);
    memcpy(ctx->results, res, sizeof res);
    return publish_growth(ctx, rc);
}

static uint64_t h_grow(uint32_t delta, CwJitCtx *ctx) {
    uint64_t old_bytes = ctx->reserved[0];
    uint64_t old_pages = ctx_vm(ctx)[HDR_MEM_PAGES];
    uint64_t new_pages = old_pages + (uint64_t)delta;
    uint64_t new_bytes = new_pages * WASM_PAGE;
    int widened = 0;
    if (delta > 0 && new_pages <= 65536ull && new_bytes > old_bytes && new_bytes <= ctx->mem_len) {
        if (mprotect(ctx->mem + old_bytes, (size_t)(new_bytes - old_bytes), PROT_READ | PROT_WRITE) == 0)
            widened = 1;
    }
    uint64_t r = clever_wasm_jit_mem_grow(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, delta);
    uint64_t actual = ctx_vm(ctx)[HDR_MEM_PAGES] * WASM_PAGE;
    if (actual > ctx->mem_len) actual = ctx->mem_len;
    if (widened && actual < new_bytes) {
        mprotect(ctx->mem + actual, (size_t)(new_bytes - actual), PROT_NONE);
    }
    ctx->reserved[0] = actual;
    refresh_memlim(ctx);
    return r;
}

static uint32_t h_copy(uint32_t d, uint32_t s, uint32_t n, CwJitCtx *ctx) {
    return clever_wasm_jit_mem_copy(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, d, s, n);
}

static uint32_t h_fill(uint32_t d, uint32_t v, uint32_t n, CwJitCtx *ctx) {
    return clever_wasm_jit_mem_fill(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, d, v, n);
}

/* ---- image ---- */

int cw_jit_image_build(CwJitImage *img, const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words) {
    size_t words = CW_JIT_DEFAULT_CODE_WORDS;
    size_t bytes = words * 4u;
    void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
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
    pthread_jit_write_protect_np(0);
    uint32_t rc = clever_wasm_jit_compile(wasm, len, vm, vm_words, (uint32_t *)map, words, img->meta,
                                          CW_JIT_META_WORDS, work, CW_JIT_WORK_WORDS);
    pthread_jit_write_protect_np(1);
    free(work);
    img->status = rc;
    if (rc != 0) {
        munmap(map, bytes);
        return -1;
    }
    sys_icache_invalidate(map, (size_t)img->meta[CW_META_WORDS] * 4u);
    img->code = (uint32_t *)map;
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
    cw_install_trap_handler();
    if (mem_len > (4ull << 30)) mem_len = (4ull << 30);
    void *block = NULL;
    if (posix_memalign(&block, 64, (CW_JIT_CTX_WORDS + vm_words) * sizeof(uint64_t))) return -1;
    memset(block, 0, (CW_JIT_CTX_WORDS + vm_words) * sizeof(uint64_t));
    void *mem = mmap(NULL, (size_t)CW_JIT_GUARD_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) {
        free(block);
        return -1;
    }
    j->block = block;
    j->ctx = (CwJitCtx *)block;
    j->vm = (uint64_t *)block + CW_JIT_CTX_WORDS;
    j->vm_words = vm_words;
    j->mem = (uint8_t *)mem;
    j->mem_len = mem_len;
    j->ctx->mem = (uint8_t *)mem;
    j->ctx->mem_len = mem_len;
    j->ctx->vm_words = vm_words;
    j->ctx->h_call = (void *)h_call;
    j->ctx->h_grow = (void *)h_grow;
    j->ctx->h_copy = (void *)h_copy;
    j->ctx->h_fill = (void *)h_fill;
    j->ctx->reserved[0] = 0; /* active PROT_READ|PROT_WRITE bytes */
    return 0;
}

uint32_t cw_jit_load(CwJit *j, const uint8_t *wasm, size_t len) {
    if (j->mem_len > 0) mprotect(j->mem, (size_t)j->mem_len, PROT_READ | PROT_WRITE);
    uint32_t rc = clever_wasm_load(wasm, len, j->vm, j->vm_words, j->mem, j->mem_len);
    rc = finish_imports(j->ctx, j->vm, rc, j->ctx->results);
    uint64_t active = (rc == 0) ? j->vm[HDR_MEM_PAGES] * WASM_PAGE : 0;
    if (active > j->mem_len) active = j->mem_len;
    if (j->mem_len > active) mprotect(j->mem + active, (size_t)(j->mem_len - active), PROT_NONE);
    j->ctx->reserved[0] = active;
    refresh_memlim(j->ctx);
    return rc;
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
    if (j->ctx && j->ctx->interp_mem) mach_vm_deallocate(mach_task_self(), (uintptr_t)j->ctx->interp_mem, j->mem_len);
    free(j->block);
    if (j->mem) munmap(j->mem, (size_t)CW_JIT_GUARD_BYTES);
    memset(j, 0, sizeof *j);
}

void cw_jit_reset(CwJit *j) {
    if (j->image) cw_jit_cache_release(j->image);
    j->image = NULL;
    CwJitCtx *ctx = j->ctx;
    uint64_t active = ctx->reserved[0];
    if (active > j->mem_len) active = j->mem_len;
    if (active > 0) {
        memset(j->mem, 0, (size_t)active);
        mprotect(j->mem, (size_t)active, PROT_NONE);
    }
    ctx->reserved[0] = 0;
    memset(j->vm, 0, j->vm_words * sizeof(uint64_t));
    memset(ctx->args, 0, sizeof ctx->args);
    memset(ctx->results, 0, sizeof ctx->results);
    ctx->memlim = 0;
    ctx->entry_sp = 0;
}

int cw_jit_native(const CwJit *j, uint32_t func) {
    const CwJitImage *img = j->image;
    if (!img || func >= img->meta[CW_META_NFUNCS]) return 0;
    return (img->meta[CW_META_FLAGS(func)] & CW_FLAG_NATIVE) != 0;
}

static __attribute__((noinline)) uint32_t cw_jit_call_slow(
    CwJit *j, uint32_t func, const uint64_t *args, uint32_t nargs,
    uint64_t fuel, uint64_t *results, uint32_t *nresults) {
    uint64_t none = 0, out[8] = {0};
    uint8_t *mem = interp_memory(j->ctx);
    if (!mem) return 22u;
    uint32_t rc = clever_wasm_call(j->vm, j->vm_words, mem, j->mem_len, func, nargs ? args : &none, nargs,
                                   nargs, fuel ? fuel : UINT64_MAX, out, 8);
    if (rc == 24u) rc = resume_imports(j->ctx, mem, out);
    rc = publish_growth(j->ctx, rc);
    uint32_t nr = (uint32_t)j->vm[HDR_LAST_NRES];
    if (rc == 0) {
        if (nr > 8) nr = 8;
        memcpy(results, out, nr * sizeof(uint64_t));
        if (nresults) *nresults = nr;
    }
    return rc;
}

typedef uint32_t (*cw_trampoline_fn)(CwJitCtx *, void *);

static inline void arm_trap(CwTrapFrame *t, const CwJitImage *img, CwJitCtx *ctx) {
    uintptr_t code = (uintptr_t)img->code, mem = (uintptr_t)ctx->mem;
    uintptr_t end = code + (uintptr_t)img->meta[CW_META_WORDS] * 4u;
    uintptr_t exit_pc = code + (uintptr_t)img->meta[CW_META_TRAP_EXIT] * 4u;
    /* mmap can recycle both base addresses for a differently sized image. */
    if (t->code_lo != code || t->mem_lo != mem || t->code_hi != end || t->trap_exit != exit_pc) {
        t->code_lo = code;
        t->code_hi = end;
        t->trap_exit = exit_pc;
        t->mem_lo = mem;
        t->mem_hi = mem + CW_JIT_GUARD_BYTES;
    }
    t->active = 1;
}

static inline void copy_values(uint64_t *dst, const uint64_t *src, uint32_t n) {
#pragma clang loop unroll(full)
    for (unsigned i = 0; i < 8; ++i) {
        if (i >= n) break;
        dst[i] = src[i];
    }
}

static __attribute__((noinline)) uint32_t nested_call(CwJit *j, void *entry, const uint64_t *args,
                                                      uint32_t np, uint64_t *results, uint32_t nr) {
    CwTrapFrame prev = cw_tls_trap;
    CwJitCtx *ctx = j->ctx;
    CwJitCtx saved = *ctx;
    const CwJitImage *img = j->image;
    copy_values(ctx->args, args, np);
    arm_trap(&cw_tls_trap, img, ctx);
    cw_trampoline_fn tramp = (cw_trampoline_fn)(img->code + img->meta[CW_META_FAST_TRAMPOLINE]);
    uint32_t rc = tramp(ctx, entry);
    cw_tls_trap = prev;
    uint64_t out[8];
    memcpy(out, ctx->results, sizeof out);
    ctx->entry_sp = saved.entry_sp;
    memcpy(ctx->args, saved.args, sizeof ctx->args);
    memcpy(ctx->results, saved.results, sizeof ctx->results);
    /* Restore extra parameters, depth and value-stack base, retaining growth. */
    memcpy(ctx->reserved + 1, saved.reserved + 1, 26 * sizeof(uint64_t));
    if (!rc) copy_values(results, out, nr);
    return rc;
}

static inline int canonical(const uint64_t *args, uint32_t np, uint32_t mask) {
    for (unsigned k = 0; mask && k < np; ++k, mask >>= 1)
        if ((mask & 1) && args[k] >> 32) return 0;
    return 1;
}

static inline uint32_t enter(CwJit *j, void *entry, const uint64_t *args, uint32_t np,
                             uint64_t *results, uint32_t nr, uint32_t *nresults) {
    CwJitCtx *ctx = j->ctx;
    const CwJitImage *img = j->image;
    CwTrapFrame *t = &cw_tls_trap;
    uint32_t rc;
    if (__builtin_expect(t->active != 0, 0)) {
        rc = nested_call(j, entry, args, np, results, nr);
    } else {
        copy_values(ctx->args, args, np);
        arm_trap(t, img, ctx);
        cw_trampoline_fn tramp = (cw_trampoline_fn)(img->code + img->meta[CW_META_FAST_TRAMPOLINE]);
        rc = tramp(ctx, entry);
        t->active = 0;
        if (!rc) copy_values(results, ctx->results, nr);
    }
    if (!rc) {
        if (nresults) *nresults = nr;
        j->vm[HDR_LAST_NRES] = nr;
    }
    return rc;
}

int cw_jit_prepare(const CwJit *j, uint32_t func, CwJitFn *out) {
    if (!out || j->vm_words <= HDR_NUM_FUNCS || func >= j->vm[HDR_NUM_FUNCS]) return -1;
    uint64_t sig = j->vm[OFF_FUNCS + 2u * func + 1u];
    uint32_t np = (sig >> 16) & 0xffffu, nr = sig >> 48;
    *out = (CwJitFn){.func = func, .nparams = np, .nresults = nr};
    const CwJitImage *img = j->image;
    if (img && func < img->meta[CW_META_NFUNCS]) {
        uint32_t flags = img->meta[CW_META_FLAGS(func)];
        out->native = flags & CW_FLAG_NATIVE;
        out->i32_mask = flags >> 24;
        if (np <= 8 && nr <= 8 && np == ((flags >> 8) & 255) && nr == ((flags >> 16) & 255))
            out->entry = img->code + img->meta[CW_META_ENTRY(func)];
    }
    return 0;
}

uint32_t cw_jit_call_fn(CwJit *j, const CwJitFn *fn, const uint64_t *args, uint32_t nargs,
                        uint64_t *results, uint32_t *nresults) {
    if (fn->entry && nargs == fn->nparams && canonical(args, nargs, fn->i32_mask))
        return enter(j, fn->entry, args, nargs, results, fn->nresults, nresults);
    return cw_jit_call_slow(j, fn->func, args, nargs, 0, results, nresults);
}

uint32_t cw_jit_call(CwJit *j, uint32_t func, const uint64_t *args, uint32_t nargs,
                     uint64_t fuel, uint64_t *results, uint32_t *nresults) {
    CwJitFn fn;
    if (!fuel && j->image && cw_jit_prepare(j, func, &fn) == 0 && fn.entry &&
        nargs == fn.nparams && canonical(args, nargs, fn.i32_mask))
        return enter(j, fn.entry, args, nargs, results, fn.nresults, nresults);
    return cw_jit_call_slow(j, func, args, nargs, fuel, results, nresults);
}
