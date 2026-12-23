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
#include <stdatomic.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/sysctl.h>
#elif defined(__linux__) && defined(__aarch64__) /* glibc, musl and Android Bionic */
#define CW_HOST_LINUX 1
#include <sys/syscall.h>
#include <sys/auxv.h>
#include <asm/hwcap.h>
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
#define HDR_NUM_MEMS 27u
#define HDR_MEM_META 28u
#define HDR_MEM_EXT 29u /* MEM_EXT_LAYOUT (bit 0): multi-memory / memory64 / 1-byte-page slots partition `mem` */
#define CW_CTX_H_GROWX 17u /* JCTX_H_GROWX; [19], [23] and [24] save registers an LL/SC loop borrows (w3mSaveOff) */
#define HDR_LAST_NRES 13u
#define CW_JIT_XARGS 1
#include "jit_host_imports.h"

#include "jit_host_fast_call.h"
#include "jit_host_stats.h"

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
    const CwJitCtx *ctx = cw_guard_find((uintptr_t)si->si_addr, CW_JIT_GUARD_BYTES);
    const CwJitImage *img = ctx ? (const CwJitImage *)(uintptr_t)ctx->reserved[CW_CTX_IMAGE] : NULL;
    if (img) {
        ucontext_t *uc = (ucontext_t *)uctx;
        uintptr_t pc = (uintptr_t)CW_UC_PC(uc), code = (uintptr_t)img->code;
        if (pc - code < (uintptr_t)img->meta[CW_META_WORDS] * 4u) {
            CW_UC_X(uc, 0) = 4ull; /* TRAP_MEM_OOB */
            CW_UC_PC(uc) = code + (uintptr_t)img->meta[CW_META_TRAP_EXIT] * 4u;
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
    return finish_imports(&view, ctx, ctx_vm(ctx), 24u, res, res_len);
}

/* ---- thunks called from JIT code (AAPCS64; x19..x28 preserved) ---- */

/* Exception handling (src/jit_eh.clvr): CwJitCtx.reserved[] slots shared with the code. */
#define CW_CTX_H_EH 3u       /* JCTX_H_EH: raise or catch through clever_wasm_eh_rt          */
#define CW_CTX_EH_PAYLOAD 5u /* JCTX_EH_PAYLOAD: nine words, the payload then a caught exnref */
#define CW_CTX_H_EH_CALL 14u /* JCTX_H_EH_CALL: a guarded call through a fresh trampoline    */
#define CW_CTX_STACK_TOP 15u /* entry_sp of the outermost trampoline while trampolines nest */
#define CW_CTX_EH_LIVE 16u   /* vm word counting live trampolines (modules with ref catches or a GC arena), else 0 */
static uint64_t h_eh(CwJitCtx *ctx, uint64_t kind, uint64_t arg);
static uint32_t h_eh_call(void *entry, CwJitCtx *ctx, uint64_t budget);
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
    uint32_t rc = clever_wasm_jit_interp_call(vm, ctx->vm_words, mem, ctx->mem_len, f, a, np + 1u, np, (uint32_t)fp, (uint32_t)depth, res, nr + 1u);
    if (rc == 24u) rc = resume_imports(ctx, mem, res, nr);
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
    uint8_t *mem = interp_memory(ctx);
    if (!mem) return 22u;
    uint32_t nr = (uint32_t)(sig >> 48);
    uint64_t args[CW_JIT_MAX_PARAMS] = {0}, res[8] = {0};
    memcpy(args, ctx->args, 8u * sizeof(uint64_t));
    if (np > 8u && !wide_args(np)) memcpy(args + 8, ctx->xargs, (np - 8u) * sizeof *args);
    if (wide_sig(np, nr)) {
        uint32_t rc = interp_wide(ctx, vm, mem, f, fp, depth, np, nr, args, res);
        memcpy(ctx->results, res, sizeof res);
        return publish_growth(ctx, rc);
    }
    uint32_t rc = clever_wasm_jit_interp_call(vm, ctx->vm_words, mem, ctx->mem_len, f, args, CW_JIT_MAX_PARAMS,
                                              np, (uint32_t)fp, (uint32_t)depth, res, 8);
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

/* memory.grow of memory k of a multi-memory / memory64 module. The whole of `mem` is already
 * read-write for such a module (cw_jit_load), so only the verified page bookkeeping runs. */
static uint64_t h_growx(uint64_t delta, CwJitCtx *ctx, uint32_t k) {
    return clever_wasm_jit_memx_grow(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, k, delta);
}

static uint32_t h_copy(uint32_t d, uint32_t s, uint32_t n, CwJitCtx *ctx) {
    return clever_wasm_jit_mem_copy(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, d, s, n);
}

static uint32_t h_fill(uint32_t d, uint32_t v, uint32_t n, CwJitCtx *ctx) {
    return clever_wasm_jit_mem_fill(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, d, v, n);
}

/* Wasm 3.0 gc / stack switching (jit/jit_w3_gc_host.h): a resume runs the interpreter on its
 * memory view, then finishes its imports and publishes growth like h_call. */
static uint8_t *cw_gc_enter(CwJitCtx *ctx) { return interp_memory(ctx); }

static uint32_t cw_gc_leave(CwJitCtx *ctx, uint8_t *mem, uint32_t rc, uint64_t *out, uint64_t n) {
    if (rc == 24u) rc = resume_imports(ctx, mem, out, n);
    return publish_growth(ctx, rc);
}

#define CW_GC_FN(name) clever_wasm_jit_##name
#include "jit_w3_gc_host.h"

/* ---- image ---- */

#include "jit_host_types.h"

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

/* Bit 0: FEAT_SHA3 (EOR3/BCAX/RAX1). Bit 1: FEAT_LSE (LDADDAL/CASAL/SWPAL for Wasm atomics;
 * CW_JIT_NO_LSE=1 forces the ARMv8.0 LDAXR/STLXR loops). */
#if CW_HOST_DARWIN
static uint32_t arm_sysctl(const char *name) {
    int enabled = 0;
    size_t n = sizeof enabled;
    return sysctlbyname(name, &enabled, &n, NULL, 0) == 0 && n == sizeof enabled && enabled == 1;
}
#endif

static uint32_t arm_features_probe(void) {
    uint32_t f = 0;
#if CW_HOST_DARWIN
    f = arm_sysctl("hw.optional.arm.FEAT_SHA3") | arm_sysctl("hw.optional.arm.FEAT_LSE") << 1;
#else
#if defined(HWCAP_SHA3)
    if (getauxval(AT_HWCAP) & HWCAP_SHA3) f |= 1u;
#endif
#if defined(HWCAP_ATOMICS)
    if (getauxval(AT_HWCAP) & HWCAP_ATOMICS) f |= 2u;
#endif
#endif
    const char *no_lse = getenv("CW_JIT_NO_LSE");
    if (no_lse && no_lse[0] == '1') f &= ~2u;
    return f;
}

/* Probed once per process (bit 31 marks the cached value), so compiles pay no syscall. */
uint32_t cw_jit_arm_features(void) {
    static _Atomic uint32_t cached;
    uint32_t f = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!(f >> 31)) {
        f = arm_features_probe() | 1u << 31;
        atomic_store_explicit(&cached, f, memory_order_relaxed);
    }
    return f & ~(1u << 31);
}

static uint64_t fn_insns(const uint64_t *vm, uint32_t f) {
    uint64_t range = vm[OFF_FUNCS + 2u * f];
    return (range >> 32) - (range & 0xffffffffu);
}

/* The compiler's tables for one function follow the module's, so the longest function decides
 * how much to reserve. Only the pages a function uses are ever touched. */
