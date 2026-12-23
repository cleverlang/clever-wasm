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
#define HDR_MEM_EXT 29u /* MEM_EXT_LAYOUT (bit 0): multi-memory / memory64 slots partition `mem` */
#define CW_CTX_H_GROWX 17u /* JCTX_H_GROWX: h_growx */
#define HDR_MEM_MAX_PAGES 6u
#define HDR_START_FUNC 9u
#define HDR_LAST_NRES 13u
#define HDR_W3X 31u
#define VM_HOST_X86 0x36385F4E614E5657ull
#define CW_JIT_XARGS 1
#include "jit_host_imports.h"
#include "jit_host_fast_call.h"
#include "jit_host_stats.h"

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
    /* Translated Linux x86 execution may report a PROT_NONE guard fault
     * as MAPERR. Require both a JIT PC and an address in the inactive
     * portion of this instance's reserved linear memory in either case. */
    if (j && (info->si_code == SEGV_ACCERR || info->si_code == SEGV_MAPERR) &&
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
    /* Multi-memory / memory64: native code bounds-checks every access against its own memory's
     * slot, so all of `mem` stays read-write (the guard region still follows it). */
    if (ctx_vm(ctx)[HDR_MEM_EXT] & 1u) bytes = ctx->mem_len;
    return resize_mapping(ctx, bytes < ctx->mem_len ? bytes : ctx->mem_len) ? 22u : rc;
}

/* ---- exception handling (src/jit_eh.clvr): CwJitCtx.reserved[] slots shared with the code ---- */

#define CW_CTX_H_EH 3u       /* JCTX_H_EH: raise or catch through clever_wasm_eh_rt          */
#define CW_CTX_EH_PAYLOAD 5u /* JCTX_EH_PAYLOAD: nine words, the payload then a caught exnref */
#define CW_CTX_STACK_TOP 15u /* JCTX_STACK_TOP: entry_sp of the outermost entry while frames nest */
#define CW_CTX_EH_LIVE 16u   /* vm word counting live trampolines (modules with ref catches or a GC arena), else 0 */

/* Collect the exception store and GC arena below native frames: every word of the native stack (callee-saved
 * registers spilled first) up to the outermost entry, and of the context, may be a reference.
 * Nothing live is in xargs: every call overwrites them, so a callee has read its own by then. */
static __attribute__((noinline)) uint64_t eh_collect(CwJitCtx *ctx, uint64_t mode) {
    uintptr_t top = ctx->reserved[CW_CTX_STACK_TOP] ? ctx->reserved[CW_CTX_STACK_TOP] : ctx->entry_sp;
    uint64_t roots[8 + 8 + 9];
    memcpy(roots, ctx->args, sizeof ctx->args);
    memcpy(roots + 8, ctx->results, sizeof ctx->results);
    memcpy(roots + 16, ctx->reserved + CW_CTX_EH_PAYLOAD, 9 * sizeof(uint64_t));
    __asm__ volatile("" : : "r"(roots) : "memory");
    __builtin_unwind_init();
    uintptr_t lo;
    __asm__ volatile("mov %%rsp, %0" : "=r"(lo));
    if (!top || lo >= top || (lo & 7u)) return 0;
    return clever_wasm_eh_collect(ctx_vm(ctx), ctx->vm_words, (uint64_t *)lo, (top - lo) / 8u, mode);
}

static uint64_t h_eh(CwJitCtx *ctx, uint64_t kind, uint64_t arg) {
    uint64_t rc = clever_wasm_eh_rt(ctx_vm(ctx), ctx->vm_words, kind, arg, ctx->reserved + CW_CTX_EH_PAYLOAD, 9);
    /* A full store under native frames: collect conservatively and retry once. */
    if (rc == 15u && (kind & 255u) == 0u && eh_collect(ctx, 2))
        rc = clever_wasm_eh_rt(ctx_vm(ctx), ctx->vm_words, kind, arg, ctx->reserved + CW_CTX_EH_PAYLOAD, 9);
    return rc;
}

/* Native frames may hide references from the interpreter's collector: in a module with ref catches
 * or a GC arena, count live trampolines in the vm (W3X_JIT_ATTACHED), which the interpreter checks. */
static void eh_attached(CwJitCtx *ctx, uint64_t *vm, uint64_t vm_words, uint64_t on) {
    uint64_t none = 0;
    ctx->reserved[CW_CTX_EH_LIVE] = clever_wasm_eh_collect(vm, vm_words, &none, 0, on);
}

/* Interpret function f with a wide signature at the value-stack base fp: the wide half is there, the
 * other one in `args` or `out`. */
static uint32_t interp_wide(CwJitCtx *ctx, uint64_t *vm, uint8_t *mem, uint32_t f, uint64_t fp, uint64_t depth,
                            uint32_t np, uint32_t nr, const uint64_t *args, uint64_t *out) {
    if (fp > VM_VSTACK_CAP || np > VM_VSTACK_CAP - fp || nr > VM_VSTACK_CAP - fp) return 7u;
    uint64_t *at = vm + OFF_VSTACK + fp, *a = calloc((size_t)np + nr + 2u, sizeof *a);
    if (!a) return 22u;
    uint64_t *res = a + np + 1u;
    memcpy(a, wide_args(np) ? at : args, np * sizeof *a);
    uint32_t rc = clever_wasm_jit_x86_64_interp_call(vm, ctx->vm_words, mem, ctx->mem_len, f, a, np + 1u, np, (uint32_t)fp, (uint32_t)depth, res, nr + 1u);
    rc = finish_imports(ctx, ctx, vm, rc, res, nr);
    if (!rc) memcpy(wide_res(nr) ? at : out, res, nr * sizeof *res);
    free(a);
    return rc;
}

