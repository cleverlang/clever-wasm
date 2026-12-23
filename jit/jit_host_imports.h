/* Shared implementation for the ARM64 and x86-64 host translation units. */
#ifndef CW_JIT_HOST_IMPORTS_H
#define CW_JIT_HOST_IMPORTS_H

#define HDR_NUM_IMPORTED_FUNCS 15u
#define HDR_HOST_FUNC 16u
#define HDR_HOST_BASE 17u
#define OFF_FUNCS 68640u   /* src/vm_layout.clvr */
#define OFF_VSTACK 159264u
#define VM_VSTACK_CAP 258048u
#define VM_CSTACK_CAP 16382u
/* The packed stack budget of native code (src/jit_stack.clvr): depth, then value-stack base. */
#define CW_BUDGET_SHIFT 14u
#define CW_BUDGET_DEPTH ((1u << CW_BUDGET_SHIFT) - 1u)
#define CW_STACK_FAST 196608u /* J_STACK_FAST: native bytes below an entry that need no exact check */

/* ---- native stack limit ----
 * Native frames stop CW_STACK_RESERVE bytes above the end of the thread's stack; deeper calls run in
 * the interpreter, whose frames are in the VM workspace. The reserve holds the interpreter itself and
 * host callbacks. */
#define CW_CTX_STACK_LIMIT 25u /* JCTX_STACK_LIMIT */
#define CW_STACK_RESERVE 65536u

typedef struct { uintptr_t lo, hi; } CwStackBounds;
static _Thread_local CwStackBounds cw_stack; /* lo: the limit for native frames */

static __attribute__((noinline)) CwStackBounds cw_stack_find(uintptr_t sp) {
    uintptr_t lo = 0, hi = 0;
#if defined(__APPLE__)
    hi = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
    lo = hi - pthread_get_stacksize_np(pthread_self());
#else
    pthread_attr_t attr;
    if (!pthread_getattr_np(pthread_self(), &attr)) {
        void *base;
        size_t size;
        if (!pthread_attr_getstack(&attr, &base, &size)) lo = (uintptr_t)base, hi = lo + size;
        pthread_attr_destroy(&attr);
    }
#endif
    CwStackBounds b = {lo + CW_STACK_RESERVE, hi};
    if (lo && sp >= lo && sp < hi) return cw_stack = b;
    /* A stack the embedder made (a fiber): its size is unknown, so stay near the entry. */
    b.lo = sp - CW_STACK_RESERVE;
    b.hi = sp;
    return b;
}

/* Publishes the limit for an entry from here. Returns what the entry must charge so that its fast
 * window ends above the limit: zero except near the end of a stack. */
static inline uint64_t cw_stack_enter(CwJitCtx *ctx, uint64_t charge) {
    uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
    CwStackBounds b = cw_stack;
    if (__builtin_expect(sp < b.lo || sp >= b.hi, 0)) b = cw_stack_find(sp);
    ctx->reserved[CW_CTX_STACK_LIMIT] = b.lo;
    /* The trampoline's own frame is below this one, but far less than 4 KiB. */
    uintptr_t end = b.lo + CW_STACK_FAST + 4096u;
    if (__builtin_expect(sp >= end, 1)) return charge;
    uint64_t need = end - sp;
    return need > charge ? need : charge;
}

/* Whether the interpreter should enter native code again. Below the limit every native entry would
 * come straight back to the interpreter, deeper each time. */
static inline int cw_stack_room(const CwJitCtx *ctx) {
    return (uintptr_t)__builtin_frame_address(0) >= ctx->reserved[CW_CTX_STACK_LIMIT] + 16384u;
}

void cw_jit_stack_bounds(void *lo, size_t size) {
    cw_stack = (CwStackBounds){(uintptr_t)lo + CW_STACK_RESERVE, (uintptr_t)lo + size};
}

/* Native code calls the context's callback without testing it. An instance without one
 * has this function, which reports an unsupported import. */
static uint32_t no_host_fn(void *ud, uint32_t f, const uint64_t *args, uint32_t np, uint64_t *results, uint32_t nr) {
    (void)ud, (void)f, (void)args, (void)np, (void)results, (void)nr;
    return 24u;
}

void cw_jit_set_host_fn(CwJit *j, CwHostFn fn, void *ud) {
    j->ctx->h_host_call = fn ? fn : no_host_fn;
    j->ctx->host_ud = ud;
}

/* A function with more parameters than the register ABI carries takes them in its slots of the
 * interpreter's value stack, and one with more results leaves them there (jWideArgs and jWideRes in
 * src/jit_cfg.clvr). The other half of such a signature travels as usual. */
static inline int wide_args(uint32_t np) { return np > CW_JIT_MAX_PARAMS; }
static inline int wide_res(uint32_t nr) { return nr > 8u; }
static inline int wide_sig(uint32_t np, uint32_t nr) { return wide_args(np) || wide_res(nr); }

/* Call an import whose results go to the value stack at `at`. */
static uint32_t call_import_at(CwJitCtx *ctx, uint32_t f, const uint64_t *args, uint64_t *at, uint32_t np, uint32_t nr) {
    uint64_t *res = calloc(nr + 1u, sizeof *res);
    if (!res) return 22u;
    uint32_t rc = ctx->h_host_call(ctx->host_ud, f, args, np, res, nr);
    if (!rc) memcpy(at, res, nr * sizeof *res);
    free(res);
    return rc;
}

