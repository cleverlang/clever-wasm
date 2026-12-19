/* Wasm 3.0 gc / stack-switching runtime thunk of native code (Track W3-4), shared by the ARM64
 * (jit_host.c) and x86-64 (jit_host_x86_64.c) hosts.
 *
 * Native code stores the operands of an OP_GC / OP_CONT instruction it runs through the runtime
 * to ctx->xargs and calls ctx->reserved[18] = h_gc(pc word, budget, ctx), which returns
 * (status, value) in x0, x1 / rax, rdx. The verified runtime (src/jit_w3_gc.clvr) executes the
 * very instruction the interpreter would; the thunk only supplies what Clever code cannot see:
 *
 *   roots   Objects move when the arena is compacted, handles never do. The references native
 *           frames hold are found conservatively: callee-saved registers and every word of the
 *           machine stack from here to the outermost trampoline that carries a gc or exception tag
 *           (all native frames, including those below a nested host call; the same bounds as
 *           eh_collect, valid on any stack). Caller-saved values live across
 *           the call were spilled to the stack by the native code.
 *   collect An allocation that finds the arena full returns 28 with nothing changed: collect
 *           with the roots and run the instruction once more.
 *   resume  A resume runs interpreter code (the continuation), which may call imports, grow
 *           memory or collect: it gets the roots up front and the interpreter's memory view.
 *   throw   An exception the continuation lets escape is trap 12. Inside a try_table region the
 *           code asks (CW_GC_GUARD_FLAG) for it in JCTX_EH_STATUS instead, like a guarded call.
 *   homes   An instruction with more operands or results than xargs holds leaves them in its native
 *           frame (CW_GC_HOMES_FLAG): xargs[0] is their address and xargs[1] how many words there are.
 *
 * The including host defines CW_GC_FN(name) (its exports' prefix), cw_gc_enter (the memory view
 * the interpreter runs on, NULL on failure) and cw_gc_leave (finish pending imports, publish
 * memory growth). */
#ifndef CW_JIT_W3_GC_HOST_H
#define CW_JIT_W3_GC_HOST_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define CW_CTX_GC 18u                      /* CwJitCtx.reserved[18]: h_gc (W3GC_CTX_H_GC = 344) */
#define CW_GC_ROOTS_FLAG (1ull << 32)      /* W3GC_ROOTS: a resume, scan roots first */
#define CW_GC_GUARD_FLAG (1ull << 33)      /* W3GC_GUARDED: report an exception in JCTX_EH_STATUS */
#define CW_GC_HOMES_FLAG (1ull << 34)      /* W3GC_HOMES: the words are in the native frame */
#define CW_GC_EH_STATUS 4u                 /* JCTX_EH_STATUS */
#define CW_GC_UNCAUGHT 12u                 /* TRAP_UNCAUGHT_EXN */
#define CW_GC_HEAP_FULL 28u                /* TRAP_GC_HEAP_FULL */
#define CW_GC_ROOTS 1024u

typedef struct {
    uint64_t rc, val;
} CwGcRet;

static inline int cw_gc_is_ref(uint64_t v) {
    uint32_t tag = (uint32_t)(v >> 32);
    return tag == 0x47435245u /* GC_REF_TAG */ || tag == 0x45584E00u /* EXN_REF_TAG */;
}

/* Store at most cap roots; return how many
 * there are. */
__attribute__((noinline, no_sanitize_address))
static size_t cw_gc_scan(const CwJitCtx *ctx, uint64_t *roots, size_t cap) {
    uint64_t regs[12];
#if defined(__aarch64__)
    __asm__ volatile("stp x19, x20, [%0, #0]\n\tstp x21, x22, [%0, #16]\n\tstp x23, x24, [%0, #32]\n\t"
                     "stp x25, x26, [%0, #48]\n\tstp x27, x28, [%0, #64]\n\tstp x29, x30, [%0, #80]"
                     : : "r"(regs) : "memory");
    const size_t nregs = 12;
#elif defined(__x86_64__)
    __asm__ volatile("movq %%rbx, 0(%0)\n\tmovq %%rbp, 8(%0)\n\tmovq %%r12, 16(%0)\n\t"
                     "movq %%r13, 24(%0)\n\tmovq %%r14, 32(%0)\n\tmovq %%r15, 40(%0)"
                     : : "r"(regs) : "memory");
    const size_t nregs = 6;
#else
#error "cw_gc_scan: unsupported architecture"
#endif
    size_t n = 0;
#define CW_GC_TAKE(v)                                                                              \
    do {                                                                                           \
        uint64_t w_ = (v);                                                                         \
        if (cw_gc_is_ref(w_)) {                                                                    \
            if (n < cap) roots[n] = w_;                                                            \
            n++;                                                                                   \
        }                                                                                          \
    } while (0)
    for (size_t k = 0; k < nregs; k++) CW_GC_TAKE(regs[k]);
    /* Not xargs: the operands are on the value stack by now, older words are dead. */
    for (size_t k = 0; k < 8u; k++) {
        CW_GC_TAKE(ctx->args[k]);
        CW_GC_TAKE(ctx->results[k]);
    }
    for (size_t k = 0; k < 9u; k++) CW_GC_TAKE(ctx->reserved[CW_CTX_EH_PAYLOAD + k]);
    volatile uint64_t marker = 0;
    uintptr_t lo = (uintptr_t)&marker & ~(uintptr_t)7u, hi = ctx->reserved[CW_CTX_STACK_TOP] ? ctx->reserved[CW_CTX_STACK_TOP] : ctx->entry_sp;
    for (uintptr_t p = lo; p + 8u <= hi; p += 8u) CW_GC_TAKE(*(const volatile uint64_t *)p);
#undef CW_GC_TAKE
    return n;
}