static size_t work_size(const uint64_t *vm, uint64_t vm_words) {
    uint64_t most = 0;
    if (vm_words > OFF_FUNCS + 2u * (uint64_t)CW_JIT_MAX_FUNCS)
        for (uint32_t f = 0; f < vm[HDR_NUM_FUNCS] && f < CW_JIT_MAX_FUNCS; f++)
            if (fn_insns(vm, f) > most) most = fn_insns(vm, f);
    if (most > CW_JIT_MAX_FN_INSNS) most = CW_JIT_MAX_FN_INSNS;
    return CW_JIT_WORK_WORDS + (size_t)most * CW_JIT_TAIL_WORDS;
}

static uint32_t *work_map(size_t words) {
    void *p = mmap(NULL, words * sizeof(uint32_t), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static void work_unmap(uint32_t *work, size_t words) {
    if (work) munmap(work, words * sizeof(uint32_t));
}

/* ---- when and on which thread to compile ----
 *
 * The modes are described in arm64_jit.h. Every mode runs the same per-function compiler,
 * jCompileFunction in src/arm64_fn.clvr. All compiler state is in `work`; the host provides
 * the memory, the threads and the cache maintenance. */
#define CW_CTX_LAZY 2u /* CwJitCtx.reserved[]: the compiler behind lazy stubs (see CW_CTX_IMAGE) */
#define HDR_CODE_LEN 10u
/* Address space for the code of every module, 128 MiB: every branch between two functions reaches.
 * One size for all, so that how a module is compiled does not decide whether it fits. */
#define CODE_LIMIT_WORDS (1u << 25)
#define CODE_END 0x0000DEADu /* UDF: stands behind the code of a partly used segment */

static long env_long(const char *name, long fallback) {
    const char *s = getenv(name);
    char *end;
    long v = s && *s ? strtol(s, &end, 10) : fallback;
    return s && *s && *end ? fallback : v;
}

/* Larger modules are always compiled eagerly. The one there is, the kernel of
 * jit/unkernel_host.c, has its code copied to a file right after cw_jit_compile, and would
 * need a cw_jit_finish before that. */
#define LAZY_FUNCS 8192u

static int lazy_mode(const uint64_t *vm) {
#if CW_HOST_DARWIN
    return vm[HDR_NUM_FUNCS] <= LAZY_FUNCS && env_long("CW_JIT_LAZY", 0) > 0 && env_long("CW_JIT_EAGER", 0) <= 0;
#else
    (void)vm;
    return 0;
#endif
}

#define MAX_THREADS 16u
#define THREAD_FUNCS 64u   /* a smaller module compiles serially ... */
#define THREAD_INSNS 4096u /* ... and each thread needs this much bytecode to be worth starting */
#define WAVE_INSNS 512u    /* a wave of less bytecode is quicker on one thread */
#define LAST_WAVE 7u       /* SP_WAVES - 1 in src/ir_specialize.clvr */

static unsigned compile_threads(const uint64_t *vm) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    long n = env_long("CW_JIT_THREADS", cpus < 8 ? cpus : 8);
    if (n > (long)MAX_THREADS) n = MAX_THREADS;
    if (env_long("CW_JIT_FORCE_THREADS", 0) > 0) return n < 2 ? 2u : (unsigned)n;
    if (vm[HDR_NUM_FUNCS] < THREAD_FUNCS) return 1;
    if ((uint64_t)(n < 1 ? 1 : n) > vm[HDR_CODE_LEN] / THREAD_INSNS) n = (long)(vm[HDR_CODE_LEN] / THREAD_INSNS);
    return n < 1 ? 1u : (unsigned)n;
}

typedef struct {
    uint32_t *code, *meta, *work;
    size_t words, work_words;
    const uint64_t *vm;
    uint64_t vm_words;
    int published; /* the instruction caches already hold the code */
} Build;

/* ---- parallel ----
 *
 * The serial build defines the result. This one gives every function the same code or gives up,
 * and then the serial build runs. The functions are compiled in the same waves: what a wave
 * compiles is planned at the barrier before it, and the code of a function depends on results of
 * earlier waves only (src/ir_specialize.clvr). So it does not matter which thread takes which
 * chunk, or when. Each thread writes to its own work arena and to segments of the one code mapping
 * that it claims as it goes, so code is written once, at its final address. At each barrier the
 * results are merged into the module's work arena, from which every thread updates its own. */

typedef struct { uint32_t lo, hi; uint64_t insns; } Chunk;
typedef struct { uint32_t at, end; } Span;
typedef struct Team Team;

typedef struct {
    Team *team;
    uint32_t *work;
    Span seg;   /* the segment being filled, from its first free word */
    Span *done; /* code written: to be made visible to instruction fetch */
    uint32_t ndone;
    pthread_t thread;
} Worker;

struct Team {
    const Build *b;
    Worker w[MAX_THREADS];
    unsigned n, wave;
    Chunk *chunks;
    uint32_t nchunks, seg_words;
    _Atomic uint32_t next_chunk;
    _Atomic int failed;
    void (*job)(Worker *);
    pthread_mutex_t lock; /* the fields below */
    pthread_cond_t start, done;
    unsigned round, running; /* threads now in `job`, without the first */
    int over;
    uint32_t next_word; /* first word of the mapping in no segment */
    Span *pool;         /* space left over in earlier segments */
    uint32_t npool;
};

#define MAX_SPANS 16384u
#define SEGMENT_NEED(insns) ((insns) * 3u + 512u)   /* jRangeNeed */
#define SEGMENT_AMPLE(insns) ((insns) * 3u + 8192u) /* enough for every function of the wasm.fyi corpora */

/* Give back what is left of the current segment. With t->lock held. What follows the code may hold
 * the start of a function that did not fit: end it visibly. */
static void release_segment(Worker *w) {
    Team *t = w->team;
    if (w->seg.at < w->seg.end) t->b->code[w->seg.at] = CODE_END;
    if (w->seg.end == t->next_word) t->next_word = w->seg.at;
    else if (w->seg.end - w->seg.at >= SEGMENT_NEED(0) && t->npool < MAX_SPANS) t->pool[t->npool++] = w->seg;
    w->seg = (Span){0, 0};
}

/* Move on to the tightest segment with `need` words, or a new one of at least `size`. */
static int take_segment(Worker *w, uint64_t need, uint64_t size) {
    Team *t = w->team;
    int rc = 0;
    pthread_mutex_lock(&t->lock);
    release_segment(w);
    uint32_t best = t->npool;
    for (uint32_t i = 0; i < t->npool; i++) {
        uint32_t room = t->pool[i].end - t->pool[i].at;
        if (room >= need && (best == t->npool || room < t->pool[best].end - t->pool[best].at)) best = i;
    }
    if (best < t->npool) {
        w->seg = t->pool[best];
        t->pool[best] = t->pool[--t->npool];
    } else {
        if (size < t->seg_words) size = t->seg_words;
        if (size > t->b->words - t->next_word) rc = -1;
        else {
            w->seg = (Span){t->next_word, t->next_word + (uint32_t)size};
            t->next_word = w->seg.end;
        }
    }
    pthread_mutex_unlock(&t->lock);
    return rc;
}

static void compile_chunks(Worker *w) {
    Team *t = w->team;
    const Build *b = t->b;
    if (atomic_load_explicit(&t->next_chunk, memory_order_relaxed) >= t->nchunks) return; /* too late to help */
    clever_wasm_jit_merge(w->work, b->work_words, b->work, b->work_words);
    for (uint32_t i; (i = atomic_fetch_add_explicit(&t->next_chunk, 1, memory_order_relaxed)) < t->nchunks;) {
        uint32_t lo = t->chunks[i].lo, hi = t->chunks[i].hi;
        while (lo < hi && !atomic_load_explicit(&t->failed, memory_order_relaxed)) {
            uint32_t f = clever_wasm_jit_compile_range(b->vm, b->vm_words, b->code, w->seg.end, w->work,
                                                       b->work_words, lo, hi, t->wave, w->seg.at);
            uint32_t at = w->seg.at, pos = w->work[CW_JW_POS];
            if (pos > at) {
                if (w->ndone && w->done[w->ndone - 1].end == at) w->done[w->ndone - 1].end = pos;
                else if (w->ndone < MAX_SPANS) w->done[w->ndone++] = (Span){at, pos};
                else atomic_store_explicit(&t->failed, 1, memory_order_relaxed);
                w->seg.at = pos;
            }
            if (f >= hi) break;
            /* `f` did not fit. Try again with the space it usually takes, then with ample space,
             * then with twice as much each time. */
            uint64_t insns = fn_insns(b->vm, f), room = w->seg.end - w->seg.at;
            uint64_t need = SEGMENT_NEED(insns), ample = SEGMENT_AMPLE(insns);
            if (room >= ample) need = ample = room * 2u;
            else if (room >= need) need = ample;
            lo = f;
            if (take_segment(w, need, ample)) atomic_store_explicit(&t->failed, 1, memory_order_relaxed);
        }
    }
    pthread_mutex_lock(&t->lock);
    release_segment(w);
    pthread_mutex_unlock(&t->lock);
}

/* All entries are final. Bind the calls that each thread emitted, then publish its code. Any thread
 * does this for any other. */
static void link_code(Worker *self) {
    Team *t = self->team;
    const Build *b = t->b;
    for (uint32_t k; (k = atomic_fetch_add_explicit(&t->next_chunk, 1, memory_order_relaxed)) < t->n;) {
        Worker *w = &t->w[k];
        clever_wasm_jit_merge(w->work, b->work_words, b->work, b->work_words);
        if (!clever_wasm_jit_link(b->code, b->words, w->work, b->work_words))
            atomic_store_explicit(&t->failed, 1, memory_order_relaxed);
#if CW_HOST_DARWIN
        for (uint32_t i = 0; i < w->ndone; i++)
            sys_icache_invalidate(b->code + w->done[i].at, (size_t)(w->done[i].end - w->done[i].at) * 4u);
#endif
    }
}

static void *team_thread(void *arg) {
    Worker *w = arg;
    Team *t = w->team;
    code_write_begin();
    for (unsigned seen = 0;;) {
        pthread_mutex_lock(&t->lock);
        while (t->round == seen || !t->job) {
            if (t->over) {
                pthread_mutex_unlock(&t->lock);
                return NULL;
            }
            pthread_cond_wait(&t->start, &t->lock);
        }
        seen = t->round;
        void (*job)(Worker *) = t->job;
        t->running++;
        pthread_mutex_unlock(&t->lock);
        job(w);
        pthread_mutex_lock(&t->lock);
        if (--t->running == 0) pthread_cond_signal(&t->done);
        pthread_mutex_unlock(&t->lock);
    }
}

/* Run `job` on this thread and every other one that wakes up before this one is through. The job
 * shares out its work, so then none is left, and a thread that the system has not scheduled yet
 * holds nobody up. */
static void team_run(Team *t, void (*job)(Worker *)) {
    pthread_mutex_lock(&t->lock);
    t->job = job;
    t->round++;
    pthread_cond_broadcast(&t->start);
    pthread_mutex_unlock(&t->lock);
    job(&t->w[0]);
    pthread_mutex_lock(&t->lock);
    t->job = NULL;
    while (t->running) pthread_cond_wait(&t->done, &t->lock);
    pthread_mutex_unlock(&t->lock);
}

static int chunk_order(const void *a, const void *b) {
    uint64_t x = ((const Chunk *)a)->insns, y = ((const Chunk *)b)->insns;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* Split the functions of the wave, the heaviest chunks first. Returns their bytecode size. */
static uint64_t make_chunks(Team *t) {
    const Build *b = t->b;
    const uint32_t *run = b->work + CW_JW_RUN;
    uint32_t n = (uint32_t)b->vm[HDR_NUM_FUNCS];
    uint64_t total = 0, sum = 0;
    for (uint32_t f = 0; f < n; f++)
        if (run[f >> 5] >> (f & 31u) & 1u) total += fn_insns(b->vm, f);
    uint64_t target = total / (t->n * 16u) + 1;
    t->nchunks = 0;
    for (uint32_t f = 0, lo = 0; f < n; f++) {
        if (run[f >> 5] >> (f & 31u) & 1u) sum += fn_insns(b->vm, f);
        if (sum < target && f + 1 < n) continue;
        if (sum) t->chunks[t->nchunks++] = (Chunk){lo, f + 1, sum};
        lo = f + 1;
        sum = 0;
    }
    qsort(t->chunks, t->nchunks, sizeof *t->chunks, chunk_order);
    atomic_store_explicit(&t->next_chunk, 0, memory_order_relaxed);
    return total;
}

static int team_start(Team *t, const Build *b, unsigned threads) {
    t->b = b;
    pthread_mutex_init(&t->lock, NULL);
    pthread_cond_init(&t->start, NULL);
    pthread_cond_init(&t->done, NULL);
    t->chunks = malloc(b->vm[HDR_NUM_FUNCS] * sizeof *t->chunks);
    t->pool = malloc(MAX_SPANS * sizeof *t->pool);
    if (!t->chunks || !t->pool) return -1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 4u << 20);
    for (; t->n < threads; t->n++) {
        Worker *w = &t->w[t->n];
        w->team = t;
        w->work = work_map(b->work_words);
        w->done = malloc(MAX_SPANS * sizeof *w->done);
        if (!w->work || !w->done) break;
        memcpy(w->work + CW_JIT_TYPE_BASE, b->work + CW_JIT_TYPE_BASE, CW_JIT_TYPE_WORDS * sizeof(uint32_t));
        memcpy(w->work + CW_JW_COLD, b->work + CW_JW_COLD, (CW_JW_ENTRY - CW_JW_COLD) * sizeof(uint32_t));
        if (t->n && pthread_create(&w->thread, &attr, team_thread, w)) break;
    }
    pthread_attr_destroy(&attr);
    return t->n ? 0 : -1;
}

static void team_stop(Team *t) {
    pthread_mutex_lock(&t->lock);
    t->over = 1;
    pthread_cond_broadcast(&t->start);
    pthread_mutex_unlock(&t->lock);
    for (unsigned i = 1; i < t->n; i++) pthread_join(t->w[i].thread, NULL);
    for (unsigned i = 0; i < MAX_THREADS; i++) { /* the last one may be half made */
        work_unmap(t->w[i].work, t->b->work_words);
        free(t->w[i].done);
    }
    free(t->chunks);
    free(t->pool);
    pthread_mutex_destroy(&t->lock);
    pthread_cond_destroy(&t->start);
    pthread_cond_destroy(&t->done);
}

static uint32_t build_parallel(Build *b, unsigned threads) {
    uint32_t rc = clever_wasm_jit_prepare_loaded(b->vm, b->vm_words, b->code, b->words, b->meta, CW_JIT_META_WORDS,
                                                 b->work, b->work_words, cw_jit_arm_features(), 0);
    if (rc) return rc;
    uint32_t first = (b->work[CW_JW_POS] + 31u) & ~31u, last = 0;
    Team *t = calloc(1, sizeof *t);
    if (!t) return 22u;
    t->next_word = first;
    uint64_t words = b->vm[HDR_CODE_LEN] * 2u / (threads * 8u);
    t->seg_words = words < 8192u ? 8192u : words > 65536u ? 65536u : (uint32_t)words;
    if (team_start(t, b, threads)) atomic_store(&t->failed, 1);
    int force = env_long("CW_JIT_FORCE_THREADS", 0) > 0;
    for (t->wave = 0; t->wave < LAST_WAVE && !atomic_load(&t->failed); t->wave++) {
        if (!clever_wasm_jit_plan(b->vm, b->vm_words, b->work, b->work_words, t->wave)) continue;
        int small = make_chunks(t) < WAVE_INSNS && !force;
        if (small) compile_chunks(&t->w[0]);
        else team_run(t, compile_chunks);
        for (unsigned i = 0; i < (small ? 1u : t->n); i++)
            clever_wasm_jit_merge(b->work, b->work_words, t->w[i].work, b->work_words);
    }
    uint64_t calls = b->work[CW_JW_CALLS];
    for (unsigned i = 0; i < t->n; i++) calls += t->w[i].work[CW_JW_CALLS];
    if (calls >= CW_JW_LINKS_CAP) atomic_store(&t->failed, 1); /* the serial build may run out too */
    if (atomic_load(&t->failed)) rc = 25u;
    else {
        last = t->next_word;
        rc = clever_wasm_jit_finish(b->vm, b->vm_words, b->code, b->words, b->meta, CW_JIT_META_WORDS,
                                    b->work, b->work_words, last, t->wave);
    }
    if (!rc) {
        atomic_store(&t->next_chunk, 0);
        team_run(t, link_code);
        if (!clever_wasm_jit_link(b->code, b->words, b->work, b->work_words) || atomic_load(&t->failed)) rc = 25u;
    }
#if CW_HOST_DARWIN
    if (!rc) {
        sys_icache_invalidate(b->code, first * 4u);
        sys_icache_invalidate(b->code + last, (size_t)(b->meta[CW_META_WORDS] - last) * 4u);
        b->published = 1;
    }
#endif
    team_stop(t);
    free(t);
    return rc;
}

static uint32_t build_eager(Build *b, unsigned threads) {
    /* A module that cannot run natively says so before any thread starts (24). Anything else
     * that goes wrong in parallel is a lack of space, and what the serial build does then counts. */
    uint32_t rc = threads > 1 ? build_parallel(b, threads) : 25u;
    if (rc != 25u && rc != 22u) return rc;
    return clever_wasm_jit_compile_loaded(b->vm, b->vm_words, b->code, b->words, b->meta, CW_JIT_META_WORDS,
                                          b->work, b->work_words, cw_jit_arm_features());
}

/* ---- lazy ----
 *
 * One lock for all images: first calls are rare, and they share one stack. The compiler needs
 * about 600 KiB of it, while a lazy stub may run on a small fiber or deep in a Wasm stack. */

enum { LAZY_DEMAND, LAZY_DEFER, LAZY_REST }; /* J_ONE_* */

#define LAZY_STACK (2u << 20)

static pthread_mutex_t lazy_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    CwJitImage *img;
    const uint64_t *vm;
    uint64_t vm_words;
    uint32_t f, mode;
} LazyJob;

