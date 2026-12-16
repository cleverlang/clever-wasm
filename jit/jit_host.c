/* clever-wasm ARM64 JIT host runtime: W^X image, entry, and exact runtime thunks.
 *
 * Hosts:
 *   Apple Silicon macOS     MAP_JIT image toggled per thread with pthread_jit_write_protect_np,
 *                           mach_vm_remap interpreter alias, SIGSEGV/SIGBUS guard traps.
 *   Linux / Android AArch64 strict W^X image (PROT_READ|PROT_WRITE while compiling, then
 *                           PROT_READ|PROT_EXEC; no RWX page ever exists), memfd-backed linear
 *                           memory with a second writable interpreter view, SIGSEGV guard traps
 *                           chained to any previously installed handler (debuggerd on Android). */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "arm64_jit.h"
#include "cw_interp.h" /* clever header src/api.clvr     (verified interpreter) */
#include "cw_jit.h"    /* clever header src/jit_api.clvr (verified ARM64 JIT)  */

#if defined(__APPLE__) && defined(__aarch64__)
#define CW_HOST_DARWIN 1
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#elif defined(__linux__) && defined(__aarch64__) /* glibc, musl and Android Bionic */
#define CW_HOST_LINUX 1
#include <sys/syscall.h>
#else
#error "The clever-wasm ARM64 JIT host requires Apple Silicon macOS or Linux/Android AArch64"
#endif

#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>

#if defined(__clang__)
#define CW_UNROLL_FULL _Pragma("clang loop unroll(full)")
#else
#define CW_UNROLL_FULL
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

/* Faulting PC and x0 in the signal frame (x28 = CwJitCtx, x27 = linear memory base). */
#if CW_HOST_DARWIN
#define CW_UC_PC(uc) ((uc)->uc_mcontext->__ss.__pc)
#define CW_UC_X(uc, n) ((uc)->uc_mcontext->__ss.__x[n])
#else
#define CW_UC_PC(uc) ((uc)->uc_mcontext.pc)
#define CW_UC_X(uc, n) ((uc)->uc_mcontext.regs[n])
static struct sigaction cw_prev_segv;
#endif

static void cw_segv_handler(int sig, siginfo_t *si, void *uctx) {
    if (cw_tls_trap.active) {
        ucontext_t *uc = (ucontext_t *)uctx;
        uintptr_t pc = (uintptr_t)CW_UC_PC(uc);
        uintptr_t addr = (uintptr_t)si->si_addr;
        if (pc >= cw_tls_trap.code_lo && pc < cw_tls_trap.code_hi &&
            addr >= cw_tls_trap.mem_lo && addr < cw_tls_trap.mem_hi) {
            CW_UC_X(uc, 0) = 4ull; /* TRAP_MEM_OOB */
            CW_UC_PC(uc) = cw_tls_trap.trap_exit;
            return;
        }
    }
#if CW_HOST_LINUX
    /* Not a JIT guard fault: hand it to whoever owned SIGSEGV before us. */
    if (cw_prev_segv.sa_flags & SA_SIGINFO) {
        if (cw_prev_segv.sa_sigaction) {
            cw_prev_segv.sa_sigaction(sig, si, uctx);
            return;
        }
    } else if (cw_prev_segv.sa_handler != SIG_DFL && cw_prev_segv.sa_handler != SIG_IGN) {
        cw_prev_segv.sa_handler(sig);
        return;
    }
#endif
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
    sigemptyset(&sa.sa_mask);
#if CW_HOST_DARWIN
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
#else
    /* PROT_NONE guard pages raise SIGSEGV (SEGV_ACCERR) on Linux. SA_ONSTACK lets a host
     * that runs JIT code on small fiber stacks provide a sigaltstack. */
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, &cw_prev_segv);
#endif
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
#if CW_HOST_LINUX
    return ctx->interp_mem; /* second MAP_SHARED view of the memfd, mapped by cw_jit_init */
#else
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
#endif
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

