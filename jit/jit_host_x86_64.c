/* clever-wasm x86_64 JIT host runtime: strict W^X mmap image, entry, and exact runtime thunks. */
#define _GNU_SOURCE
#include "x86_64_jit.h"
#include "cw_interp.h"     /* clever header src/api.clvr            (verified interpreter) */
#include "cw_jit_x86_64.h" /* clever header src/jit_x86_64_api.clvr (verified x86_64 JIT)  */

#include <limits.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/mman.h>
#include <signal.h>
#include <ucontext.h>
#include <pthread.h>
#include <stdatomic.h>
#include <xmmintrin.h>

#if !defined(__x86_64__)
#error "The clever-wasm x86_64 JIT host requires x86_64"
#endif

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

#define WASM_PAGE 65536u
#define HDR_NUM_FUNCS 2u
#define HDR_MEM_PAGES 5u
#define HDR_MEM_MAX_PAGES 6u
#define HDR_START_FUNC 9u
#define HDR_LAST_NRES 13u
#define CW_JIT_XARGS 1
#include "jit_host_imports.h"

static uint64_t *ctx_vm(CwJitCtx *ctx) { return (uint64_t *)(void *)ctx + CW_JIT_CTX_WORDS; }

#define CW_JIT_DEFAULT_START_FUEL 1000000000ull
#define GUARD_BYTES ((8ull << 30) + WASM_PAGE)

static void nohugepage(void *p, size_t n) {
#ifdef MADV_NOHUGEPAGE
    if (p && p != MAP_FAILED && n > 0) (void)madvise(p, n, MADV_NOHUGEPAGE);
#else
    (void)p;
    (void)n;
#endif
}

static size_t page_size(void) {
    long p = sysconf(_SC_PAGESIZE);
    return p > 0 ? (size_t)p : 4096u;
}

static pthread_once_t once = PTHREAD_ONCE_INIT;
static struct sigaction previous;
static int install_error;
static _Thread_local _Atomic(const CwJit *) running;

static void guard_fault(int sig, siginfo_t *info, void *context) {
    const CwJit *j = atomic_load_explicit(&running, memory_order_acquire);
    ucontext_t *uc = context;
    greg_t *regs = uc->uc_mcontext.gregs;
    if (j && info->si_code == SEGV_ACCERR &&
        (uintptr_t)regs[REG_RIP] - (uintptr_t)j->image->code < j->image->meta[CW_META_BYTES] &&
        (uintptr_t)info->si_addr - (uintptr_t)j->mem < GUARD_BYTES &&
        (uintptr_t)info->si_addr - (uintptr_t)j->mem >= j->ctx->reserved[0]) {
        regs[REG_RAX] = 4;
        regs[REG_RIP] = (greg_t)(j->image->code + j->image->meta[CW_META_TRAP_EXIT]);
        return;
    }
    if (previous.sa_handler == SIG_DFL || previous.sa_handler == SIG_IGN) {
        signal(sig, SIG_DFL);
        raise(sig);
    } else if (previous.sa_flags & SA_SIGINFO) {
        previous.sa_sigaction(sig, info, context);
    } else {
        previous.sa_handler(sig);
    }
}

static void install_guard(void) {
    struct sigaction sa = {0};
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = guard_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    install_error = sigaction(SIGSEGV, &sa, &previous);
}

/* Only the checked interpreter may temporarily access the full reservation.
 * A failed protection change must never return to unchecked native loads. */
static int resize_mapping(CwJitCtx *ctx, uint64_t bytes) {
    uint64_t old = ctx->reserved[0];
    if (old == bytes) return 0;
    if (bytes > old) {
        if (mprotect(ctx->mem + old, bytes - old, PROT_READ | PROT_WRITE)) return -1;
    } else if (mprotect(ctx->mem + bytes, old - bytes, PROT_NONE)) return -1;
    ctx->reserved[0] = bytes;
    ctx->memlim = (int64_t)bytes - 8;
    return 0;
}