/* Imported functions use the same stub as interpreter fallback. */
static uint32_t call_import(CwJitCtx *ctx, uint32_t f, uint64_t fp, uint64_t depth,
                            uint32_t np, uint32_t nr) {
    if (depth > VM_CSTACK_CAP) return 6u;
    if (fp > VM_VSTACK_CAP || np > VM_VSTACK_CAP - fp || nr > VM_VSTACK_CAP - fp) return 7u;
    if (!ctx->h_host_call) return 24u;
    uint64_t *at = (uint64_t *)(void *)ctx + CW_JIT_CTX_WORDS + OFF_VSTACK + fp;
    if (wide_args(np))
        return wide_res(nr) ? call_import_at(ctx, f, at, at, np, nr)
                            : ctx->h_host_call(ctx->host_ud, f, at, np, ctx->results, nr);
    if (np > 8u) {
#ifdef CW_JIT_XARGS
        uint64_t all[CW_JIT_MAX_PARAMS];
        memcpy(all, ctx->args, sizeof ctx->args);
        memcpy(all + 8, ctx->xargs, (np - 8u) * sizeof(uint64_t));
        if (wide_res(nr)) return call_import_at(ctx, f, all, at, np, nr);
        return ctx->h_host_call(ctx->host_ud, f, all, np, ctx->results, nr);
#else
        return 24u;
#endif
    }
    if (wide_res(nr)) return call_import_at(ctx, f, ctx->args, at, np, nr);
    return ctx->h_host_call(ctx->host_ud, f, ctx->args, np, ctx->results, nr);
}

/* Interpreter -> JIT re-entry (each host defines it): the interpreter is suspended at a call of a
 * function the host runs natively. `ctx` is the instance's own context, `mem` the interpreter's
 * view of linear memory. Runs the callee, then resumes or unwinds the interpreter. */
static uint32_t bridge_call(CwJitCtx *ctx, uint64_t *vm, uint8_t *mem, uint64_t *out, uint64_t out_len);

/* Exception store or GC arena full under live native frames (each host defines it): collect
 * conservatively with every word of the native stack and context as a root. mode 2 returns the free
 * exception slots after it; mode 3, for the interpreted instruction waiting for it, returns nonzero
 * to run that instruction again, or its trap code << 32. */
#define CW_HOST_EH_COLLECT 0xFFFFFFFFull /* HDR_HOST_FUNC of an instruction waiting for eh_collect */
static uint64_t eh_collect(CwJitCtx *ctx, uint64_t mode);

/* A start function, metered call or interpreter fallback may itself call imports, or (the bridge)
 * functions compiled natively. Resume the same frame with its remaining fuel, without replaying side
 * effects. `ctx` may be a view of the instance context `real` with the interpreter's memory. */
static uint32_t finish_imports(CwJitCtx *ctx, CwJitCtx *real, uint64_t *vm, uint32_t rc, uint64_t *out,
                               uint64_t out_len) {
    while (rc == 24u && ctx->vm_words >= OFF_VSTACK + VM_VSTACK_CAP && vm[HDR_HOST_FUNC] != 0) {
        uint64_t f = vm[HDR_HOST_FUNC] - 1u, base = vm[HDR_HOST_BASE];
        if (vm[HDR_HOST_FUNC] == CW_HOST_EH_COLLECT) {
            uint64_t got = eh_collect(real, 3);
            if (!got || got >> 32) {
                vm[HDR_HOST_FUNC] = 0;
                return got ? (uint32_t)(got >> 32) : 15u; /* TRAP_EXN_STORE_FULL */
            }
            rc = clever_wasm_resume_host(vm, ctx->vm_words, ctx->mem, ctx->mem_len, out, out_len);
            continue;
        }
        if (f >= vm[HDR_NUM_IMPORTED_FUNCS]) {
            rc = bridge_call(real, vm, ctx->mem, out, out_len);
            continue;
        }
        if (!ctx->h_host_call || f >= 32768u) return 24u;
        uint64_t sig = vm[OFF_FUNCS + 2u * f + 1u];
        uint32_t np = (sig >> 16) & 0xffffu, nr = sig >> 48;
        if (base > VM_VSTACK_CAP || np > VM_VSTACK_CAP - base || nr > VM_VSTACK_CAP - base) return 7u;
        uint64_t *args = vm + OFF_VSTACK + base;
        if (nr > 8u) {
            if ((rc = call_import_at(ctx, (uint32_t)f, args, args, np, nr))) return rc;
            rc = clever_wasm_resume_host(vm, ctx->vm_words, ctx->mem, ctx->mem_len, out, out_len);
            continue;
        }
        rc = ctx->h_host_call(ctx->host_ud, (uint32_t)f, args, np, ctx->results, nr);
        if (rc) return rc;
        memcpy(args, ctx->results, nr * sizeof(uint64_t));
        rc = clever_wasm_resume_host(vm, ctx->vm_words, ctx->mem, ctx->mem_len, out, out_len);
    }
    return rc;
}

#endif