/* Roots on their way to the runtime, which reads them before it runs anything else. Not a stack
 * array: during a resume its unused words would be scanned as roots of what used the stack before. */
static _Thread_local uint64_t cw_gc_buf[CW_GC_ROOTS];

/* The roots in `buf` (CW_GC_ROOTS words) or a heap block (*out != buf; NULL on failure). */
__attribute__((noinline))
static size_t cw_gc_roots(const CwJitCtx *ctx, uint64_t *buf, uint64_t **out) {
    size_t n = cw_gc_scan(ctx, buf, CW_GC_ROOTS);
    *out = buf;
    for (int tries = 0; n > CW_GC_ROOTS && tries < 4; tries++) {
        if (*out != buf) free(*out);
        size_t cap = n + n / 2u + 64u;
        *out = malloc(cap * sizeof(uint64_t));
        if (!*out) return 0;
        n = cw_gc_scan(ctx, *out, cap);
        if (n <= cap) return n;
    }
    return n <= CW_GC_ROOTS || *out != buf ? n : 0;
}

/* The arena is full, or a resume: the paths that need the roots. */
__attribute__((noinline))
static uint32_t cw_gc_slow(CwJitCtx *ctx, uint64_t pcw, uint64_t budget, uint32_t rc, uint64_t *args, uint64_t nargs) {
    uint64_t *vm = ctx_vm(ctx);
    uint64_t *buf = cw_gc_buf;
    uint64_t *roots = NULL;
    size_t n = cw_gc_roots(ctx, buf, &roots);
    if (!roots) return 22u;
    if ((pcw & CW_GC_ROOTS_FLAG) == 0) {
        CW_GC_FN(gc_collect)(vm, ctx->vm_words, pcw, budget, roots, n);
        uint64_t none = 0;
        rc = CW_GC_FN(gc_call)(vm, ctx->vm_words, ctx->mem, ctx->mem_len, pcw, budget, args,
                               nargs, &none, 0);
    } else {
        uint8_t *mem = cw_gc_enter(ctx);
        rc = mem ? CW_GC_FN(gc_call)(vm, ctx->vm_words, mem, ctx->mem_len, pcw, budget, args,
                                     nargs, roots, n)
                 : 22u;
        if (mem) rc = cw_gc_leave(ctx, mem, rc, args, nargs);
        rc = CW_GC_FN(gc_finish)(vm, ctx->vm_words, pcw, budget, args, nargs, rc);
    }
    if (roots != buf) free(roots);
    return rc;
}

static CwGcRet h_gc(uint64_t pcw, uint64_t budget, CwJitCtx *ctx) {
    uint32_t rc = CW_GC_HEAP_FULL;
    int homes = (pcw & CW_GC_HOMES_FLAG) != 0;
    uint64_t *args = homes ? (uint64_t *)(uintptr_t)ctx->xargs[0] : ctx->xargs;
    uint64_t nargs = homes ? ctx->xargs[1] : CW_JIT_MAX_PARAMS;
    if ((pcw & CW_GC_ROOTS_FLAG) == 0) {
        uint64_t none = 0;
        rc = CW_GC_FN(gc_call)(ctx_vm(ctx), ctx->vm_words, ctx->mem, ctx->mem_len, pcw, budget, args,
                               nargs, &none, 0);
    }
    if (rc == CW_GC_HEAP_FULL) rc = cw_gc_slow(ctx, pcw, budget, rc, args, nargs);
    if (rc == CW_GC_UNCAUGHT && (pcw & CW_GC_GUARD_FLAG)) {
        ctx->reserved[CW_GC_EH_STATUS] = rc; /* the code dispatches to its handlers next */
        args[0] = rc = 0;
    }
    CwGcRet r = {rc, args[0]};
    return r;
}

#endif