static void flush_words(const uint32_t *code, uint32_t at, uint32_t n) {
#if CW_HOST_DARWIN
    sys_icache_invalidate((void *)(uintptr_t)(code + at), (size_t)n * 4u);
#else
    (void)code, (void)at, (void)n;
#endif
}

static void lazy_job(void *arg) {
    const LazyJob *job = arg;
    CwJitImage *img = job->img;
    uint32_t *work = img->work, before = work[CW_JW_POS];
    size_t words = img->code_bytes / 4u;
    code_write_begin();
    uint32_t entry = clever_wasm_jit_compile_one(job->vm, job->vm_words, img->code, words, work, img->work_words,
                                                 job->f, job->mode);
    if (entry) {
        /* The code has to be visible before the first branch to it is. */
        flush_words(img->code, before, work[CW_JW_POS] - before);
        uint32_t stub = img->meta[CW_META_ENTRY(job->f)];
        clever_wasm_jit_publish_one(job->vm, job->vm_words, img->code, words, img->meta, CW_JIT_META_WORDS, work,
                                    img->work_words, job->f);
        flush_words(img->code, stub, 1);
        flush_words(img->code, img->meta[CW_META_FUNCTAB] + job->f, 1);
        const uint32_t *links = work + CW_JW_LINKS;
        for (uint32_t k = work[CW_JW_WAITING + job->f]; k; k = links[2u * k - 1u]) flush_words(img->code, links[2u * k - 2u], 1);
    }
    code_write_end();
}