static uint32_t h_call(uint32_t f, uint64_t fp, uint64_t depth, CwJitCtx *ctx) {
    uint64_t *vm = ctx_vm(ctx);
    uint64_t sig = vm[OFF_FUNCS + 2u * f + 1u];
    uint32_t np = (uint32_t)((sig >> 16) & 0xFFFFu);
    if (f < vm[HDR_NUM_IMPORTED_FUNCS])
        return call_import(ctx, f, fp, depth, np, (uint32_t)(sig >> 48));
    if (resize_mapping(ctx, ctx->mem_len)) return 22u;
    uint64_t args[CW_JIT_MAX_PARAMS], res[8] = {0};
    uint32_t rc, nr = (uint32_t)(sig >> 48);
    memcpy(args, ctx->args, sizeof ctx->args);
    if (np > 8 && !wide_args(np)) memcpy(args + 8, ctx->xargs, (np - 8) * sizeof *args);
    if (wide_sig(np, nr)) rc = interp_wide(ctx, vm, ctx->mem, f, fp, depth, np, nr, args, res);
    else {
        rc = clever_wasm_jit_x86_64_interp_call(vm, ctx->vm_words, ctx->mem, ctx->mem_len, f, args, CW_JIT_MAX_PARAMS,
                                                np, (uint32_t)fp, (uint32_t)depth, res, 8);
        rc = finish_imports(ctx, ctx, vm, rc, res, 8);
    }
    uint64_t bytes = vm[HDR_MEM_PAGES] * WASM_PAGE;
    if (bytes > ctx->mem_len) bytes = ctx->mem_len;
    if (rc != 0) ctx->padding[0] = ctx->mem_len;
    else if (bytes > ctx->padding[0]) ctx->padding[0] = bytes;
    memcpy(ctx->results, res, sizeof res);
    return restore_guard(ctx, rc);
}

/* Wasm 3.0 gc / stack switching (jit/jit_w3_gc_host.h): a resume runs the interpreter on the
 * full reservation, then finishes its imports and restores the guard like h_call. */
static uint8_t *cw_gc_enter(CwJitCtx *ctx) { return resize_mapping(ctx, ctx->mem_len) ? NULL : ctx->mem; }

static uint32_t cw_gc_leave(CwJitCtx *ctx, uint8_t *mem, uint32_t rc, uint64_t *out, uint64_t n) {
    (void)mem;
    uint64_t *vm = ctx_vm(ctx);
    rc = finish_imports(ctx, ctx, vm, rc, out, n);
    uint64_t bytes = vm[HDR_MEM_PAGES] * WASM_PAGE;
    if (bytes > ctx->mem_len) bytes = ctx->mem_len;
    if (rc != 0) ctx->padding[0] = ctx->mem_len;
    else if (bytes > ctx->padding[0]) ctx->padding[0] = bytes;
    return restore_guard(ctx, rc);
}

#define CW_GC_FN(name) clever_wasm_jit_x86_64_##name
#include "jit_w3_gc_host.h"

static uint64_t h_grow(uint32_t delta, CwJitCtx *ctx) {
    uint64_t *vm = ctx_vm(ctx);
    uint64_t old_pages = vm[HDR_MEM_PAGES];
    uint64_t pages = old_pages + (uint64_t)delta;
    if (pages > vm[HDR_MEM_MAX_PAGES] || pages > ctx->mem_len / WASM_PAGE) return UINT32_MAX;
    uint64_t old_bytes = old_pages * WASM_PAGE;
    uint64_t new_bytes = pages * WASM_PAGE;
    if (resize_mapping(ctx, new_bytes)) return UINT32_MAX;
#ifdef MADV_HUGEPAGE
    /* Dynamically growing heaps (>= 2 MiB) benefit from 2 MiB THP on our 2 MiB-aligned region. */
    if (delta > 0 && new_bytes >= (2ull << 20)) {
        uintptr_t p_lo = ((uintptr_t)(ctx->mem + old_bytes)) & ~((uintptr_t)(2ull << 20) - 1u);
        if (p_lo < (uintptr_t)ctx->mem) p_lo = (uintptr_t)ctx->mem;
        uintptr_t p_hi = ((uintptr_t)(ctx->mem + new_bytes) + (2ull << 20) - 1u) & ~((uintptr_t)(2ull << 20) - 1u);
        if (p_hi > (uintptr_t)ctx->mem + ctx->mem_len) p_hi = (uintptr_t)ctx->mem + ctx->mem_len;
        if (p_hi > p_lo) (void)madvise((void *)p_lo, p_hi - p_lo, MADV_HUGEPAGE);
    }
#endif
    if (old_bytes >= ctx->padding[0]) {
#ifdef MADV_POPULATE_WRITE
        if (delta > 0u && delta <= 512u) {
            (void)madvise(ctx->mem + old_bytes, new_bytes - old_bytes, MADV_POPULATE_WRITE);
        }
#endif
        vm[HDR_MEM_PAGES] = pages;
        ctx->padding[0] = new_bytes;
        return old_pages;
    }
    uint64_t r = clever_wasm_jit_x86_64_mem_grow(vm, ctx->vm_words, ctx->mem, ctx->mem_len, delta);
    if (r != UINT32_MAX && new_bytes > ctx->padding[0]) ctx->padding[0] = new_bytes;
    return r;
}