static __attribute__((noinline)) uint32_t resume_imports(CwJitCtx *ctx, uint8_t *mem,
                                                         uint64_t *res, uint64_t res_len) {
    CwJitCtx view = *ctx;
    view.mem = mem;
    view.host_ud = ctx;
    view.h_host_call = interp_host;
    return finish_imports(&view, ctx_vm(ctx), 24u, res, res_len);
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
    if (rc == 24u) rc = resume_imports(ctx, mem, res, 8);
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

/* The verified compile entry validates the complete module. This bounded scan
 * only supplies optional register-class hints indexed by canonical type ID. */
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

static void fp_types(const uint8_t *wasm, size_t len, uint32_t *types) {
    if (len < 8) return;
    const uint8_t *p = wasm + 8, *end = wasm + len;
    while (p < end) {
        unsigned id = *p++;
        uint32_t size, count;
        if (!read_uleb(&p, end, &size) || size > (size_t)(end - p)) return;
        if (id == 0) { p += size; continue; }
        if (id != 1) return;
        end = p + size;
        if (!read_uleb(&p, end, &count) || count > 512) return;
        for (unsigned i = 0; i < count; ++i) {
            if (p == end || *p++ != 0x60) return;
            uint32_t fp[2] = {0}, wide[2] = {0};
            int small = 1;
            for (unsigned part = 0; part < 2; ++part) {
                uint32_t n;
                if (!read_uleb(&p, end, &n) || n > (size_t)(end - p)) return;
                /* Masks count 64-bit slots: a v128 (0x7b) is two integer slots. */
                unsigned slot = 0, limit = part ? 8u : 32u;
                for (uint32_t k = 0; small && k < n; ++k) {
                    unsigned slots = p[k] == 0x7b ? 2u : 1u;
                    if (slot + slots > limit) { small = 0; break; }
                    if (p[k] == 0x7d || p[k] == 0x7c) fp[part] |= 1u << slot;
                    if (p[k] == 0x7c) wide[part] |= 1u << slot;
                    slot += slots;
                }
                p += n;
            }
            if (small) {
                types[i] = fp[0];
                types[512 + i] = wide[0];
                types[1024 + i] = fp[1] | (wide[1] << 8);
            }
        }
        return;
    }
}

/* W^X code buffer. Darwin: one MAP_JIT mapping whose write permission is a per-thread
 * toggle. Linux/Android: a plain RW mapping that becomes R-X exactly once, after the verified
 * compiler has finished writing it; the mapping is never writable and executable at once. */
static void *code_map(size_t bytes) {
#if CW_HOST_DARWIN
    return mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
#else
    void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
#ifdef MADV_NOHUGEPAGE
    if (map != MAP_FAILED) (void)madvise(map, bytes, MADV_NOHUGEPAGE);
#endif
    return map;
#endif
}

static void code_write_begin(void) {
#if CW_HOST_DARWIN
    pthread_jit_write_protect_np(0);
#endif
}

static void code_write_end(void) {
#if CW_HOST_DARWIN
    pthread_jit_write_protect_np(1);
#endif
}

/* Publish `used` bytes of freshly written code for execution. Returns 0 on success. */
static int code_publish(void *map, size_t bytes, size_t used) {
#if CW_HOST_DARWIN
    (void)bytes;
    sys_icache_invalidate(map, used);
    return 0;
#else
    if (mprotect(map, bytes, PROT_READ | PROT_EXEC)) return -1;
    /* DC CVAU + IC IVAU over the written range (readable, so no fault) plus ISB. */
    __builtin___clear_cache((char *)map, (char *)map + used);
    return 0;
#endif
}

int cw_jit_image_build(CwJitImage *img, const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words) {
    size_t words = (len >= (1u << 20)) ? (1u << 25) : CW_JIT_DEFAULT_CODE_WORDS;
    size_t bytes = words * 4u;
    void *map = code_map(bytes);
    if (map == MAP_FAILED) {
        img->status = 22u;
        return -1;
    }
    const size_t work_bytes = CW_JIT_WORK_WORDS * sizeof(uint32_t);
    uint32_t *work = mmap(NULL, work_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (work == MAP_FAILED) {
        munmap(map, bytes);
        img->status = 22u;
        return -1;
    }
    fp_types(wasm, len, work + CW_JIT_TYPE_BASE);
    code_write_begin();
    uint32_t rc = clever_wasm_jit_compile(wasm, len, vm, vm_words, (uint32_t *)map, words, img->meta,
                                          CW_JIT_META_WORDS, work, CW_JIT_WORK_WORDS);
    code_write_end();
    if (!rc) {
        for (uint32_t f = 0; f < img->meta[CW_META_NFUNCS] && f < CW_JIT_MAX_FUNCS; ++f) {
            unsigned canon = vm[OFF_FUNCS + 2 * f + 1] & 511u;
            uint32_t sig = work[CW_JIT_TYPE_BASE + canon];
            img->fp_results[f] = work[CW_JIT_TYPE_BASE + 1024 + canon] & 255u;
            img->fp_params[f] = sig & 255u;
            img->f32_params[f] = (sig & ~work[CW_JIT_TYPE_BASE + 512 + canon]) & 255u;
        }
    }
    munmap(work, work_bytes);
    img->status = rc;
    if (rc != 0) {
        munmap(map, bytes);
        return -1;
    }
    size_t used = (size_t)img->meta[CW_META_WORDS] * 4u;
    if (used > bytes || code_publish(map, bytes, used)) {
        munmap(map, bytes);
        img->status = 22u;
        return -1;
    }
    img->code = (uint32_t *)map;
    img->code_bytes = bytes;
    return 0;
}

void cw_jit_image_free(CwJitImage *img) {
    if (img->code) munmap(img->code, img->code_bytes);
    img->code = NULL;
}

/* ---- instances ---- */

#if CW_HOST_LINUX
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#endif
/* Linear memory: an 8 GiB + 64 KiB PROT_NONE reservation (every 32-bit address plus offset
 * stays inside it) whose first mem_len bytes are a MAP_SHARED view of a sparse memfd. Pages
 * become PROT_READ|PROT_WRITE as Wasm memory grows, so out-of-bounds native accesses fault
 * exactly like on Darwin. A second, fully writable view of the same memfd is the interpreter
 * alias (the Darwin host builds it lazily with mach_vm_remap). Nothing is committed until a
 * page is touched; transparent huge pages are disabled to keep RSS tight. */
static void *linux_linear_memory(uint64_t mem_len, uint8_t **alias_out) {
    uint8_t *mem = mmap(NULL, (size_t)CW_JIT_GUARD_BYTES, PROT_NONE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    *alias_out = NULL;
    if (mem == MAP_FAILED || mem_len == 0) return mem;
    /* syscall(): available on glibc, musl and Bionic regardless of API level (kernel >= 3.17). */
    int fd = (int)syscall(SYS_memfd_create, "clever-wasm-memory", (unsigned)MFD_CLOEXEC);
    uint8_t *alias = MAP_FAILED;
    if (fd < 0 || ftruncate(fd, (off_t)mem_len) ||
        mmap(mem, (size_t)mem_len, PROT_NONE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED ||
        (alias = mmap(NULL, (size_t)mem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
        if (fd >= 0) close(fd);
        munmap(mem, (size_t)CW_JIT_GUARD_BYTES);
        return MAP_FAILED;
    }
    close(fd); /* the two mappings keep the memfd alive */
#ifdef MADV_NOHUGEPAGE
    (void)madvise(mem, (size_t)CW_JIT_GUARD_BYTES, MADV_NOHUGEPAGE);
    (void)madvise(alias, (size_t)mem_len, MADV_NOHUGEPAGE);
#endif
    *alias_out = alias;
    return mem;
}
#endif

int cw_jit_init(CwJit *j, uint64_t vm_words, uint64_t mem_len) {
    memset(j, 0, sizeof *j);
    cw_install_trap_handler();
    if (mem_len > (4ull << 30)) mem_len = (4ull << 30);
    if (vm_words > SIZE_MAX / sizeof(uint64_t) - CW_JIT_CTX_WORDS) return -1;
    size_t block_bytes = (CW_JIT_CTX_WORDS + vm_words) * sizeof(uint64_t);
    void *block = mmap(NULL, block_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (block == MAP_FAILED) return -1;
#if CW_HOST_DARWIN
    void *mem = mmap(NULL, (size_t)CW_JIT_GUARD_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) {
        munmap(block, block_bytes);
        return -1;
    }
#else
    uint8_t *interp_mem = NULL;
    void *mem = linux_linear_memory(mem_len, &interp_mem);
    if (mem == MAP_FAILED) {
        munmap(block, block_bytes);
        return -1;
    }
#endif
    j->block = block;
    j->block_bytes = block_bytes;
    j->fresh = 1;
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
#if CW_HOST_LINUX
    j->ctx->interp_mem = interp_mem;
#endif
    return 0;
}

/* On a fresh anonymous mapping, pages outside the active data segments
 * are already zero. With no start function the loader observes memory only
 * when clearing it and applying those segments. Give it a page-aligned view
 * of that window and rebase constant offsets by exactly the same amount.
 * Only use nonnegative i32.const offsets. Smaller values always fit the
 * original LEB widths, so code and export offsets remain unchanged. */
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

static int load_zero_backed(CwJit *j, const uint8_t *wasm, size_t len) {
    if (!j->fresh || len < 8 || j->mem_len <= WASM_PAGE) return 0;
    const uint8_t *p = wasm + 8, *end = wasm + len, *minimum = NULL, *after = NULL;
    const uint8_t *data = NULL, *data_end = NULL;
    uint32_t pages = 0;
    while (p < end) {
        unsigned id = *p++;
        uint32_t size;
        if (id == 8 || !read_uleb(&p, end, &size) || size > (size_t)(end - p)) return 0;
        const uint8_t *next = p + size;
        if (id == 5) {
            uint32_t count;
            if (!read_uleb(&p, next, &count) || count != 1 || p == next || *p++ > 1) return 0;
            minimum = p;
            if (!read_uleb(&p, next, &pages) || (uint64_t)pages * WASM_PAGE > j->mem_len) return 0;
            after = p;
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

    /* The original is validated first. The verified loader validates the
     * private view again. Compilation and caching always use original bytes. */
    uint8_t *copy = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (copy == MAP_FAILED) return 0;
    memcpy(copy, wasm, len);
    put_padded(copy + (minimum - wasm), after - minimum, (uint32_t)((hi - lo) / WASM_PAGE));
    if (data && !data_window(wasm, data, data_end, limit, &lo, &hi, copy)) {
        munmap(copy, len);
        return 0;
    }
    uint32_t rc = clever_wasm_load(copy, len, j->vm, j->vm_words, j->mem + lo, hi - lo);
    munmap(copy, len);
    if (rc) return 0;
    j->vm[HDR_MEM_PAGES] = pages;
    j->init_begin = lo;
    j->init_end = hi;
    return 1;
}

uint32_t cw_jit_load(CwJit *j, const uint8_t *wasm, size_t len) {
    if (j->mem_len > 0) mprotect(j->mem, (size_t)j->mem_len, PROT_READ | PROT_WRITE);
    int sparse = load_zero_backed(j, wasm, len);
    j->fresh = 0;
    uint32_t rc = sparse ? 0 : clever_wasm_load(wasm, len, j->vm, j->vm_words, j->mem, j->mem_len);
    rc = finish_imports(j->ctx, j->vm, rc, j->ctx->results, 8);
    uint64_t active = (rc == 0) ? j->vm[HDR_MEM_PAGES] * WASM_PAGE : 0;
    if (active > j->mem_len) active = j->mem_len;
    if (j->mem_len > active) mprotect(j->mem + active, (size_t)(j->mem_len - active), PROT_NONE);
    j->ctx->reserved[0] = active;
    if (!sparse) { j->init_begin = 0; j->init_end = active; }
    refresh_memlim(j->ctx);
    return rc;
}

int cw_jit_set_mem_pages(CwJit *j, uint32_t target_pages) {
    if (!j || !j->vm || !j->ctx) return -1;
    uint64_t cur_pages = j->vm[HDR_MEM_PAGES];
    uint64_t max_pages = j->vm[6u]; /* HDR_MEM_MAX_PAGES */
    if (target_pages < cur_pages || target_pages > max_pages) return -1;
    uint64_t new_bytes = (uint64_t)target_pages * WASM_PAGE;
    if (new_bytes > j->mem_len) return -1;
    uint64_t old_bytes = j->ctx->reserved[0];
    if (new_bytes > old_bytes) {
        if (mprotect(j->mem + old_bytes, (size_t)(new_bytes - old_bytes), PROT_READ | PROT_WRITE))
            return -1;
        j->ctx->reserved[0] = new_bytes;
    }
    j->vm[HDR_MEM_PAGES] = target_pages;
    refresh_memlim(j->ctx);
    return 0;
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
#if CW_HOST_DARWIN
    if (j->ctx && j->ctx->interp_mem) mach_vm_deallocate(mach_task_self(), (uintptr_t)j->ctx->interp_mem, j->mem_len);
#else
    if (j->ctx && j->ctx->interp_mem) munmap(j->ctx->interp_mem, (size_t)j->mem_len);
#endif
    if (j->block) munmap(j->block, j->block_bytes);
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
#if CW_HOST_LINUX
        /* Release the memfd pages (they read back as zero) instead of dirtying them. */
        if (madvise(j->mem, (size_t)active, MADV_REMOVE))
#endif
            memset(j->mem, 0, (size_t)active);
        mprotect(j->mem, (size_t)active, PROT_NONE);
    }
    ctx->reserved[0] = 0;
    j->init_begin = j->init_end = 0;
    /* Keep the context page. Discard the remainder without faulting in unused pages. */
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t bytes = (CW_JIT_CTX_WORDS + j->vm_words) * sizeof(uint64_t);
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
    uint64_t none = 0, out_small[8] = {0};
    uint8_t *mem = interp_memory(j->ctx);
    if (!mem) return 22u;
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
    uint32_t rc = clever_wasm_call(j->vm, j->vm_words, mem, j->mem_len, func, nargs ? args : &none, nargs,
                                   nargs, fuel ? fuel : UINT64_MAX, out, out_len);
    if (rc == 24u) rc = resume_imports(j->ctx, mem, out, out_len);
    rc = publish_growth(j->ctx, rc);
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
    CW_UNROLL_FULL
    for (unsigned i = 0; i < 8; ++i) {
        if (i >= n) break;
        dst[i] = src[i];
    }
}

static inline void collect_results(uint64_t *dst, CwJitCtx *ctx, uint32_t nr, uint32_t fp) {
    if (!fp) { copy_values(dst, ctx->results, nr); return; }
    for (unsigned k = 0; k < nr && k < 8; ++k)
        dst[k] = (fp >> k) & 1 ? ctx->reserved[27 + k] : ctx->results[k];
}

static inline void pack_args(CwJitCtx *ctx, const uint64_t *args, uint32_t np, uint32_t params) {
    if (!params) { copy_values(ctx->args, args, np); return; }
    unsigned gp = 0, fp = 0;
    for (unsigned k = 0; k < np; ++k) {
        if ((params >> k) & 1u) ctx->reserved[27 + fp++] = args[k];
        else ctx->args[gp++] = args[k];
    }
}

static __attribute__((noinline)) uint32_t nested_call(CwJit *j, void *entry, const uint64_t *args,
                                                      uint32_t np, uint64_t *results, uint32_t nr, uint32_t fp, uint32_t params) {
    CwTrapFrame prev = cw_tls_trap;
    CwJitCtx *ctx = j->ctx;
    CwJitCtx saved = *ctx;
    const CwJitImage *img = j->image;
    pack_args(ctx, args, np, params);
    arm_trap(&cw_tls_trap, img, ctx);
    cw_trampoline_fn tramp = (cw_trampoline_fn)(img->code + img->meta[CW_META_FAST_TRAMPOLINE]);
    uint32_t rc = tramp(ctx, entry);
    cw_tls_trap = prev;
    uint64_t out[8];
    if (!rc) collect_results(out, ctx, nr, fp);
    ctx->entry_sp = saved.entry_sp;
    memcpy(ctx->args, saved.args, sizeof ctx->args);
    memcpy(ctx->results, saved.results, sizeof ctx->results);
    /* Restore extra parameters, depth and value-stack base, retaining growth. */
    memcpy(ctx->reserved + 1, saved.reserved + 1, 34 * sizeof(uint64_t));
    if (!rc) copy_values(results, out, nr);
    return rc;
}

static inline int canonical(const uint64_t *args, uint32_t np, uint32_t mask) {
    for (unsigned k = 0; mask && k < np; ++k, mask >>= 1)
        if ((mask & 1) && args[k] >> 32) return 0;
    return 1;
}

static inline uint32_t enter(CwJit *j, void *entry, const uint64_t *args, uint32_t np,
                             uint64_t *results, uint32_t nr, uint32_t *nresults, uint32_t fp, uint32_t params) {
    CwJitCtx *ctx = j->ctx;
    const CwJitImage *img = j->image;
    CwTrapFrame *t = &cw_tls_trap;
    uint32_t rc;
    if (__builtin_expect(t->active != 0, 0)) {
        rc = nested_call(j, entry, args, np, results, nr, fp, params);
    } else {
        pack_args(ctx, args, np, params);
        arm_trap(t, img, ctx);
        cw_trampoline_fn tramp = (cw_trampoline_fn)(img->code + img->meta[CW_META_FAST_TRAMPOLINE]);
        rc = tramp(ctx, entry);
        t->active = 0;
        if (!rc) collect_results(results, ctx, nr, fp);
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
        /* The interpreter preserves all 64 bits of raw local.get arguments.
         * Send noncanonical narrow values through that path. */
        out->i32_mask = (flags >> 24) | img->f32_params[func];
        out->fp_params = img->fp_params[func];
        out->fp_results = img->fp_results[func];
        if (np <= 8 && nr <= 8 && np == ((flags >> 8) & 255) && nr == ((flags >> 16) & 255))
            out->entry = img->code + img->meta[CW_META_ENTRY(func)];
    }
    return 0;
}

uint32_t cw_jit_call_fn(CwJit *j, const CwJitFn *fn, const uint64_t *args, uint32_t nargs,
                        uint64_t *results, uint32_t *nresults) {
    if (fn->entry && nargs == fn->nparams && canonical(args, nargs, fn->i32_mask))
        return enter(j, fn->entry, args, nargs, results, fn->nresults, nresults, fn->fp_results, fn->fp_params);
    return cw_jit_call_slow(j, fn->func, args, nargs, 0, results, nresults);
}

uint32_t cw_jit_call(CwJit *j, uint32_t func, const uint64_t *args, uint32_t nargs,
                     uint64_t fuel, uint64_t *results, uint32_t *nresults) {
    CwJitFn fn;
    if (!fuel && j->image && cw_jit_prepare(j, func, &fn) == 0 && fn.entry &&
        nargs == fn.nparams && canonical(args, nargs, fn.i32_mask))
        return enter(j, fn.entry, args, nargs, results, fn.nresults, nresults, fn.fp_results, fn.fp_params);
    return cw_jit_call_slow(j, func, args, nargs, fuel, results, nresults);
}