static __attribute__((noinline)) void on_stack(void (*fn)(void *), void *arg, void *top) {
    __asm__ volatile("mov x19, sp\n\tmov sp, %[top]\n\tmov x0, %[arg]\n\tblr %[fn]\n\tmov sp, x19"
                     :
                     : [top] "r"(top), [arg] "r"(arg), [fn] "r"(fn)
                     : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
                       "x15", "x16", "x17", "x19", "x30", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17",
                       "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
                       "cc", "memory");
}

/* With lazy_lock held. */
static int lazy_run(LazyJob *job) {
    static uint8_t *stack;
    if (!stack) {
        void *p = mmap(NULL, LAZY_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED || mprotect(p, (size_t)sysconf(_SC_PAGESIZE), PROT_NONE)) return -1;
        stack = p;
    }
    on_stack(lazy_job, job, stack + LAZY_STACK);
    return 0;
}

/* Returns the entry of `f`, or zero if it has none because the code space is used up. */
static uint32_t lazy_compile(const CwJitImage *image, const uint64_t *vm, uint64_t vm_words, uint32_t f, uint32_t mode) {
    CwJitImage *img = (CwJitImage *)(uintptr_t)image;
    LazyJob job = {img, vm, vm_words, f, mode};
    pthread_mutex_lock(&lazy_lock);
    /* Another thread may have been first. */
    if (img->meta[CW_META_FLAGS(f)] & CW_FLAG_LAZY && img->work) lazy_run(&job);
    uint32_t entry = img->meta[CW_META_FLAGS(f)] & CW_FLAG_LAZY ? 0 : img->meta[CW_META_ENTRY(f)];
    pthread_mutex_unlock(&lazy_lock);
    return entry;
}

static uint32_t lazy_finish(const CwJitImage *image, const uint64_t *vm, uint64_t vm_words) {
    CwJitImage *img = (CwJitImage *)(uintptr_t)image;
    uint32_t rc = 0;
    for (uint32_t mode = LAZY_DEFER; img->work && mode <= LAZY_REST; mode++)
        for (uint32_t f = 0; f < img->meta[CW_META_NFUNCS]; f++)
            if (img->meta[CW_META_FLAGS(f)] & CW_FLAG_LAZY && !lazy_compile(img, vm, vm_words, f, mode) && mode == LAZY_REST)
                rc = 25u;
    pthread_mutex_lock(&lazy_lock);
    if (!rc) {
        work_unmap(img->work, img->work_words);
        img->work = NULL;
    }
    pthread_mutex_unlock(&lazy_lock);
    return rc;
}

/* Called by a lazy stub, through JIT code that keeps the arguments of the pending call. */
static uint64_t h_lazy(CwJitCtx *ctx, uint32_t f) {
    const CwJitImage *img = (const CwJitImage *)(uintptr_t)ctx->reserved[CW_CTX_IMAGE];
    uint32_t entry = lazy_compile(img, ctx_vm(ctx), ctx->vm_words, f, LAZY_DEMAND);
    return entry ? (uintptr_t)(img->code + entry) : 0;
}