static uint32_t restore_guard(CwJitCtx *ctx, uint32_t rc) {
    uint64_t bytes = ctx_vm(ctx)[HDR_MEM_PAGES] * WASM_PAGE;
    return resize_mapping(ctx, bytes < ctx->mem_len ? bytes : ctx->mem_len) ? 22u : rc;
}

static uint32_t h_call(uint32_t f, uint64_t fp, uint64_t depth, CwJitCtx *ctx) {
    uint64_t *vm = ctx_vm(ctx);
    uint64_t sig = vm[OFF_FUNCS + 2u * f + 1u];
    uint32_t np = (uint32_t)((sig >> 16) & 0xFFFFu);
    if (f < vm[HDR_NUM_IMPORTED_FUNCS])
        return call_import(ctx, f, fp, depth, np, (uint32_t)(sig >> 48));
    if (np > 32 || resize_mapping(ctx, ctx->mem_len)) return 22u;
    uint64_t args[32], res[8] = {0};
    memcpy(args, ctx->args, sizeof ctx->args);
    if (np > 8) memcpy(args + 8, &ctx->reserved[1], (np - 8) * sizeof *args);
    uint32_t rc = clever_wasm_jit_x86_64_interp_call(vm, ctx->vm_words, ctx->mem, ctx->mem_len, f, args, 32,
                                                     np, (uint32_t)fp, (uint32_t)depth, res, 8);
    rc = finish_imports(ctx, vm, rc, res, 8);
    uint64_t bytes = vm[HDR_MEM_PAGES] * WASM_PAGE;
    if (bytes > ctx->mem_len) bytes = ctx->mem_len;
    if (rc != 0) ctx->padding[0] = ctx->mem_len;
    else if (bytes > ctx->padding[0]) ctx->padding[0] = bytes;
    memcpy(ctx->results, res, sizeof res);
    return restore_guard(ctx, rc);
}

