/* out/jit_bench_x86_64: median wall-clock latency of one export under the x86_64 JIT. */
#define _POSIX_C_SOURCE 200809L
#include "x86_64_jit.h"
#include "cw_interp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc(n > 0 ? (size_t)n : 1);
    if (buf && n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *len = (size_t)(n > 0 ? n : 0);
    return buf;
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static uint64_t warmup_ns = 0;

static uint64_t median_run(CwJit *j, uint32_t func, const uint64_t *args, uint32_t nargs, uint64_t fuel,
                           unsigned iters, uint64_t *res, uint32_t *status) {
    uint64_t *t = calloc(iters ? iters : 1, 8);
    uint32_t nr = 0;
    uint64_t w0 = now_ns();
    for (unsigned w = 0; w < 3 || now_ns() - w0 < warmup_ns; w++) *status = cw_jit_call(j, func, args, nargs, fuel, res, &nr);
    for (unsigned i = 0; i < iters; i++) {
        uint64_t t0 = now_ns();
        *status = cw_jit_call(j, func, args, nargs, fuel, res, &nr);
        t[i] = now_ns() - t0;
    }
    qsort(t, iters, 8, cmp_u64);
    uint64_t m = t[iters / 2];
    free(t);
    return m;
}

/* Optional typed identity import for measuring the SysV host boundary. */
static uint32_t identity(void *ud, uint32_t f, const uint64_t *args, uint32_t np, uint64_t *out, uint32_t nr) {
    (void)ud;
    if (f || np != 1 || nr != 1) return 24u;
    out[0] = args[0];
    return 0;
}

int main(int argc, char **argv) {
    int no_interp = 0, host_identity = 0, a = 1;
    const char *dump = NULL;
    uint64_t start_fuel = 100000000ull;
    for (;;) {
        if (a < argc && !strcmp(argv[a], "--host-identity")) {
            host_identity = 1;
            a++;
        } else if (a < argc && !strcmp(argv[a], "--no-interp")) {
            no_interp = 1;
            a++;
        } else if (a + 1 < argc && !strcmp(argv[a], "--start-fuel")) {
            start_fuel = strtoull(argv[a + 1], NULL, 0);
            a += 2;
        } else if (a + 1 < argc && !strcmp(argv[a], "--warmup-ms")) {
            warmup_ns = strtoull(argv[a + 1], NULL, 0) * 1000000ull;
            a += 2;
        } else if (a + 1 < argc && !strcmp(argv[a], "--dump")) {
            dump = argv[a + 1];
            a += 2;
        } else {
            break;
        }
    }
    if (argc - a < 3) {
        fprintf(stderr, "usage: %s [--no-interp] [--host-identity] [--start-fuel N] [--warmup-ms N] [--dump FILE] <file.wasm> <export> <iters> [args...]\n", argv[0]);
        return 2;
    }
    size_t len = 0;
    uint8_t *wasm = read_file(argv[a], &len);
    if (!wasm) return 2;
    const char *name = argv[a + 1];
    unsigned iters = (unsigned)strtoul(argv[a + 2], NULL, 0);
    if (!iters) iters = 1;
    uint64_t args[CW_JIT_MAX_PARAMS] = {0};
    uint32_t nargs = 0;
    for (int i = a + 3; i < argc && nargs < CW_JIT_MAX_PARAMS; i++) args[nargs++] = strtoull(argv[i], NULL, 0);
    CwJit jj, ji;
    if (cw_jit_init(&jj, CW_JIT_DEFAULT_VM_WORDS, (128ull << 20)) ||
        cw_jit_init(&ji, CW_JIT_DEFAULT_VM_WORDS, (128ull << 20)))
        return 2;
    if (host_identity) {
        cw_jit_set_host_fn(&jj, identity, NULL);
        cw_jit_set_host_fn(&ji, identity, NULL);
    }
    uint32_t load = cw_jit_load_with_start_fuel(&jj, wasm, len, start_fuel);
    if (!load && !no_interp) load = cw_jit_load_with_start_fuel(&ji, wasm, len, start_fuel);
    if (load) {
        fprintf(stderr, "load status=%u\n", load);
        return 2;
    }
    uint64_t c0 = now_ns();
    uint32_t cst = cw_jit_compile(&jj, wasm, len);
    uint64_t compile_ns = now_ns() - c0;
    uint32_t func = clever_wasm_find_export(wasm, len, jj.vm, jj.vm_words, (const uint8_t *)name, strlen(name));
    if (func == 0xFFFFFFFFu) return 2;
    if (dump && jj.image) {
        FILE *f = fopen(dump, "wb");
        if (!f) return 2;
        fwrite(jj.image->code, 1, jj.image->meta[CW_META_BYTES], f);
        fclose(f);
        for (uint32_t k = 0; k < jj.image->meta[CW_META_NFUNCS]; k++)
            printf("func %u entry=%u flags=0x%x\n", k, jj.image->meta[CW_META_ENTRY(k)], jj.image->meta[CW_META_FLAGS(k)]);
        printf("trampoline=%u functab=%u bytes=%u\n", jj.image->meta[CW_META_TRAMPOLINE], jj.image->meta[CW_META_FUNCTAB],
               jj.image->meta[CW_META_BYTES]);
    }
    uint64_t rj[8] = {0}, ri[8] = {0};
    uint32_t sj = 0, si = 0;
    uint64_t tj = median_run(&jj, func, args, nargs, 0, iters, rj, &sj);
    warmup_ns = 0;
    uint64_t ti = no_interp ? 0 : median_run(&ji, func, args, nargs, UINT64_MAX, iters < 5 ? iters : 5, ri, &si);
    printf("jit_ns=%llu interp_ns=%llu res=%llu status=%u interp_res=%llu native=%d compile_status=%u compile_ns=%llu code_bytes=%u native_funcs=%u funcs=%u\n",
           (unsigned long long)tj, (unsigned long long)ti, (unsigned long long)rj[0], sj,
           (unsigned long long)ri[0], cw_jit_native(&jj, func), cst, (unsigned long long)compile_ns,
           jj.image ? jj.image->meta[CW_META_BYTES] : 0u,
           jj.image ? jj.image->meta[CW_META_NATIVE] : 0u, jj.image ? jj.image->meta[CW_META_NFUNCS] : 0u);
    cw_jit_free(&jj);
    cw_jit_free(&ji);
    free(wasm);
    return 0;
}