/* `vm` was filled by the verified loader from these validated bytes. */
int cw_jit_image_build_loaded(CwJitImage *img, const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words) {
    size_t words = CODE_LIMIT_WORDS;
    int lazy = vm_words >= OFF_FUNCS && lazy_mode(vm);
    unsigned threads = lazy || vm_words < OFF_FUNCS ? 1u : compile_threads(vm);
    size_t bytes = words * 4u;
    void *map = code_map(bytes);
    if (map == MAP_FAILED) {
        img->status = 22u;
        return -1;
    }
    size_t work_words = work_size(vm, vm_words);
    uint32_t *work = work_map(work_words);
    if (!work) {
        munmap(map, bytes);
        img->status = 22u;
        return -1;
    }
    fp_types(wasm, len, work + CW_JIT_TYPE_BASE, img->narrow);
    work[CW_JIT_REGION_TEST] = (uint32_t)env_long("CW_JIT_REGIONS", 0);
    Build b = {.code = map, .words = words, .meta = img->meta, .work = work, .work_words = work_words, .vm = vm, .vm_words = vm_words};
    code_write_begin();
    uint32_t rc = lazy ? clever_wasm_jit_prepare_loaded(vm, vm_words, map, words, img->meta, CW_JIT_META_WORDS, work,
                                                        work_words, cw_jit_arm_features(), 1)
                       : build_eager(&b, threads);
    code_write_end();
    if (!rc) {
        for (uint32_t f = 0; f < img->meta[CW_META_NFUNCS] && f < CW_JIT_MAX_FUNCS; ++f) {
            unsigned canon = vm[OFF_FUNCS + 2 * f + 1] & (CW_JIT_MAX_TYPES - 1u);
            const uint32_t *t = work + CW_JIT_TYPE_BASE + CW_JIT_TYPE_STRIDE * canon;
            img->fp_results[f] = t[2] & 255u;
            img->fp_params[f] = t[0] | ((uint64_t)t[3] << 32);
        }
    }
    img->work_words = work_words;
    if (lazy && !rc) img->work = work;
    else work_unmap(work, work_words);
    img->status = rc;
    if (rc != 0) {
        munmap(map, bytes);
        return -1;
    }
    size_t used = (size_t)img->meta[CW_META_WORDS] * 4u;
    if (used > bytes || (!b.published && code_publish(map, bytes, used))) {
        munmap(map, bytes);
        work_unmap(img->work, img->work_words);
        img->work = NULL;
        img->status = 22u;
        return -1;
    }
    img->code = (uint32_t *)map;
    img->code_bytes = bytes;
    return 0;
}

int cw_jit_image_build(CwJitImage *img, const uint8_t *wasm, size_t len, const uint64_t *vm, uint64_t vm_words) {
    if ((img->status = clever_wasm_validate(wasm, len))) return -1;
    return cw_jit_image_build_loaded(img, wasm, len, vm, vm_words);
}

void cw_jit_image_free(CwJitImage *img) {
    if (img->code) munmap(img->code, img->code_bytes);
    img->code = NULL;
    work_unmap(img->work, img->work_words);
    img->work = NULL;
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
    j->ctx->h_host_call = no_host_fn;
    j->ctx->reserved[CW_CTX_LAZY] = (uintptr_t)h_lazy;
    j->ctx->reserved[CW_CTX_H_EH] = (uintptr_t)h_eh;
    j->ctx->reserved[CW_CTX_H_EH_CALL] = (uintptr_t)h_eh_call;
    j->ctx->reserved[CW_CTX_H_GROWX] = (uintptr_t)h_growx;
    j->ctx->reserved[CW_CTX_GC] = (uintptr_t)h_gc;
    j->ctx->reserved[0] = 0; /* active PROT_READ|PROT_WRITE bytes */
#if CW_HOST_LINUX
    j->ctx->interp_mem = interp_mem;
#endif
    if (cw_guard_add(j->ctx)) {
        cw_jit_free(j);
        return -1;
    }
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
            uint32_t maximum = pages;
            if (minimum[-1] && !read_uleb(&p, next, &maximum)) return 0;
            if (pages > maximum) return 0;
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
    if (limit - (hi - lo) <= len) return 0;

    /* The verified loader validates the private view, which differs from the
     * original in two kinds of immediates only: the memory minimum, checked
     * above against its maximum, and nonnegative i32.const data offsets. Both
     * were decoded within the LEB limits. So the original is valid exactly
     * when the view is, and any failure takes the ordinary path, which
     * validates the original. Compilation and caching use original bytes. */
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
    if (j->vm[HDR_MEM_EXT] != 0) {
        /* A second (imported) memory or memory64 partitions all of `mem`: load normally. */
        memset(j->mem + lo, 0, (size_t)(hi - lo));
        return 0;
    }
    j->vm[HDR_MEM_PAGES] = pages;
    j->init_begin = lo;
    j->init_end = hi;
    return 1;
}

