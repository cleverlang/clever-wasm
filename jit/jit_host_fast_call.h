/* Fast paths between an embedder and native code, shared by both JIT hosts.
 *
 * Trap routing (AArch64). Instances register their linear memory once, at creation. A guard
 * fault is a Wasm trap when its address lies in a registered memory and its PC in that
 * instance's code, so entering native code needs no thread-local state. Nodes are reused but
 * never freed, and a handler reads an instance's context only through a fault address inside
 * that instance's own reservation, which is live for as long as its code can run.
 *
 * Pure leaves. The compiler marks functions that only compute on integer registers
 * (CW_FLAG_PURE, spPureLeaf in src/ir_specialize.clvr): no memory, globals, traps, calls,
 * frame or preserved registers, at most four integer parameters and one integer result.
 * Such a function is entered as an ordinary call, past the stack guard at its entry. It
 * needs no context, no trap frame and no trampoline, and it cannot re-enter the host. */
#ifndef CW_JIT_HOST_FAST_CALL_H
#define CW_JIT_HOST_FAST_CALL_H

#define CW_FLAG_PURE 16u
#define CW_PURE_PARAMS 4u

#if defined(__aarch64__)
#include <stdatomic.h>

#define CW_CTX_IMAGE 1u /* CwJitCtx.reserved[]: the image last entered */

typedef struct CwGuardNode {
    _Atomic uintptr_t mem; /* base of the reservation, 0 while free */
    CwJitCtx *ctx;
    struct CwGuardNode *next;
} CwGuardNode;

static _Atomic(CwGuardNode *) cw_guards;
static pthread_mutex_t cw_guard_lock = PTHREAD_MUTEX_INITIALIZER;

static int cw_guard_add(CwJitCtx *ctx) {
    pthread_mutex_lock(&cw_guard_lock);
    CwGuardNode *n = atomic_load_explicit(&cw_guards, memory_order_relaxed);
    while (n && atomic_load_explicit(&n->mem, memory_order_relaxed)) n = n->next;
    if (n) n->ctx = ctx;
    else if ((n = malloc(sizeof *n))) {
        atomic_init(&n->mem, 0);
        n->ctx = ctx;
        n->next = atomic_load_explicit(&cw_guards, memory_order_relaxed);
        atomic_store_explicit(&cw_guards, n, memory_order_release);
    }
    if (n) atomic_store_explicit(&n->mem, (uintptr_t)ctx->mem, memory_order_release);
    pthread_mutex_unlock(&cw_guard_lock);
    return n ? 0 : -1;
}

static void cw_guard_remove(const CwJitCtx *ctx) {
    pthread_mutex_lock(&cw_guard_lock);
    for (CwGuardNode *n = atomic_load_explicit(&cw_guards, memory_order_relaxed); n; n = n->next)
        if (n->ctx == ctx && atomic_load_explicit(&n->mem, memory_order_relaxed)) {
            atomic_store_explicit(&n->mem, 0, memory_order_release);
            break;
        }
    pthread_mutex_unlock(&cw_guard_lock);
}

/* Async-signal-safe. The context of the instance whose reservation holds `addr`, or NULL. */
static CwJitCtx *cw_guard_find(uintptr_t addr, uintptr_t bytes) {
    for (CwGuardNode *n = atomic_load_explicit(&cw_guards, memory_order_acquire); n; n = n->next) {
        uintptr_t mem = atomic_load_explicit(&n->mem, memory_order_acquire);
        if (mem && addr - mem < bytes) return n->ctx;
    }
    return NULL;
}

#define CW_PURE_SKIP 8u /* cmp sp, x25; b.lo */
static inline uint64_t cw_pure_enter(const void *entry, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    return ((uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t))(uintptr_t)entry)(a, b, c, d);
}
static inline uint64_t cw_pure_enter1(const void *entry, uint64_t a) {
    return ((uint64_t (*)(uint64_t))(uintptr_t)entry)(a);
}
#else
#define CW_PURE_SKIP 9u /* cmp rsp, r13; jb rel32 */
/* JIT arguments are rax, rdi, rsi, rdx; the result is rax. Step over the red zone. */
static inline uint64_t cw_pure_enter(const void *entry, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    __asm__ volatile("leaq -128(%%rsp), %%rsp\n\tcall *%[entry]\n\tleaq 128(%%rsp), %%rsp"
                     : "+a"(a), "+D"(b), "+S"(c), "+d"(d)
                     : [entry] "r"(entry)
                     : "rcx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
                       "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc", "memory");
    return a;
}
static inline uint64_t cw_pure_enter1(const void *entry, uint64_t a) { return cw_pure_enter(entry, a, 0, 0, 0); }
#endif

/* The prepared direct entry, or NULL. `skip` bytes past the native entry point. */
static inline const void *cw_pure_entry(uint32_t flags, uint32_t np, uint32_t nr, const void *entry) {
    return entry && (flags & CW_FLAG_PURE) && np <= CW_PURE_PARAMS && nr == 1u
               ? (const void *)((const uint8_t *)entry + CW_PURE_SKIP)
               : NULL;
}

/* Whether the arguments are canonical (an i32 has a zero high half). Others are left to the
 * interpreter, as on every native path. */
static inline int cw_pure_ok(const CwJitFn *fn, const uint64_t *args, uint32_t nargs) {
    uint64_t m = fn->i32_mask;
    for (uint32_t k = 0; k < CW_PURE_PARAMS && k < nargs; ++k)
        if ((args[k] & -(m >> k & 1u)) >> 32) return 0;
    return 1;
}

static inline uint64_t cw_pure_many(const CwJitFn *fn, const uint64_t *args, uint32_t nargs) {
    uint64_t v[CW_PURE_PARAMS] = {0};
    for (uint32_t k = 0; k < CW_PURE_PARAMS && k < nargs; ++k) v[k] = args[k];
    return cw_pure_enter(fn->direct, v[0], v[1], v[2], v[3]);
}

#endif
