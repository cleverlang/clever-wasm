/* Shared implementation for the ARM64 and x86-64 host translation units. */
#ifndef CW_JIT_HOST_IMPORTS_H
#define CW_JIT_HOST_IMPORTS_H

#define HDR_NUM_IMPORTED_FUNCS 15u
#define HDR_HOST_FUNC 16u
#define HDR_HOST_BASE 17u
#define OFF_FUNCS 16928u
#define OFF_VSTACK 84000u
#define VM_VSTACK_CAP 16384u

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

/* A function with more parameters or results than the register ABI carries takes and returns them in
 * its slots of the interpreter's value stack (jWideSig in src/jit_cfg.clvr). */
static inline int wide_sig(uint32_t np, uint32_t nr) { return np > CW_JIT_MAX_PARAMS || nr > 8u; }

/* Call an import whose arguments and results live in the value stack at `at`. */
static uint32_t call_import_at(CwJitCtx *ctx, uint32_t f, uint64_t *at, uint32_t np, uint32_t nr) {
    uint64_t *res = calloc(nr + 1u, sizeof *res);
    if (!res) return 22u;
    uint32_t rc = ctx->h_host_call(ctx->host_ud, f, at, np, res, nr);
    if (!rc) memcpy(at, res, nr * sizeof *res);
    free(res);
    return rc;
}

/* Imported functions use the same stub as interpreter fallback. */
static uint32_t call_import(CwJitCtx *ctx, uint32_t f, uint64_t fp, uint64_t depth,
                            uint32_t np, uint32_t nr) {
    if (depth > 1024u) return 6u;
    if (fp > VM_VSTACK_CAP || np > VM_VSTACK_CAP - fp || nr > VM_VSTACK_CAP - fp) return 7u;
    if (!ctx->h_host_call) return 24u;
    if (wide_sig(np, nr)) return call_import_at(ctx, f, (uint64_t *)(void *)ctx + CW_JIT_CTX_WORDS + OFF_VSTACK + fp, np, nr);
    if (np > 8u) {
#ifdef CW_JIT_XARGS
        if (np > CW_JIT_MAX_PARAMS) return 24u;
        uint64_t all[CW_JIT_MAX_PARAMS];
        memcpy(all, ctx->args, sizeof ctx->args);
        memcpy(all + 8, ctx->xargs, (np - 8u) * sizeof(uint64_t));
        return ctx->h_host_call(ctx->host_ud, f, all, np, ctx->results, nr);
#else
        return 24u;
#endif
    }
    return ctx->h_host_call(ctx->host_ud, f, ctx->args, np, ctx->results, nr);
}

/* Interpreter -> JIT re-entry (each host defines it): the interpreter is suspended at a call of a
 * function the host runs natively. `ctx` is the instance's own context, `mem` the interpreter's
 * view of linear memory. Runs the callee, then resumes or unwinds the interpreter. */
static uint32_t bridge_call(CwJitCtx *ctx, uint64_t *vm, uint8_t *mem, uint64_t *out, uint64_t out_len);

/* Exception store full under live native frames (each host defines it): collect conservatively
 * with every word of the native stack and context as a root. Returns the free slots after it. */
#define CW_HOST_EH_COLLECT 0xFFFFFFFFull /* HDR_HOST_FUNC of a throw waiting for eh_collect */
static uint64_t eh_collect(CwJitCtx *ctx);

/* A start function, metered call or interpreter fallback may itself call imports, or (the bridge)
 * functions compiled natively. Resume the same frame with its remaining fuel, without replaying side
 * effects. `ctx` may be a view of the instance context `real` with the interpreter's memory. */
static uint32_t finish_imports(CwJitCtx *ctx, CwJitCtx *real, uint64_t *vm, uint32_t rc, uint64_t *out,
                               uint64_t out_len) {
    while (rc == 24u && ctx->vm_words >= OFF_VSTACK + VM_VSTACK_CAP && vm[HDR_HOST_FUNC] != 0) {
        uint64_t f = vm[HDR_HOST_FUNC] - 1u, base = vm[HDR_HOST_BASE];
        if (vm[HDR_HOST_FUNC] == CW_HOST_EH_COLLECT) {
            if (!eh_collect(real)) return 15u; /* TRAP_EXN_STORE_FULL */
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
            if ((rc = call_import_at(ctx, (uint32_t)f, args, np, nr))) return rc;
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