/* memory.grow of memory k of a multi-memory / memory64 module (all of `mem` is read-write). */
static uint64_t h_growx(uint64_t delta, CwJitCtx *ctx, uint32_t k) {
    uint64_t r = clever_wasm_jit_x86_64_memx_grow(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, k, delta);
    ctx->padding[0] = ctx->mem_len;
    return r;
}

static uint32_t h_copy(uint32_t d, uint32_t s, uint32_t n, CwJitCtx *ctx) {
    uint64_t lim = ctx_vm(ctx)[HDR_MEM_PAGES] * WASM_PAGE;
    if (lim > ctx->mem_len) lim = ctx->mem_len;
    if ((uint64_t)d + n > lim || (uint64_t)s + n > lim) return 4u;
    if (n) memmove(ctx->mem + d, ctx->mem + s, n);
    return 0u;
}

static uint32_t h_fill(uint32_t d, uint32_t v, uint32_t n, CwJitCtx *ctx) {
    uint64_t lim = ctx_vm(ctx)[HDR_MEM_PAGES] * WASM_PAGE;
    if (lim > ctx->mem_len) lim = ctx->mem_len;
    if ((uint64_t)d + n > lim) return 4u;
    if (n) memset(ctx->mem + d, (uint8_t)v, n);
    return 0u;
}

/* ---- image ---- */

#include "jit_host_types.h"