uint32_t cw_jit_load(CwJit *j, const uint8_t *wasm, size_t len) {
    if (j->mem_len > 0) mprotect(j->mem, (size_t)j->mem_len, PROT_READ | PROT_WRITE);
    j->loaded = NULL;
    int sparse = load_zero_backed(j, wasm, len);
    j->fresh = 0;
    uint32_t rc = sparse ? 0 : clever_wasm_load(wasm, len, j->vm, j->vm_words, j->mem, j->mem_len);
    rc = finish_imports(j->ctx, j->ctx, j->vm, rc, j->ctx->results, 8);
    if (!rc) {
        j->loaded = wasm;
        j->loaded_len = len;
    }
    uint64_t active = (rc == 0) ? j->vm[HDR_MEM_PAGES] * WASM_PAGE : 0;
    /* Multi-memory / memory64: native code bounds-checks every access against its own memory's
     * slot, so all of `mem` stays read-write (the guard region still follows it). */
    if (rc == 0 && (j->vm[HDR_MEM_EXT] & 1u)) active = j->mem_len;
    if (active > j->mem_len) active = j->mem_len;
    if (j->mem_len > active) mprotect(j->mem + active, (size_t)(j->mem_len - active), PROT_NONE);
    j->ctx->reserved[0] = active;
    if (!sparse) { j->init_begin = 0; j->init_end = active; }
    refresh_memlim(j->ctx);
    eh_attached(j->ctx, j->vm, j->vm_words, j->image != NULL);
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

/* ---- interpreter -> JIT re-entry bridge (src/vm_bridge.clvr, src/jit_eh.clvr) ---- */

#define CW_CTX_BRIDGE_BUDGET 20u /* JCTX_BRIDGE_BUDGET: stack budget a trampoline entry starts at */
#define CW_CTX_BRIDGE_CHARGE 21u /* JCTX_BRIDGE_CHARGE: its charge against the fast stack window   */
#define CW_CTX_BRIDGE_NEST 22u   /* bridge entries live on this stack                               */
#define CW_BRIDGE_MAX_NEST 32u   /* deeper alternations of interpreted and native frames interpret  */
#define CW_BRIDGE_SAVE 11u       /* BRIDGE_SAVE_WORDS                                               */

/* Let the interpreter call the attached image's native functions (CW_JIT_BRIDGE=0: never). */
static void bridge_mark(CwJit *j) {
    const CwJitImage *img = j->image;
    uint64_t *vm = j->vm;
    if (!img || j->vm_words <= OFF_VSTACK || env_long("CW_JIT_BRIDGE", 1) == 0) return;
    uint32_t marked = 0, n = img->meta[CW_META_NFUNCS];
    for (uint64_t f = vm[HDR_NUM_IMPORTED_FUNCS]; f < n && f < CW_JIT_MAX_FUNCS; f++) {
        uint32_t flags = img->meta[CW_META_FLAGS(f)];
        uint64_t sig = vm[OFF_FUNCS + 2u * f + 1u];
        uint32_t np = (sig >> 16) & 0xffffu, nr = (uint32_t)(sig >> 48);
        if ((flags & (CW_FLAG_NATIVE | CW_FLAG_LAZY)) && (np & 255u) == ((flags >> 8) & 255u) &&
            (nr & 255u) == ((flags >> 16) & 255u))
            marked += clever_wasm_bridge_mark(vm, j->vm_words, (uint32_t)f);
    }
    if (marked) clever_wasm_bridge_on(vm, j->vm_words, 1);
}

uint32_t cw_jit_compile(CwJit *j, const uint8_t *wasm, size_t len) {
    if (j->image) {
        clever_wasm_bridge_on(j->vm, j->vm_words, 0);
        eh_attached(j->ctx, j->vm, j->vm_words, 0);
        j->ctx->reserved[CW_CTX_IMAGE] = 0;
        cw_jit_cache_release(j->image);
        j->image = NULL;
    }
    int loaded = wasm && j->loaded == wasm && j->loaded_len == len;
    const CwJitImage *img = (loaded ? cw_jit_cache_get_loaded : cw_jit_cache_get)(wasm, len, j->vm, j->vm_words);
    if (!img) return 22u;
    if (img->status != 0) {
        uint32_t st = img->status;
        cw_jit_cache_release(img);
        return st;
    }
    j->image = img;
    j->ctx->reserved[CW_CTX_IMAGE] = (uintptr_t)img;
    bridge_mark(j);
    eh_attached(j->ctx, j->vm, j->vm_words, 1);
    return 0;
}

void cw_jit_free(CwJit *j) {
    if (j->ctx) {
        cw_guard_remove(j->ctx);
        j->ctx->reserved[CW_CTX_IMAGE] = 0;
    }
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

/* Extended layout: memory k lives in [MX_BASE, MX_BASE + (min(pages, MX_CAP) << lg)) of `mem`
 * (descriptor words 0 base, 1 pages, 3 cap, 4 flags; memory 0's pages in HDR_MEM_PAGES). Nothing
 * past a memory's current size is ever written, so zeroing these ranges zeroes all of `mem`
 * without touching the rest of a large reservation. */
static void zero_ext_memories(CwJit *j) {
    const uint64_t *vm = j->vm;
    uint64_t meta = vm[HDR_MEM_META], n = vm[HDR_NUM_MEMS];
    if (n > 16u || meta == 0 || meta > j->vm_words || 8u * n > j->vm_words - meta) {
        memset(j->mem, 0, (size_t)j->mem_len);
        return;
    }
    for (uint64_t k = 0; k < n; k++) {
        const uint64_t *d = vm + meta + 8u * k;
        uint64_t pages = k ? d[1] : vm[HDR_MEM_PAGES], p = pages < d[3] ? pages : d[3];
        uint64_t base = d[0] < j->mem_len ? d[0] : j->mem_len, room = j->mem_len - base;
        uint64_t bytes = (d[4] & 4u) ? p : (p > room >> 16 ? room : p << 16);
        memset(j->mem + base, 0, (size_t)(bytes < room ? bytes : room));
    }
}

void cw_jit_reset(CwJit *j) {
    CwJitCtx *ctx = j->ctx;
    ctx->reserved[CW_CTX_IMAGE] = 0;
    ctx->reserved[CW_CTX_EH_LIVE] = 0;
    if (j->image) cw_jit_cache_release(j->image);
    j->image = NULL;
    uint64_t active = ctx->reserved[0];
    if (active > j->mem_len) active = j->mem_len;
    if (active > 0) {
#if CW_HOST_LINUX
        /* Release the memfd pages (they read back as zero) instead of dirtying them. */
        if (madvise(j->mem, (size_t)active, MADV_REMOVE))
#endif
        {
            if (j->vm[HDR_MEM_EXT] & 1u) zero_ext_memories(j);
            else memset(j->mem, 0, (size_t)active);
        }
        mprotect(j->mem, (size_t)active, PROT_NONE);
    }
    ctx->reserved[0] = 0;
    j->loaded = NULL;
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
    return (img->meta[CW_META_FLAGS(func)] & (CW_FLAG_NATIVE | CW_FLAG_LAZY)) != 0;
}

uint32_t cw_jit_finish(CwJit *j) {
    return j->image ? lazy_finish(j->image, j->vm, j->vm_words) : 0;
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
    /* Fuel meters interpreted instructions only: a metered call never enters native code. */
    uint32_t bridged = fuel ? clever_wasm_bridge_on(j->vm, j->vm_words, 0) : 0;
    uint32_t rc = clever_wasm_call(j->vm, j->vm_words, mem, j->mem_len, func, nargs ? args : &none, nargs,
                                   nargs, fuel ? fuel : UINT64_MAX, out, out_len);
    if (rc == 24u) rc = resume_imports(j->ctx, mem, out, out_len);
    if (bridged) clever_wasm_bridge_on(j->vm, j->vm_words, 1);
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
static __attribute__((noinline)) uint32_t run_tramp_charged(CwJitCtx *ctx, const CwJitImage *img, void *entry, uint64_t charge);

static inline uint32_t run_tramp(CwJitCtx *ctx, const CwJitImage *img, void *entry) {
    uint64_t charge = cw_stack_enter(ctx, ctx->reserved[CW_CTX_BRIDGE_CHARGE]);
    if (__builtin_expect(charge != ctx->reserved[CW_CTX_BRIDGE_CHARGE], 0)) return run_tramp_charged(ctx, img, entry, charge);
    cw_trampoline_fn tramp = (cw_trampoline_fn)(img->code + img->meta[CW_META_FAST_TRAMPOLINE]);
    uint64_t live = ctx->reserved[CW_CTX_EH_LIVE];
    if (__builtin_expect(!live, 1)) return tramp(ctx, entry);
    uint64_t *vm = ctx_vm(ctx);
    if (!vm[live]++) memset(ctx->results, 0, sizeof ctx->results);
    uint32_t rc = tramp(ctx, entry);
    /* References of a finished call are dead; later calls save and scan these words. */
    if (!--vm[live]) memset(ctx->args, 0, sizeof ctx->args);
    return rc;
}

/* An entry near the end of the stack: its fast window is smaller or empty. */
static uint32_t run_tramp_charged(CwJitCtx *ctx, const CwJitImage *img, void *entry, uint64_t charge) {
    cw_trampoline_fn tramp = (cw_trampoline_fn)(img->code + img->meta[CW_META_FAST_TRAMPOLINE]);
    uint64_t live = ctx->reserved[CW_CTX_EH_LIVE], before = ctx->reserved[CW_CTX_BRIDGE_CHARGE], *vm = ctx_vm(ctx);
    if (live && !vm[live]++) memset(ctx->results, 0, sizeof ctx->results);
    ctx->reserved[CW_CTX_BRIDGE_CHARGE] = charge;
    uint32_t rc = tramp(ctx, entry);
    ctx->reserved[CW_CTX_BRIDGE_CHARGE] = before;
    if (live && !--vm[live]) memset(ctx->args, 0, sizeof ctx->args);
    return rc;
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

static inline void pack_args(CwJitCtx *ctx, const uint64_t *args, uint32_t np, uint64_t params) {
    if (!params && np <= 8) { copy_values(ctx->args, args, np); return; }
    unsigned gp = 0, fp = 0, extra = 0;
    for (unsigned k = 0; k < np; ++k) {
        unsigned floating = k < CW_JIT_MAX_PARAMS && ((params >> k) & 1u);
        if (floating && fp < 8) ctx->reserved[27 + fp++] = args[k];
        else if (!floating && gp < 8) ctx->args[gp++] = args[k];
        else ctx->xargs[extra++] = args[k];
    }
}

/* The instance is already running native code below a host callback. Its context still
 * holds the arguments and results of that callback, so put everything back on return. */
static __attribute__((noinline)) uint32_t nested_call(CwJit *j, void *entry, const uint64_t *args,
                                                      uint32_t np, uint64_t *results, uint32_t nr, uint32_t fp, uint64_t params) {
    CwJitCtx *ctx = j->ctx;
    CwJitCtx saved = *ctx;
    const CwJitImage *img = j->image;
    pack_args(ctx, args, np, params);
    ctx->reserved[CW_CTX_IMAGE] = (uintptr_t)img;
    if (!ctx->reserved[CW_CTX_STACK_TOP]) ctx->reserved[CW_CTX_STACK_TOP] = saved.entry_sp;
    uint32_t rc = run_tramp(ctx, img, entry);
    uint64_t out[8];
    if (!rc) collect_results(out, ctx, nr, fp);
    ctx->entry_sp = saved.entry_sp;
    memcpy(ctx->args, saved.args, sizeof ctx->args);
    memcpy(ctx->results, saved.results, sizeof ctx->results);
    memcpy(ctx->xargs, saved.xargs, sizeof ctx->xargs);
    /* Restore the enclosing call’s reserved context, retaining growth. */
    memcpy(ctx->reserved + 1, saved.reserved + 1, 34 * sizeof(uint64_t));
    if (!rc) copy_values(results, out, nr);
    return rc;
}

static inline int canonical(const uint64_t *args, uint32_t np, uint64_t mask) {
    for (unsigned k = 0; mask && k < np; ++k, mask >>= 1)
        if ((mask & 1) && args[k] >> 32) return 0;
    return 1;
}

static inline uint32_t enter(CwJit *j, void *entry, const uint64_t *args, uint32_t np,
                             uint64_t *results, uint32_t nr, uint32_t *nresults, uint32_t fp, uint64_t params) {
    CwJitCtx *ctx = j->ctx;
    const CwJitImage *img = j->image;
    uint32_t rc;
    /* The trampoline records its stack pointer. Zero means no native frame is live. */
    if (__builtin_expect(ctx->entry_sp != 0, 0)) {
        rc = nested_call(j, entry, args, np, results, nr, fp, params);
    } else {
        pack_args(ctx, args, np, params);
        ctx->reserved[CW_CTX_IMAGE] = (uintptr_t)img;
        rc = run_tramp(ctx, img, entry);
        ctx->entry_sp = 0;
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
        out->lazy = (flags & CW_FLAG_LAZY) != 0;
        /* The interpreter preserves all 64 bits of raw local.get arguments.
         * Send noncanonical narrow values through that path. */
        out->i32_mask = (flags >> 24) | img->narrow[sig & (CW_JIT_MAX_TYPES - 1u)];
        out->fp_params = img->fp_params[func];
        out->fp_results = img->fp_results[func];
        if ((np & 255) == ((flags >> 8) & 255) && (nr & 255) == ((flags >> 16) & 255))
            out->entry = img->code + img->meta[CW_META_ENTRY(func)];
        out->direct = cw_pure_entry(flags, np, nr, out->entry);
    }
    return 0;
}

/* A wide signature (wide_sig): the native function finds wide arguments at the base of the value stack
 * and leaves wide results there. An enclosing call may have frames in it, so a nested one interprets. */
static __attribute__((noinline)) uint32_t enter_wide(CwJit *j, const CwJitFn *fn, const uint64_t *args,
                                                     uint64_t *results, uint32_t *nresults) {
    CwJitCtx *ctx = j->ctx;
    uint32_t np = fn->nparams, nr = fn->nresults;
    if (ctx->entry_sp || j->vm[HDR_HOST_FUNC] || np > VM_VSTACK_CAP || nr > VM_VSTACK_CAP || (nr && !results))
        return cw_jit_call_slow(j, fn->func, args, np, 0, results, nresults);
    if (wide_args(np)) memcpy(j->vm + OFF_VSTACK, args, np * sizeof *args);
    else pack_args(ctx, args, np, fn->fp_params);
    ctx->reserved[CW_CTX_IMAGE] = (uintptr_t)j->image;
    uint32_t rc = run_tramp(ctx, j->image, fn->entry);
    ctx->entry_sp = 0;
    if (rc) return rc;
    if (wide_res(nr)) memcpy(results, j->vm + OFF_VSTACK, nr * sizeof *results);
    else collect_results(results, ctx, nr, fn->fp_results);
    if (nresults) *nresults = nr;
    j->vm[HDR_LAST_NRES] = nr;
    return 0;
}

static __attribute__((noinline)) uint32_t call_prepared(CwJit *j, CwJitFn *fn, const uint64_t *args,
                                                        uint32_t nargs, uint64_t *results, uint32_t *nresults) {
    if (fn->entry && nargs == fn->nparams && canonical(args, nargs, fn->i32_mask)) {
        if (__builtin_expect(fn->lazy, 0)) {
            /* Without code space the stub stays, and reports that. */
            lazy_compile(j->image, j->vm, j->vm_words, fn->func, LAZY_DEMAND);
            if (cw_jit_prepare(j, fn->func, fn)) return 22u;
            fn->lazy = 0;
            return cw_jit_call_fn(j, fn, args, nargs, results, nresults);
        }
        if (wide_sig(nargs, fn->nresults)) return enter_wide(j, fn, args, results, nresults);
        return enter(j, fn->entry, args, nargs, results, fn->nresults, nresults, fn->fp_results, fn->fp_params);
    }
    return cw_jit_call_slow(j, fn->func, args, nargs, 0, results, nresults);
}

uint32_t cw_jit_call_fn(CwJit *j, CwJitFn *fn, const uint64_t *args, uint32_t nargs,
                        uint64_t *results, uint32_t *nresults) {
    if (!fn->direct || nargs != fn->nparams) return call_prepared(j, fn, args, nargs, results, nresults);
    /* A pure leaf always returns one value, so publish the count first: only `results` then
     * has to outlive the call. One argument is the common case and gets a straight line. */
    if (__builtin_expect(nargs == 1u, 1)) {
        if ((fn->i32_mask & 1u) && args[0] >> 32) return call_prepared(j, fn, args, nargs, results, nresults);
        if (nresults) *nresults = 1;
        j->vm[HDR_LAST_NRES] = 1;
        results[0] = cw_pure_enter1(fn->direct, args[0]);
        return 0;
    }
    if (!cw_pure_ok(fn, args, nargs)) return call_prepared(j, fn, args, nargs, results, nresults);
    if (nresults) *nresults = 1;
    j->vm[HDR_LAST_NRES] = 1;
    results[0] = cw_pure_many(fn, args, nargs);
    return 0;
}

uint32_t cw_jit_call(CwJit *j, uint32_t func, const uint64_t *args, uint32_t nargs,
                     uint64_t fuel, uint64_t *results, uint32_t *nresults) {
    CwJitFn fn;
    if (!fuel && j->image && cw_jit_prepare(j, func, &fn) == 0 && fn.entry &&
        nargs == fn.nparams && canonical(args, nargs, fn.i32_mask)) {
        if (wide_sig(nargs, fn.nresults)) return enter_wide(j, &fn, args, results, nresults);
        return enter(j, fn.entry, args, nargs, results, fn.nresults, nresults, fn.fp_results, fn.fp_params);
    }
    return cw_jit_call_slow(j, func, args, nargs, fuel, results, nresults);
}

/* bridge_run's interpreter half. Its own frame: below native code the argument copy would be 512
 * bytes of old stack contents, which the collector scans. */
static __attribute__((noinline)) uint32_t bridge_interp(CwJitCtx *ctx, uint64_t *vm, uint8_t *mem, uint32_t f, const uint64_t *args,
                                                        uint32_t np, uint32_t nr, uint32_t budget, uint64_t *res) {
    uint32_t prev = clever_wasm_bridge_on(vm, ctx->vm_words, 0);
    if (wide_sig(np, nr)) {
        uint32_t rc = interp_wide(ctx, vm, mem, f, budget >> CW_BUDGET_SHIFT, budget & CW_BUDGET_DEPTH, np, nr, args, res);
        clever_wasm_bridge_on(vm, ctx->vm_words, prev);
        return rc;
    }
    uint64_t a[CW_JIT_MAX_PARAMS] = {0};
    memcpy(a, args, np * sizeof *a);
    uint32_t rc = clever_wasm_jit_interp_call(vm, ctx->vm_words, mem, ctx->mem_len, f, a, CW_JIT_MAX_PARAMS, np,
                                              budget >> CW_BUDGET_SHIFT, budget & CW_BUDGET_DEPTH, res, 8);
    if (rc == 24u) rc = resume_imports(ctx, mem, res, 8);
    clever_wasm_bridge_on(vm, ctx->vm_words, prev);
    return rc;
}

/* Run function `f` for the bridge: natively at the interpreter's depth and value-stack base when it
 * has an entry and canonical arguments, else in the interpreter with the bridge off (also once
 * CW_BRIDGE_MAX_NEST alternations deep or near the end of this stack). */
static __attribute__((noinline)) uint32_t bridge_run(CwJitCtx *ctx, uint64_t *vm, uint8_t *mem, uint32_t f, const uint64_t *args,
                           uint32_t np, uint32_t nr, uint64_t info, uint64_t *res) {
    const CwJitImage *img = (const CwJitImage *)(uintptr_t)ctx->reserved[CW_CTX_IMAGE];
    uint32_t budget = (uint32_t)info, charge = (uint32_t)(info >> 32) & 0x7fffffffu;
    uint64_t sig = vm[OFF_FUNCS + 2u * f + 1u];
    void *entry = NULL;
    /* A wide half of the signature (wide_sig) stays in the value stack, where `args` points. */
    if (img && f < img->meta[CW_META_NFUNCS] && ctx->reserved[CW_CTX_BRIDGE_NEST] < CW_BRIDGE_MAX_NEST &&
        cw_stack_room(ctx)) {
        uint32_t flags = img->meta[CW_META_FLAGS(f)];
        if (flags & CW_FLAG_LAZY) {
            lazy_compile(img, vm, ctx->vm_words, f, LAZY_DEMAND);
            flags = img->meta[CW_META_FLAGS(f)];
        }
        uint64_t mask = (flags >> 24) | img->narrow[sig & (CW_JIT_MAX_TYPES - 1u)];
        if ((flags & CW_FLAG_NATIVE) && (np & 255u) == ((flags >> 8) & 255u) && (nr & 255u) == ((flags >> 16) & 255u) &&
            (wide_args(np) || canonical(args, np, mask)))
            entry = img->code + img->meta[CW_META_ENTRY(f)];
    }
    if (entry) {
        /* As nested_call: a host callback below may still read its arguments or write its results.
         * Every caller has consumed the overflow arguments before reaching the interpreter. */
        uint64_t entry_sp = ctx->entry_sp, sargs[8], sres[8], sreserved[34];
        memcpy(sargs, ctx->args, sizeof sargs);
        memcpy(sres, ctx->results, sizeof sres);
        memcpy(sreserved, ctx->reserved + 1, sizeof sreserved);
        if (!wide_args(np)) pack_args(ctx, args, np, img->fp_params[f]);
        ctx->reserved[CW_CTX_BRIDGE_BUDGET] = budget;
        ctx->reserved[CW_CTX_BRIDGE_CHARGE] = charge;
        ctx->reserved[CW_CTX_BRIDGE_NEST] = sreserved[CW_CTX_BRIDGE_NEST - 1u] + 1u;
        if (!ctx->reserved[CW_CTX_STACK_TOP]) ctx->reserved[CW_CTX_STACK_TOP] = entry_sp;
        uint32_t rc = run_tramp(ctx, img, entry);
        if (!rc && !wide_res(nr)) collect_results(res, ctx, nr, img->fp_results[f]);
        ctx->entry_sp = entry_sp;
        memcpy(ctx->args, sargs, sizeof sargs);
        memcpy(ctx->results, sres, sizeof sres);
        memcpy(ctx->reserved + 1, sreserved, sizeof sreserved);
        return rc;
    }
    return bridge_interp(ctx, vm, mem, f, args, np, nr, budget, res);
}

static __attribute__((noinline)) uint32_t bridge_call(CwJitCtx *ctx, uint64_t *vm, uint8_t *mem, uint64_t *out, uint64_t out_len) {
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
    if (base + np <= VM_VSTACK_CAP && base + nr <= VM_VSTACK_CAP) {
        rc = publish_growth(ctx, 0);
        if (!rc) rc = publish_growth(ctx, bridge_run(ctx, vm, mem, f, vm + OFF_VSTACK + base, np, nr, info, res));
    }
    if (!rc && !wide_res(nr)) memcpy(vm + OFF_VSTACK + base, res, nr * sizeof *res);
    rc = clever_wasm_bridge_leave(vm, ctx->vm_words, save, CW_BRIDGE_SAVE, rc);
    if (rc) {
        vm[HDR_HOST_FUNC] = 0;
        return rc;
    }
    return clever_wasm_resume_host(vm, ctx->vm_words, mem, ctx->mem_len, out, out_len);
}

/* ---- native exception handling (src/jit_eh.clvr) ---- */

/* Collect the exception store and GC arena below native frames: every word of the native stack (callee-saved
 * registers spilled first) up to the outermost trampoline, and of the context, may be a reference.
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
    __asm__ volatile("mov %0, sp" : "=r"(lo));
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

/* A call inside a try_table region: enter the callee's function-table slot `entry` through a fresh
 * trampoline at the caller's stack budget, so that a trap still unwinds to the outermost
 * trampoline (the stub rethrows every status but 12) while an exception returns here. The
 * trampoline reads its arguments from the context and leaves its results there. */
static uint32_t h_eh_call(void *entry, CwJitCtx *ctx, uint64_t budget) {
    const CwJitImage *img = (const CwJitImage *)(uintptr_t)ctx->reserved[CW_CTX_IMAGE];
    if (!img) return 22u;
    uint64_t frames = budget & CW_BUDGET_DEPTH, values = budget >> CW_BUDGET_SHIFT;
    uint64_t entry_sp = ctx->entry_sp, b = ctx->reserved[CW_CTX_BRIDGE_BUDGET], c = ctx->reserved[CW_CTX_BRIDGE_CHARGE];
    uint64_t top = ctx->reserved[CW_CTX_STACK_TOP];
    if (!top) ctx->reserved[CW_CTX_STACK_TOP] = entry_sp;
    ctx->reserved[CW_CTX_BRIDGE_BUDGET] = budget;
    ctx->reserved[CW_CTX_BRIDGE_CHARGE] = cw_stack_enter(ctx, values > 16u * frames ? values : 16u * frames);
    cw_trampoline_fn tramp = (cw_trampoline_fn)(img->code + img->meta[CW_META_FAST_TRAMPOLINE]);
    uint32_t rc = tramp(ctx, entry);
    ctx->entry_sp = entry_sp;
    ctx->reserved[CW_CTX_BRIDGE_BUDGET] = b;
    ctx->reserved[CW_CTX_BRIDGE_CHARGE] = c;
    ctx->reserved[CW_CTX_STACK_TOP] = top;
    return rc;
}