static uint64_t h_grow(uint32_t delta, CwJitCtx *ctx) {
    uint64_t *vm = ctx_vm(ctx);
    uint64_t old_pages = vm[HDR_MEM_PAGES];
    uint64_t pages = old_pages + (uint64_t)delta;
    if (pages > vm[HDR_MEM_MAX_PAGES] || pages > ctx->mem_len / WASM_PAGE) return UINT32_MAX;
    uint64_t old_bytes = old_pages * WASM_PAGE;
    uint64_t new_bytes = pages * WASM_PAGE;
    if (resize_mapping(ctx, new_bytes)) return UINT32_MAX;
    if (old_bytes >= ctx->padding[0]) {
        vm[HDR_MEM_PAGES] = pages;
        ctx->padding[0] = new_bytes;
        return old_pages;
    }
    uint64_t r = clever_wasm_jit_x86_64_mem_grow(vm, ctx->vm_words, ctx->mem, ctx->mem_len, delta);
    if (r != UINT32_MAX && new_bytes > ctx->padding[0]) ctx->padding[0] = new_bytes;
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
    nohugepage(map, bytes);
    const size_t work_bytes = CW_JIT_WORK_WORDS * sizeof(uint32_t);
    uint32_t *work = mmap(NULL, work_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (work == MAP_FAILED) {
        munmap(map, bytes);
        img->status = 22u;
        return -1;
    }
    nohugepage(work, work_bytes);
    uint32_t rc = clever_wasm_jit_x86_64_compile(wasm, len, vm, vm_words, (uint8_t *)map, bytes, img->meta,
                                                 CW_JIT_META_WORDS, work, CW_JIT_WORK_WORDS);
    if (!rc) memcpy(img->narrow_args, work, img->meta[CW_META_NFUNCS] * sizeof *work);
    munmap(work, work_bytes);
    img->status = rc;
    if (rc != 0) {
        munmap(map, bytes);
        return -1;
    }
    size_t page = page_size();
    size_t used = img->meta[CW_META_BYTES];
    size_t keep = used ? ((used + page - 1u) & ~(page - 1u)) : page;
    if (keep > bytes) keep = bytes;
    if (keep < bytes) munmap((char *)map + keep, bytes - keep);
    if (mprotect(map, keep, PROT_READ | PROT_EXEC) != 0) {
        munmap(map, keep);
        img->status = 22u;
        return -1;
    }
    img->code = (uint8_t *)map;
    img->code_bytes = keep;
    return 0;
}

void cw_jit_image_free(CwJitImage *img) {
    if (img->code) munmap(img->code, img->code_bytes);
    img->code = NULL;
}

/* ---- instances ---- */

int cw_jit_init(CwJit *j, uint64_t vm_words, uint64_t mem_len) {
    memset(j, 0, sizeof *j);
    if (vm_words < HDR_LAST_NRES + 1u || vm_words > SIZE_MAX / sizeof(uint64_t) - CW_JIT_CTX_WORDS ||
        mem_len > (1ull << 32) || pthread_once(&once, install_guard) || install_error) return -1;
    size_t block_bytes = (CW_JIT_CTX_WORDS + vm_words) * sizeof(uint64_t);
    void *block = mmap(NULL, block_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (block == MAP_FAILED) return -1;
    nohugepage(block, block_bytes);
    uint8_t *mem = mmap(NULL, GUARD_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        munmap(block, block_bytes);
        return -1;
    }
    nohugepage(mem, GUARD_BYTES);
    j->block = block;
    j->block_bytes = block_bytes;
    j->fresh = 1;
    j->ctx = (CwJitCtx *)block;
    j->vm = (uint64_t *)block + CW_JIT_CTX_WORDS;
    j->vm_words = vm_words;
    j->mem = mem;
    j->mem_len = mem_len;
    j->ctx->memlim = -8;
    j->ctx->mem = mem;
    j->ctx->mem_len = mem_len;
    j->ctx->vm_words = vm_words;
    j->ctx->h_call = (void *)h_call;
    j->ctx->h_grow = (void *)h_grow;
    j->ctx->h_copy = (void *)h_copy;
    j->ctx->h_fill = (void *)h_fill;
    return 0;
}

static int read_uleb(const uint8_t **p, const uint8_t *end, uint32_t *out) {
    uint32_t n = 0;
    for (unsigned shift = 0; shift <= 28 && *p < end; shift += 7) {
        unsigned b = *(*p)++;
        if (shift == 28 && b > 15) return 0;
        n |= (b & 127u) << shift;
        if (!(b & 128u)) {
            *out = n;
            return 1;
        }
    }
    return 0;
}

static void put_padded(uint8_t *dst, size_t width, uint32_t n) {
    for (size_t i = 0; i < width; ++i, n >>= 7)
        dst[i] = (n & 127u) | (i + 1 < width ? 128u : 0);
}

static int data_window(const uint8_t *wasm, const uint8_t *p, const uint8_t *end,
                       uint64_t limit, uint64_t *lo, uint64_t *hi, uint8_t *copy) {
    uint32_t count;
    if (!read_uleb(&p, end, &count)) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t flags, index, off, size;
        if (!read_uleb(&p, end, &flags) || flags > 2) return 0;
        if (flags == 2 && (!read_uleb(&p, end, &index) || index)) return 0;
        if (flags != 1) {
            if (p == end || *p++ != 0x41) return 0;
            const uint8_t *start = p;
            if (!read_uleb(&p, end, &off) || (p[-1] & 64) || off > INT32_MAX) return 0;
            if (copy) put_padded(copy + (start - wasm), p - start, off - (uint32_t)*lo);
            if (p == end || *p++ != 0x0b) return 0;
        }
        if (!read_uleb(&p, end, &size) || size > (size_t)(end - p)) return 0;
        if (flags != 1) {
            uint64_t top = (uint64_t)off + size;
            if (top > limit) return 0;
            if (off < *lo) *lo = off;
            if (top > *hi) *hi = top;
        }
        p += size;
    }
    return p == end;
}

/* On a fresh anonymous mapping, pages outside active data segments are already
 * zero. Give the verified loader a page-aligned view of the active data window
 * (also deferring any start function to run afterward on the full zero-backed
 * memory with start_fuel) so untouched initial pages never fault into RSS. */
static int load_zero_backed(CwJit *j, const uint8_t *wasm, size_t len, uint64_t start_fuel,
                            uint32_t *out_rc) {
    if (!j->fresh || len < 8 || j->mem_len <= WASM_PAGE) return 0;
    const uint8_t *p = wasm + 8, *end = wasm + len, *minimum = NULL, *after = NULL;
    const uint8_t *data = NULL, *data_end = NULL;
    size_t start_id_off = 0, start_pay_off = 0;
    uint32_t pages = 0, start_func = 0;
    int has_start = 0;
    while (p < end) {
        const uint8_t *id_ptr = p;
        unsigned id = *p++;
        uint32_t size;
        if (!read_uleb(&p, end, &size) || size > (size_t)(end - p)) return 0;
        const uint8_t *next = p + size;
        if (id == 5) {
            uint32_t count;
            if (!read_uleb(&p, next, &count) || count != 1 || p == next || *p++ > 1) return 0;
            minimum = p;
            if (!read_uleb(&p, next, &pages) || (uint64_t)pages * WASM_PAGE > j->mem_len) return 0;
            after = p;
        } else if (id == 8) {
            if (has_start || size == 0) return 0;
            const uint8_t *sp = p;
            if (!read_uleb(&sp, next, &start_func) || sp != next) return 0;
            start_id_off = (size_t)(id_ptr - wasm);
            start_pay_off = (size_t)(p - wasm);
            has_start = 1;
        } else if (id == 11) {
            data = p;
            data_end = next;
        }
        p = next;
    }
    uint64_t limit = (uint64_t)pages * WASM_PAGE, lo = limit, hi = 0;
    if (!minimum || limit <= WASM_PAGE) return 0;
    if (data && !data_window(wasm, data, data_end, limit, &lo, &hi, NULL)) return 0;
    if (!hi) lo = 0;
    lo -= lo % WASM_PAGE;
    hi = (hi + WASM_PAGE - 1) / WASM_PAGE * WASM_PAGE;
    if (limit - (hi - lo) <= len || clever_wasm_validate(wasm, len)) return 0;

    uint8_t *copy = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (copy == MAP_FAILED) return 0;
    nohugepage(copy, len);
    memcpy(copy, wasm, len);
    put_padded(copy + (minimum - wasm), after - minimum, (uint32_t)((hi - lo) / WASM_PAGE));
    if (has_start) {
        copy[start_id_off] = 0;
        copy[start_pay_off] = 0;
    }
    if (data && !data_window(wasm, data, data_end, limit, &lo, &hi, copy)) {
        munmap(copy, len);
        return 0;
    }
    uint32_t rc = clever_wasm_load(copy, len, j->vm, j->vm_words, j->mem + lo, hi - lo);
    munmap(copy, len);
    if (rc) {
        *out_rc = rc;
        return 1;
    }
    j->vm[HDR_MEM_PAGES] = pages;
    if (has_start) {
        j->vm[HDR_START_FUNC] = start_func;
        uint64_t none = 0;
        rc = clever_wasm_call(j->vm, j->vm_words, j->mem, j->mem_len, start_func,
                              &none, 0, 0, start_fuel, j->ctx->results, 8);
        rc = finish_imports(j->ctx, j->vm, rc, j->ctx->results, 8);
        j->init_begin = 0;
        j->init_end = rc == 0 ? j->vm[HDR_MEM_PAGES] * WASM_PAGE : 0;
    } else {
        j->init_begin = lo;
        j->init_end = hi;
    }
    *out_rc = rc;
    return 1;
}

static uint32_t load_impl(CwJit *j, const uint8_t *wasm, size_t len, uint64_t start_fuel, int custom_fuel) {
    if (resize_mapping(j->ctx, j->mem_len)) return 22u;
    uint32_t rc = 0;
    int sparse = load_zero_backed(j, wasm, len, start_fuel, &rc);
    j->fresh = 0;
    if (!sparse) {
        if (custom_fuel) {
            uint64_t info[3];
            rc = clever_wasm_jit_x86_64_start_section(wasm, len, info, 3);
            if (!rc && info[0]) {
                uint8_t *copy = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
                if (copy == MAP_FAILED) return restore_guard(j->ctx, 22u);
                nohugepage(copy, len);
                memcpy(copy, wasm, len);
                copy[info[0]] = 0;
                copy[info[1]] = 0;
                rc = clever_wasm_load(copy, len, j->vm, j->vm_words, j->mem, j->mem_len);
                munmap(copy, len);
                if (!rc) {
                    j->vm[HDR_START_FUNC] = info[2];
                    uint64_t none = 0;
                    rc = clever_wasm_call(j->vm, j->vm_words, j->mem, j->mem_len, (uint32_t)info[2],
                                          &none, 0, 0, start_fuel, j->ctx->results, 8);
                }
            } else if (!rc) {
                rc = clever_wasm_load(wasm, len, j->vm, j->vm_words, j->mem, j->mem_len);
            }
        } else {
            rc = clever_wasm_load(wasm, len, j->vm, j->vm_words, j->mem, j->mem_len);
        }
        rc = finish_imports(j->ctx, j->vm, rc, j->ctx->results, 8);
    }
    rc = restore_guard(j->ctx, rc);
    uint64_t active = (rc == 0) ? j->ctx->reserved[0] : 0;
    if (!sparse) {
        j->init_begin = 0;
        j->init_end = active;
    } else if (j->init_end > active) {
        j->init_end = active;
    }
    if (rc != 0) j->ctx->padding[0] = j->mem_len;
    else if (active > j->ctx->padding[0]) j->ctx->padding[0] = active;
    return rc;
}

uint32_t cw_jit_load(CwJit *j, const uint8_t *wasm, size_t len) {
    return load_impl(j, wasm, len, CW_JIT_DEFAULT_START_FUEL, 0);
}

uint32_t cw_jit_load_with_start_fuel(CwJit *j, const uint8_t *wasm, size_t len, uint64_t fuel) {
    return load_impl(j, wasm, len, fuel, 1);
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
    if (j->block) munmap(j->block, j->block_bytes);
    if (j->mem) munmap(j->mem, GUARD_BYTES);
    memset(j, 0, sizeof *j);
}

void cw_jit_reset(CwJit *j) {
    if (j->image) cw_jit_cache_release(j->image);
    j->image = NULL;
    uint64_t dirty = j->ctx->reserved[0];
    if (j->ctx->padding[0] > dirty) dirty = j->ctx->padding[0];
    if (dirty > j->mem_len) dirty = j->mem_len;
    if (dirty) {
        if (madvise(j->mem, dirty, MADV_DONTNEED) == 0) {
            j->ctx->padding[0] = 0;
            j->fresh = 1;
        } else {
            if (j->ctx->reserved[0]) memset(j->mem, 0, j->ctx->reserved[0]);
            j->ctx->padding[0] = j->mem_len;
            j->fresh = 0;
        }
        resize_mapping(j->ctx, 0);
    } else {
        j->ctx->padding[0] = 0;
        j->fresh = 1;
    }
    j->init_begin = j->init_end = 0;
    /* Keep the context page. Discard the remainder without faulting in unused pages. */
    size_t page = page_size();
    size_t bytes = j->block_bytes;
    size_t prefix = bytes < page ? bytes : page;
    memset(j->vm, 0, prefix - CW_JIT_CTX_WORDS * sizeof(uint64_t));
    if (bytes > page) {
        void *tail = (char *)j->block + page;
#ifdef __APPLE__
        /* FREE_REUSABLE alone permits stale reads until reclamation. Remap for zero-fill. */
        madvise(tail, bytes - page, MADV_FREE_REUSABLE);
        if (mmap(tail, bytes - page, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED)
#else
        if (madvise(tail, bytes - page, MADV_DONTNEED))
#endif
            memset(tail, 0, bytes - page);
    }
    CwJitCtx *ctx = j->ctx;
    memset(ctx->args, 0, sizeof ctx->args);
    memset(ctx->results, 0, sizeof ctx->results);
    ctx->memlim = (int64_t)ctx->reserved[0] - 8;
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
    if (img && !(j->mem_len % WASM_PAGE) && fuel == 0 && func < img->meta[CW_META_NFUNCS]) {
        uint32_t flags = img->meta[CW_META_FLAGS(func)];
        uint32_t np = (flags >> 8) & 0xFFu, nr = (flags >> 16) & 0xFFu, mask = img->narrow_args[func];
        uint64_t sig = j->vm[OFF_FUNCS + 2u * func + 1u];
        int ok = np == nargs && np <= 32 && nr <= 8 &&
                 np == ((sig >> 16) & 0xffffu) && nr == (sig >> 48);
        for (uint32_t k = 0; ok && k < np; k++)
            if (((mask >> k) & 1u) && (args[k] >> 32) != 0) ok = 0;
        if (ok) {
            CwJitCtx *ctx = j->ctx;
            memset(ctx->args, 0, sizeof ctx->args);
            if (np) memcpy(ctx->args, args, (np > 8 ? 8 : np) * sizeof(uint64_t));
            if (np > 8) memcpy(&ctx->reserved[1], args + 8, (np - 8) * sizeof(uint64_t));
            if (restore_guard(ctx, 0)) return 22u;
            cw_trampoline_fn tramp = (cw_trampoline_fn)(void *)img->code;
            unsigned saved = _mm_getcsr();
            _mm_setcsr(0x1f80);
            const CwJit *outer = atomic_load_explicit(&running, memory_order_relaxed);
            atomic_store_explicit(&running, j, memory_order_release);
            uint32_t rc = tramp(ctx, func);
            atomic_store_explicit(&running, outer, memory_order_release);
            _mm_setcsr(saved);
            if (rc == 0) {
                if (nr) memcpy(results, ctx->results, nr * sizeof(uint64_t));
                if (nresults) *nresults = nr;
                j->vm[HDR_LAST_NRES] = nr;
            }
            return rc;
        }
    }
    uint64_t none = 0;
    uint64_t out_small[8] = {0};
    if (resize_mapping(j->ctx, j->mem_len)) return 22u;
    uint32_t expected_nr = 0;
    if (j->vm_words > OFF_FUNCS + 2u * (uint64_t)func + 1u && func < j->vm[HDR_NUM_FUNCS]) {
        expected_nr = (uint32_t)(j->vm[OFF_FUNCS + 2u * (uint64_t)func + 1u] >> 48);
    }
    uint64_t *out = out_small;
    uint64_t out_len = 8;
    if (expected_nr > 8u) {
        if (results) {
            out = results;
            out_len = expected_nr;
        } else {
            out = &none;
            out_len = 0;
        }
    }
    uint32_t rc = clever_wasm_call(j->vm, j->vm_words, j->mem, j->mem_len, func, nargs ? args : &none, nargs,
                                   nargs, fuel ? fuel : UINT64_MAX, out, out_len);
    rc = restore_guard(j->ctx, finish_imports(j->ctx, j->vm, rc, out, out_len));
    if (rc != 0) j->ctx->padding[0] = j->mem_len;
    else if (j->ctx->reserved[0] > j->ctx->padding[0]) j->ctx->padding[0] = j->ctx->reserved[0];
    uint32_t nr = (uint32_t)j->vm[HDR_LAST_NRES];
    if (rc == 0) {
        if (results && out != results && nr > 0) {
            uint32_t copy_n = nr <= out_len ? nr : (uint32_t)out_len;
            memcpy(results, out, copy_n * sizeof(uint64_t));
        }
        if (nresults) *nresults = nr;
    }
    return rc;
}