int cw_jit_image_build(CwJitImage *img, const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words) {
    /* Match the ARM64 reservation for large modules. Untouched pages
       stay nonresident and the unused suffix is unmapped below. */
    size_t bytes = len >= (1u << 20) ? (1u << 27) : CW_JIT_DEFAULT_CODE_BYTES;
    void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) {
        img->status = 22u;
        return -1;
    }
    nohugepage(map, bytes);
    /* The compiler's tables for one function follow the module's: the longest function decides. */
    uint64_t most = 0;
    if (vm_words > OFF_FUNCS + 2u * (uint64_t)CW_JIT_MAX_FUNCS)
        for (uint32_t f = 0; f < vm[HDR_NUM_FUNCS] && f < CW_JIT_MAX_FUNCS; f++) {
            uint64_t range = vm[OFF_FUNCS + 2u * f], n = (range >> 32) - (range & 0xffffffffu);
            if (n > most) most = n;
        }
    if (most > CW_JIT_MAX_FN_INSNS) most = CW_JIT_MAX_FN_INSNS;
    const size_t work_words = CW_JIT_WORK_WORDS + (size_t)most * CW_JIT_TAIL_WORDS;
    const size_t work_bytes = work_words * sizeof(uint32_t);
    uint32_t *work = mmap(NULL, work_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (work == MAP_FAILED) {
        munmap(map, bytes);
        img->status = 22u;
        return -1;
    }
    nohugepage(work, work_bytes);
    fp_types(wasm, len, work + CW_JIT_TYPE_BASE, img->narrow);
    const char *regions = getenv("CW_JIT_REGIONS"); /* for tests */
    work[CW_JIT_REGION_TEST] = regions ? (uint32_t)strtoul(regions, NULL, 10) : 0u;
    work[CW_JIT_AVX512] = __builtin_cpu_supports("avx512f") && !getenv("CW_JIT_NO_AVX512");
    work[CW_JIT_AVX512VL] = work[CW_JIT_AVX512] && __builtin_cpu_supports("avx512vl") && __builtin_cpu_supports("avx512bw") &&
                            __builtin_cpu_supports("avx512dq") && !getenv("CW_JIT_NO_AVX512VL");
    uint32_t rc = clever_wasm_jit_x86_64_compile(wasm, len, vm, vm_words, (uint8_t *)map, bytes, img->meta,
                                                 CW_JIT_META_WORDS, work, work_words);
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
    /* Reserve 2 MiB-aligned 8 GiB guard region so dynamic heaps (>= 2 MiB) align
     * cleanly to 2 MiB transparent huge pages without random ASLR boundary straddling. */
    const size_t hp = 2ull << 20;
    uint8_t *raw = mmap(NULL, GUARD_BYTES + hp, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        munmap(block, block_bytes);
        return -1;
    }
    uintptr_t aligned = ((uintptr_t)raw + hp - 1u) & ~(uintptr_t)(hp - 1u);
    size_t lead = (size_t)(aligned - (uintptr_t)raw);
    if (lead) munmap(raw, lead);
    if (hp - lead) munmap((uint8_t *)aligned + GUARD_BYTES, hp - lead);
    uint8_t *mem = (uint8_t *)aligned;
    /* Keep non-THP by default for minimal Peak RSS (~5 MiB); h_grow enables 2 MiB THP
     * on the 2 MiB-aligned region only for heaps that dynamically grow past 2 MiB. */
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
    j->ctx->reserved[CW_CTX_H_EH] = (uintptr_t)h_eh;
    j->ctx->reserved[CW_CTX_H_GROWX] = (uintptr_t)h_growx;
    j->ctx->h_host_call = no_host_fn;
    j->ctx->reserved[CW_CTX_GC] = (uintptr_t)h_gc;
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
    if (j->vm[HDR_MEM_EXT] != 0) {
        /* A second (imported) memory or memory64 partitions all of `mem`: load normally. */
        memset(j->mem + lo, 0, (size_t)(hi - lo));
        return 0;
    }
    j->vm[HDR_MEM_PAGES] = pages;
    if (has_start) {
        j->vm[HDR_START_FUNC] = start_func;
        uint64_t none = 0;
        rc = clever_wasm_call(j->vm, j->vm_words, j->mem, j->mem_len, start_func,
                              &none, 0, 0, start_fuel, j->ctx->results, 8);
        rc = finish_imports(j->ctx, j->ctx, j->vm, rc, j->ctx->results, 8);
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
    j->vm[HDR_W3X] = VM_HOST_X86; /* the interpreter returns this host's NaNs: src/nan_ops.clvr */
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
        rc = finish_imports(j->ctx, j->ctx, j->vm, rc, j->ctx->results, 8);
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
    eh_attached(j->ctx, j->vm, j->vm_words, j->image != NULL);
    return rc;
}

uint32_t cw_jit_load(CwJit *j, const uint8_t *wasm, size_t len) {
    return load_impl(j, wasm, len, CW_JIT_DEFAULT_START_FUEL, 0);
}

uint32_t cw_jit_load_with_start_fuel(CwJit *j, const uint8_t *wasm, size_t len, uint64_t fuel) {
    return load_impl(j, wasm, len, fuel, 1);
}

/* ---- interpreter -> JIT re-entry bridge (src/vm_bridge.clvr, src/jit_eh.clvr) ---- */

#define CW_CTX_BRIDGE_BUDGET 20u /* JCTX_BRIDGE_BUDGET: stack budget a trampoline entry starts at */
#define CW_CTX_BRIDGE_CHARGE 21u /* JCTX_BRIDGE_CHARGE: its charge against the fast stack window   */
#define CW_CTX_BRIDGE_NEST 22u   /* bridge entries live on this stack                               */
#define CW_CTX_BRIDGE_OWNER 23u  /* the CwJit whose image the bridge enters                         */
#define CW_CTX_BRIDGE_TARGET 24u /* JCTX_BRIDGE_TARGET: the function the bridge thunk jumps to       */
#define CW_BRIDGE_MAX_NEST 32u   /* deeper alternations of interpreted and native frames interpret  */
#define CW_BRIDGE_SAVE 11u       /* BRIDGE_SAVE_WORDS                                               */

/* Let the interpreter call the attached image's native functions (CW_JIT_BRIDGE=0: never). */
static void bridge_mark(CwJit *j) {
    const CwJitImage *img = j->image;
    uint64_t *vm = j->vm;
    const char *env = getenv("CW_JIT_BRIDGE");
    j->ctx->reserved[CW_CTX_BRIDGE_OWNER] = (uintptr_t)j;
    if (!img || j->vm_words <= OFF_VSTACK || (env && *env == '0') || (j->mem_len & (WASM_PAGE - 1u))) return;
    uint32_t marked = 0, n = img->meta[CW_META_NFUNCS];
    for (uint64_t f = vm[HDR_NUM_IMPORTED_FUNCS]; f < n && f < vm[HDR_NUM_FUNCS]; f++) {
        uint32_t flags = img->meta[CW_META_FLAGS(f)];
        uint64_t sig = vm[OFF_FUNCS + 2u * f + 1u];
        uint32_t np = (sig >> 16) & 0xffffu, nr = (uint32_t)(sig >> 48);
        if ((flags & CW_FLAG_NATIVE) && (np & 255u) == ((flags >> 8) & 255u) && (nr & 255u) == ((flags >> 16) & 255u))
            marked += clever_wasm_bridge_mark(vm, j->vm_words, (uint32_t)f);
    }
    if (marked) clever_wasm_bridge_on(vm, j->vm_words, 1);
}

uint32_t cw_jit_compile(CwJit *j, const uint8_t *wasm, size_t len) {
    if (j->image) {
        clever_wasm_bridge_on(j->vm, j->vm_words, 0);
        eh_attached(j->ctx, j->vm, j->vm_words, 0);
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
    bridge_mark(j);
    eh_attached(j->ctx, j->vm, j->vm_words, 1);
    return 0;
}

void cw_jit_free(CwJit *j) {
    if (j->image) cw_jit_cache_release(j->image);
    if (j->block) munmap(j->block, j->block_bytes);
    if (j->mem) munmap(j->mem, GUARD_BYTES);
    memset(j, 0, sizeof *j);
}

void cw_jit_reset(CwJit *j) {
    j->ctx->reserved[CW_CTX_EH_LIVE] = 0;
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

static uint32_t call_slow(CwJit *j, uint32_t func, const uint64_t *args, uint32_t nargs,
                          uint64_t fuel, uint64_t *results, uint32_t *nresults) {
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
    /* Fuel meters interpreted instructions only: a metered call never enters native code. */
    uint32_t bridged = fuel ? clever_wasm_bridge_on(j->vm, j->vm_words, 0) : 0;
    uint32_t rc = clever_wasm_call(j->vm, j->vm_words, j->mem, j->mem_len, func, nargs ? args : &none, nargs,
                                   nargs, fuel ? fuel : UINT64_MAX, out, out_len);
    rc = restore_guard(j->ctx, finish_imports(j->ctx, j->ctx, j->vm, rc, out, out_len));
    if (bridged) clever_wasm_bridge_on(j->vm, j->vm_words, 1);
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

int cw_jit_prepare(const CwJit *j, uint32_t func, CwJitFn *out) {
    if (!out || j->vm_words <= HDR_NUM_FUNCS || func >= j->vm[HDR_NUM_FUNCS] ||
        OFF_FUNCS + 2ull * func + 1 >= j->vm_words) return -1;
    uint64_t sig = j->vm[OFF_FUNCS + 2u * func + 1u];
    uint32_t np = (sig >> 16) & 0xffffu, nr = sig >> 48;
    *out = (CwJitFn){.func = func, .nparams = np, .nresults = nr};
    const CwJitImage *img = j->image;
    if (img && func < img->meta[CW_META_NFUNCS]) {
        uint32_t flags = img->meta[CW_META_FLAGS(func)];
        out->native = flags & CW_FLAG_NATIVE;
        out->tramp = img->code + img->meta[CW_META_FAST_TRAMPOLINE];
        out->need_csr = (flags & 8u) != 0u;
        out->fp_results = (np > 1u || nr > 1u || (flags & 6u)) ? 1u : 0u;
        out->i32_mask = (flags >> 24) | img->narrow[sig & (CW_JIT_MAX_TYPES - 1u)];
        if ((np & 255) == ((flags >> 8) & 255) && (nr & 255) == ((flags >> 16) & 255))
            out->entry = img->code + img->meta[CW_META_ENTRY(func)];
        out->direct = j->mem_len & (WASM_PAGE - 1u) ? NULL : cw_pure_entry(flags, np, nr, out->entry);
    }
    return 0;
}

typedef uint32_t (*cw_fast_trampoline_fn)(CwJitCtx *, void *, uint64_t, uint32_t);

static __attribute__((noinline)) uint32_t run_tramp_charged(CwJitCtx *ctx, const CwJitImage *img, cw_fast_trampoline_fn tramp,
                                                            void *entry, uint64_t a0, uint32_t wide, uint64_t charge);

static inline uint32_t run_tramp(CwJitCtx *ctx, const CwJitImage *img, cw_fast_trampoline_fn tramp, void *entry, uint64_t a0, uint32_t wide) {
    uint64_t charge = cw_stack_enter(ctx, 0);
    if (__builtin_expect(charge != 0, 0)) return run_tramp_charged(ctx, img, tramp, entry, a0, wide, charge);
    uint64_t live = ctx->reserved[CW_CTX_EH_LIVE];
    if (__builtin_expect(!live, 1)) return tramp(ctx, entry, a0, wide);
    uint64_t *vm = ctx_vm(ctx);
    if (!vm[live]++) memset(ctx->results, 0, sizeof ctx->results);
    uint32_t rc = tramp(ctx, entry, a0, wide);
    /* References of a finished call are dead; later calls save and scan these words. */
    if (!--vm[live]) memset(ctx->args, 0, sizeof ctx->args);
    return rc;
}

/* An entry near the end of the stack: its fast window is smaller or empty. The trampoline opens the
 * whole window, so enter through the bridge thunk, which charges it. */
static uint32_t run_tramp_charged(CwJitCtx *ctx, const CwJitImage *img, cw_fast_trampoline_fn tramp, void *entry,
                                  uint64_t a0, uint32_t wide, uint64_t charge) {
    if (!img->meta[CW_META_BRIDGE]) return 6u;
    uint8_t *thunk = img->code + img->meta[CW_META_BRIDGE];
    uint64_t budget = ctx->reserved[CW_CTX_BRIDGE_BUDGET], before = ctx->reserved[CW_CTX_BRIDGE_CHARGE];
    uint64_t target = ctx->reserved[CW_CTX_BRIDGE_TARGET], live = ctx->reserved[CW_CTX_EH_LIVE], *vm = ctx_vm(ctx);
    if (entry != (void *)thunk) {
        ctx->reserved[CW_CTX_BRIDGE_BUDGET] = 0;
        ctx->reserved[CW_CTX_BRIDGE_CHARGE] = charge;
        ctx->reserved[CW_CTX_BRIDGE_TARGET] = (uint64_t)(uintptr_t)entry;
    } else if (before < charge) ctx->reserved[CW_CTX_BRIDGE_CHARGE] = charge;
    if (live && !vm[live]++) memset(ctx->results, 0, sizeof ctx->results);
    uint32_t rc = tramp(ctx, thunk, a0, wide);
    if (live && !--vm[live]) memset(ctx->args, 0, sizeof ctx->args);
    ctx->reserved[CW_CTX_BRIDGE_BUDGET] = budget;
    ctx->reserved[CW_CTX_BRIDGE_CHARGE] = before;
    ctx->reserved[CW_CTX_BRIDGE_TARGET] = target;
    return rc;
}

static __attribute__((noinline)) uint32_t
call_fn_wide(CwJit *j, const CwJitFn *fn, const uint64_t *args, uint32_t nargs,
             uint64_t *results, uint32_t *nresults) {
    uint32_t np = fn->nparams, nr = fn->nresults;
    for (uint64_t k = 0, mask = fn->i32_mask; mask && k < np; ++k, mask >>= 1)
        if ((mask & 1u) && (args[k] >> 32))
            return call_slow(j, fn->func, args, nargs, 0, results, nresults);
    CwJitCtx *ctx = j->ctx;
    /* A wide signature (wide_sig): the native function finds wide arguments at the base of the value
     * stack and leaves wide results there. An enclosing call may have frames in it. */
    if (wide_sig(np, nr) && (j->vm[HDR_HOST_FUNC] || np > VM_VSTACK_CAP || nr > VM_VSTACK_CAP))
        return call_slow(j, fn->func, args, nargs, 0, results, nresults);
    if (wide_args(np)) memcpy(j->vm + OFF_VSTACK, args, np * sizeof *args);
    uint32_t n0 = wide_args(np) ? 0u : np > 8u ? 8u : np;
    for (uint32_t k = 0; k < n0; k++) ctx->args[k] = args[k];
    if (__builtin_expect(np > 8u && !wide_args(np), 0))
        memcpy(ctx->xargs, args + 8, (np - 8u) * sizeof(uint64_t));
    if (__builtin_expect(ctx->reserved[0] != j->vm[HDR_MEM_PAGES] * WASM_PAGE &&
                         restore_guard(ctx, 0), 0))
        return 22u;
    cw_fast_trampoline_fn tramp = (cw_fast_trampoline_fn)fn->tramp;
    unsigned saved = fn->need_csr ? _mm_getcsr() : 0x1f80u;
    int restore_csr = __builtin_expect((saved & 0xFFC0u) != 0x1f80u, 0);
    if (restore_csr) _mm_setcsr(0x1f80u);
    const CwJit *outer = atomic_load_explicit(&running, memory_order_relaxed);
    atomic_store_explicit(&running, j, memory_order_release);
    uint32_t rc = run_tramp(ctx, j->image, tramp, fn->entry, 0, 1u);
    ctx->entry_sp = 0;
    atomic_store_explicit(&running, outer, memory_order_release);
    if (restore_csr) _mm_setcsr(saved);
    if (rc == 0) {
        if (results && wide_res(nr)) memcpy(results, j->vm + OFF_VSTACK, nr * sizeof *results);
        else if (results) for (uint32_t k = 0; k < nr; k++) results[k] = ctx->results[k];
        if (nresults) *nresults = nr;
        j->vm[HDR_LAST_NRES] = nr;
    }
    return rc;
}

static uint32_t call_prepared(CwJit *, const CwJitFn *, const uint64_t *, uint32_t, uint64_t *, uint32_t *);

/* The instance is already running native code below a host callback. A trap in that code
 * unwinds to the stack pointer in its context, and the callback still owns the argument and
 * result buffers, so put everything back on return. */
static __attribute__((noinline)) uint32_t nested_call(CwJit *j, const CwJitFn *fn, const uint64_t *args,
                                                      uint32_t nargs, uint64_t *results, uint32_t *nresults) {
    CwJitCtx *ctx = j->ctx;
    CwJitCtx saved = *ctx;
    uint64_t out[8] = {0}, *dst = fn->nresults <= 8u ? out : results;
    if (!ctx->reserved[CW_CTX_STACK_TOP]) ctx->reserved[CW_CTX_STACK_TOP] = saved.entry_sp;
    ctx->entry_sp = 0;
    CwJitFn inner = *fn;
    if (wide_sig(fn->nparams, fn->nresults)) inner.entry = NULL; /* interpreted: see call_fn_wide */
    uint32_t rc = call_prepared(j, &inner, args, nargs, dst, nresults);
    ctx->entry_sp = saved.entry_sp;
    ctx->reserved[CW_CTX_STACK_TOP] = saved.reserved[CW_CTX_STACK_TOP];
    memcpy(ctx->args, saved.args, sizeof ctx->args);
    memcpy(ctx->results, saved.results, sizeof ctx->results);
    memcpy(ctx->xargs, saved.xargs, sizeof ctx->xargs);
    if (!rc && results && dst == out) memcpy(results, out, fn->nresults * sizeof *out);
    return rc;
}

static __attribute__((noinline)) uint32_t call_prepared(CwJit *j, const CwJitFn *fn, const uint64_t *args,
                                                        uint32_t nargs, uint64_t *results, uint32_t *nresults) {
    uint32_t np = fn->nparams, nr = fn->nresults;
    /* The trampoline records its stack pointer. Zero means no native frame is live. */
    if (__builtin_expect(j->ctx->entry_sp != 0, 0)) return nested_call(j, fn, args, nargs, results, nresults);
    if (__builtin_expect(!fn->entry || nargs != np || (j->mem_len & (WASM_PAGE - 1u)), 0))
        return call_slow(j, fn->func, args, nargs, 0, results, nresults);
    if (__builtin_expect(fn->fp_results != 0u, 0))
        return call_fn_wide(j, fn, args, nargs, results, nresults);
    uint64_t a0 = 0;
    if (np) {
        a0 = args[0];
        if (__builtin_expect((fn->i32_mask & 1u) && (a0 >> 32), 0))
            return call_slow(j, fn->func, args, nargs, 0, results, nresults);
    }
    CwJitCtx *ctx = j->ctx;
    if (__builtin_expect(ctx->reserved[0] != j->vm[HDR_MEM_PAGES] * WASM_PAGE &&
                         restore_guard(ctx, 0), 0))
        return 22u;
    cw_fast_trampoline_fn tramp = (cw_fast_trampoline_fn)fn->tramp;
    unsigned saved = fn->need_csr ? _mm_getcsr() : 0x1f80u;
    int restore_csr = __builtin_expect((saved & 0xFFC0u) != 0x1f80u, 0);
    if (restore_csr) _mm_setcsr(0x1f80u);
    const CwJit *outer = atomic_load_explicit(&running, memory_order_relaxed);
    atomic_store_explicit(&running, j, memory_order_release);
    uint32_t rc = run_tramp(ctx, j->image, tramp, fn->entry, a0, 0u);
    ctx->entry_sp = 0;
    atomic_store_explicit(&running, outer, memory_order_release);
    if (restore_csr) _mm_setcsr(saved);
    if (__builtin_expect(rc == 0, 1)) {
        if (nr && results) results[0] = ctx->results[0];
        if (nresults) *nresults = nr;
        j->vm[HDR_LAST_NRES] = nr;
    }
    return rc;
}

uint32_t cw_jit_call_fn(CwJit *j, const CwJitFn *fn, const uint64_t *args, uint32_t nargs,
                        uint64_t *results, uint32_t *nresults) {
    if (!fn->direct || nargs != fn->nparams || !results || !cw_pure_ok(fn, args, nargs))
        return call_prepared(j, fn, args, nargs, results, nresults);
    /* A pure leaf always returns one value. It has no floating point and reads no MXCSR. */
    if (nresults) *nresults = 1;
    j->vm[HDR_LAST_NRES] = 1;
    results[0] = nargs == 1u ? cw_pure_enter1(fn->direct, args[0]) : cw_pure_many(fn, args, nargs);
    return 0;
}

uint32_t cw_jit_call(CwJit *j, uint32_t func, const uint64_t *args, uint32_t nargs,
                     uint64_t fuel, uint64_t *results, uint32_t *nresults) {
    CwJitFn fn;
    if (!fuel && j->image && cw_jit_prepare(j, func, &fn) == 0)
        return cw_jit_call_fn(j, &fn, args, nargs, results, nresults);
    return call_slow(j, func, args, nargs, fuel, results, nresults);
}

/* bridge_run's interpreter half. Its own frame: below native code the argument copy would be 512
 * bytes of old stack contents, which the collector scans. */
static __attribute__((noinline)) uint32_t bridge_interp(CwJitCtx *ctx, uint64_t *vm, uint32_t f, const uint64_t *args,
                                                        uint32_t np, uint32_t nr, uint32_t budget, uint64_t *res) {
    uint32_t prev = clever_wasm_bridge_on(vm, ctx->vm_words, 0);
    if (wide_sig(np, nr)) {
        uint32_t rc = interp_wide(ctx, vm, ctx->mem, f, budget >> CW_BUDGET_SHIFT, budget & CW_BUDGET_DEPTH, np, nr, args, res);
        clever_wasm_bridge_on(vm, ctx->vm_words, prev);
        return rc;
    }
    uint64_t a[CW_JIT_MAX_PARAMS] = {0};
    memcpy(a, args, np * sizeof *a);
    uint32_t rc = clever_wasm_jit_x86_64_interp_call(vm, ctx->vm_words, ctx->mem, ctx->mem_len, f, a, CW_JIT_MAX_PARAMS,
                                                     np, budget >> CW_BUDGET_SHIFT, budget & CW_BUDGET_DEPTH, res, 8);
    rc = finish_imports(ctx, ctx, vm, rc, res, 8);
    clever_wasm_bridge_on(vm, ctx->vm_words, prev);
    return rc;
}

/* Run function `f` for the bridge: natively at the interpreter's depth and value-stack base when it
 * has an entry and canonical arguments, else in the interpreter with the bridge off (also once
 * CW_BRIDGE_MAX_NEST alternations deep or near the end of this stack). The interpreter runs with the whole
 * reservation accessible, native code with its guard pages. */
static __attribute__((noinline)) uint32_t bridge_run(CwJitCtx *ctx, uint64_t *vm, uint32_t f, const uint64_t *args,
                                                     uint32_t np, uint32_t nr, uint64_t info, uint64_t *res) {
    CwJit *j = (CwJit *)(uintptr_t)ctx->reserved[CW_CTX_BRIDGE_OWNER];
    const CwJitImage *img = j && j->ctx == ctx ? j->image : NULL;
    uint32_t budget = (uint32_t)info, charge = (uint32_t)(info >> 32) & 0x7fffffffu, flags = 0;
    uint64_t sig = vm[OFF_FUNCS + 2u * f + 1u];
    uint8_t *entry = NULL;
    /* A wide half of the signature (wide_sig) stays in the value stack, where `args` points. */
    if (img && img->meta[CW_META_BRIDGE] && f < img->meta[CW_META_NFUNCS] &&
        ctx->reserved[CW_CTX_BRIDGE_NEST] < CW_BRIDGE_MAX_NEST && cw_stack_room(ctx)) {
        flags = img->meta[CW_META_FLAGS(f)];
        if ((flags & CW_FLAG_NATIVE) && (np & 255u) == ((flags >> 8) & 255u) && (nr & 255u) == ((flags >> 16) & 255u))
            entry = img->code + img->meta[CW_META_ENTRY(f)];
        for (uint64_t k = 0, mask = (flags >> 24) | img->narrow[sig & (CW_JIT_MAX_TYPES - 1u)];
             entry && !wide_args(np) && mask && k < np; ++k, mask >>= 1)
            if ((mask & 1u) && (args[k] >> 32)) entry = NULL;
    }
    if (entry) {
        if (restore_guard(ctx, 0)) return 22u;
        /* A host callback below may still read its arguments or write its results. Every caller has
         * consumed the overflow arguments before reaching the interpreter. */
        uint64_t entry_sp = ctx->entry_sp, sargs[8], sres[8], sreserved[25];
        memcpy(sargs, ctx->args, sizeof sargs);
        memcpy(sres, ctx->results, sizeof sres);
        memcpy(sreserved, ctx->reserved + 1, sizeof sreserved);
        for (uint32_t k = 0; k < np && !wide_args(np); k++) {
            if (k < 8u) ctx->args[k] = args[k];
            else ctx->xargs[k - 8u] = args[k];
        }
        ctx->reserved[CW_CTX_BRIDGE_BUDGET] = budget;
        ctx->reserved[CW_CTX_BRIDGE_CHARGE] = charge;
        ctx->reserved[CW_CTX_BRIDGE_NEST] = sreserved[CW_CTX_BRIDGE_NEST - 1u] + 1u;
        ctx->reserved[CW_CTX_BRIDGE_TARGET] = (uint64_t)(uintptr_t)entry;
        if (!ctx->reserved[CW_CTX_STACK_TOP]) ctx->reserved[CW_CTX_STACK_TOP] = entry_sp;
        cw_fast_trampoline_fn tramp = (cw_fast_trampoline_fn)(void *)(img->code + img->meta[CW_META_FAST_TRAMPOLINE]);
        unsigned csr = (flags & 8u) ? _mm_getcsr() : 0x1f80u;
        int restore_csr = (csr & 0xFFC0u) != 0x1f80u;
        if (restore_csr) _mm_setcsr(0x1f80u);
        const CwJit *outer = atomic_load_explicit(&running, memory_order_relaxed);
        atomic_store_explicit(&running, j, memory_order_release);
        /* The trampoline calls the bridge thunk, which sets the budget and jumps to `entry`. */
        uint32_t rc = run_tramp(ctx, img, tramp, img->code + img->meta[CW_META_BRIDGE], 0, 1u);
        atomic_store_explicit(&running, outer, memory_order_release);
        if (restore_csr) _mm_setcsr(csr);
        if (!rc && !wide_res(nr)) for (uint32_t k = 0; k < nr; k++) res[k] = ctx->results[k];
        ctx->entry_sp = entry_sp;
        memcpy(ctx->args, sargs, sizeof sargs);
        memcpy(ctx->results, sres, sizeof sres);
        memcpy(ctx->reserved + 1, sreserved, sizeof sreserved);
        if (ctx->reserved[0] > ctx->padding[0]) ctx->padding[0] = ctx->reserved[0];
        return resize_mapping(ctx, ctx->mem_len) ? 22u : rc;
    }
    return bridge_interp(ctx, vm, f, args, np, nr, budget, res);
}

static __attribute__((noinline)) uint32_t bridge_call(CwJitCtx *ctx, uint64_t *vm, uint8_t *mem, uint64_t *out,
                                                      uint64_t out_len) {
    uint64_t save[CW_BRIDGE_SAVE], res[8] = {0};
    uint32_t f = (uint32_t)(vm[HDR_HOST_FUNC] - 1u);
    uint64_t info = clever_wasm_bridge_enter(vm, ctx->vm_words, save, CW_BRIDGE_SAVE);
    if (!info) {
        vm[HDR_HOST_FUNC] = 0;
        return 22u;
    }
    uint64_t sig = vm[OFF_FUNCS + 2u * f + 1u];
    uint32_t np = (sig >> 16) & 0xffffu, nr = (uint32_t)(sig >> 48), base = (uint32_t)info >> CW_BUDGET_SHIFT;
    uint32_t rc = 22u;
    if (base + np <= VM_VSTACK_CAP && base + nr <= VM_VSTACK_CAP)
        rc = bridge_run(ctx, vm, f, vm + OFF_VSTACK + base, np, nr, info, res);
    if (!rc && !wide_res(nr)) memcpy(vm + OFF_VSTACK + base, res, nr * sizeof *res);
    rc = clever_wasm_bridge_leave(vm, ctx->vm_words, save, CW_BRIDGE_SAVE, rc);
    if (rc) {
        vm[HDR_HOST_FUNC] = 0;
        return rc;
    }
    return clever_wasm_resume_host(vm, ctx->vm_words, mem, ctx->mem_len, out, out_len);
}
