/* out/jit_test_x86_64: differential driver — verified interpreter vs x86_64 JIT. */
#define _POSIX_C_SOURCE 200809L
#include "x86_64_jit.h"
#include "cw_interp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define HDR_NUM_GLOBALS 3u
#define HDR_MEM_PAGES 5u
#define HDR_NUM_MEMS 27u
#define HDR_MEM_META 28u
#define HDR_MEM_EXT 29u /* bit 0: multi-memory / memory64 / 1-byte-page slots partition mem */
#define OFF_GLOBALS 32u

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

typedef struct {
    uint64_t fuel;
    unsigned iters;
    int require_native;
    unsigned result_width, nranges;
    struct { unsigned width, start, count; } ranges[4];
} Opts;

/* The interpreter returns a canonical NaN. Only fixtures with arithmetic
 * on noncanonical inputs opt in to other quiet payloads. Never infer a
 * floating point type from arbitrary memory or an integer return value. */
static int arithmetic_nan(uint64_t ref, uint64_t got, unsigned width) {
    uint64_t sign = width == 4 ? UINT32_C(0x80000000) : UINT64_C(0x8000000000000000);
    uint64_t quiet = width == 4 ? UINT32_C(0x7fc00000) : UINT64_C(0x7ff8000000000000);
    return (ref & ~sign) == quiet && (got & quiet) == quiet;
}

/* Allow unaligned streams and preserve the exact comparison of every
 * byte outside complete, explicitly typed arithmetic output lanes. */
static int compare_memory(const uint8_t *ref, const uint8_t *got, uint64_t bytes, const Opts *o) {
    if (!memcmp(ref, got, bytes)) return 1;
    for (uint64_t off = 0; off < bytes;) {
        if (ref[off] == got[off]) { off++; continue; }
        unsigned k = 0;
        for (; k < o->nranges; k++) {
            unsigned w = o->ranges[k].width, start = o->ranges[k].start;
            if (off < start || (off - start) / w >= o->ranges[k].count) continue;
            uint64_t base = off - (off - start) % w;
            if (base + w > bytes) continue;
            uint64_t a = 0, b = 0;
            memcpy(&a, ref + base, w);
            memcpy(&b, got + base, w);
            if (!arithmetic_nan(a, b, w)) continue;
            off = base + w;
            break;
        }
        if (k == o->nranges) return 0;
    }
    return 1;
}

/* Opt-in callback for testing global visibility on normal and trapping returns. */
static uint32_t global_callback(void *ud, uint32_t f, const uint64_t *args, uint32_t np,
                                uint64_t *results, uint32_t nr) {
    CwJit *j = ud;
    if (!f && np > 8 && nr == 1) {
        uint64_t hash = 0;
        for (uint32_t k = 0; k < np; ++k) hash = ((hash << 7) | (hash >> 57)) ^ args[k];
        results[0] = hash;
        return 0;
    }
    if (f || np != 1 || nr || !j->vm[HDR_NUM_GLOBALS]) return 24u;
    j->vm[OFF_GLOBALS] ^= UINT64_C(0xfedcba9876543210);
    return args[0] ? 1u : 0u;
}

#include "jit_test_host.h"

static int run_call(CwJit *ji, CwJit *jj, const uint8_t *wasm, size_t len, const char *name,
                    const uint64_t *args, uint32_t nargs, const Opts *o) {
    cw_jit_reset(ji);
    cw_jit_reset(jj);
    uint32_t li = cw_jit_load(ji, wasm, len), lj = cw_jit_load(jj, wasm, len);
    if (li != 0 || lj != 0) {
        printf("%s stage=load status=%u jit_status=%u match=%d\n", name, li, lj, li == lj);
        return li == lj ? 0 : 1;
    }
    uint32_t cst = cw_jit_compile(jj, wasm, len);
    uint32_t func = clever_wasm_find_export(wasm, len, ji->vm, ji->vm_words, (const uint8_t *)name, strlen(name));
    if (func == 0xFFFFFFFFu) {
        printf("%s stage=export status=20\n", name);
        return 2;
    }
    int native = cw_jit_native(jj, func);
    uint64_t ri[8] = {0}, rj[8] = {0};
    uint32_t ni = 0, nj = 0;
    uint32_t si = cw_jit_call(ji, func, args, nargs, o->fuel, ri, &ni);
    uint32_t sj = native_call(jj, func, args, nargs, rj, &nj);
    if (si == 5u) {
        printf("%s status=5 skip=fuel native=%d compile=%u\n", name, native, cst);
        return 0;
    }
    int match = si == sj;
    if (match && si == 0) {
        match = ni == nj;
        for (uint32_t k = 0; match && k < ni && k < 8; k++) match = ri[k] == rj[k] ||
            (k == 0 && o->result_width && arithmetic_nan(ri[k], rj[k], o->result_width));
    }
    uint64_t pi = ji->vm[HDR_MEM_PAGES], pj = jj->vm[HDR_MEM_PAGES];
    int mem_match = pi == pj;
    if (mem_match) {
        uint64_t bytes = pi * 65536u;
        if (bytes > ji->mem_len || pi > 65536u) bytes = ji->mem_len;
        if (ji->vm[HDR_MEM_EXT] & 1u) {
            /* Every memory's slot and descriptor (pages, cap, base, ...): compare all of mem. */
            uint64_t meta = ji->vm[HDR_MEM_META], n = ji->vm[HDR_NUM_MEMS];
            bytes = ji->mem_len;
            mem_match = meta == jj->vm[HDR_MEM_META] && n == jj->vm[HDR_NUM_MEMS] && n <= 16u &&
                        meta + 8u * n <= ji->vm_words && !memcmp(ji->vm + meta, jj->vm + meta, n * 64u);
        }
        mem_match = mem_match && compare_memory(ji->mem, jj->mem, bytes, o);
    }
    uint64_t ng = ji->vm[HDR_NUM_GLOBALS];
    int glob_match = ng == jj->vm[HDR_NUM_GLOBALS] &&
                     !memcmp(ji->vm + OFF_GLOBALS, jj->vm + OFF_GLOBALS, (ng > 512 ? 512 : ng) * 8u);
    int all = match && mem_match && glob_match && (!o->require_native || native);
    printf("%s status=%u nres=%u res=", name, sj, nj);
    for (uint32_t k = 0; k < nj && k < 8; k++) printf("%s%llu", k ? "," : "", (unsigned long long)rj[k]);
    printf(" interp_status=%u interp_res=", si);
    for (uint32_t k = 0; k < ni && k < 8; k++) printf("%s%llu", k ? "," : "", (unsigned long long)ri[k]);
    printf(" native=%d compile=%u match=%d mem=%d globals=%d", native, cst, all, mem_match, glob_match);
    if (o->iters) {
        uint64_t *ti = calloc(o->iters, 8), *tj = calloc(o->iters, 8);
        for (unsigned it = 0; it < o->iters; it++) {
            uint64_t t0 = now_ns();
            cw_jit_call(ji, func, args, nargs, UINT64_MAX, ri, &ni);
            uint64_t t1 = now_ns();
            cw_jit_call(jj, func, args, nargs, 0, rj, &nj);
            uint64_t t2 = now_ns();
            ti[it] = t1 - t0;
            tj[it] = t2 - t1;
        }
        qsort(ti, o->iters, 8, cmp_u64);
        qsort(tj, o->iters, 8, cmp_u64);
        printf(" interp_us=%.3f jit_us=%.3f", ti[o->iters / 2] / 1000.0, tj[o->iters / 2] / 1000.0);
        free(ti);
        free(tj);
    }
    printf("\n");
    return all ? 0 : 1;
}

int main(int argc, char **argv) {
    Opts o = {.fuel = 50000000ull};
    int batch = 0, a = 1;
    while (a < argc && !strncmp(argv[a], "--", 2)) {
        if (!strcmp(argv[a], "--fuel") && a + 1 < argc) o.fuel = strtoull(argv[++a], NULL, 0);
        else if (!strcmp(argv[a], "--iters") && a + 1 < argc) o.iters = (unsigned)strtoul(argv[++a], NULL, 0);
        else if (!strcmp(argv[a], "--require-native")) o.require_native = 1;
        else if (!strcmp(argv[a], "--batch")) batch = 1;
        else {
            fprintf(stderr, "unknown option %s\n", argv[a]);
            return 2;
        }
        a++;
    }
    if (argc - a < (batch ? 1 : 2)) {
        fprintf(stderr, "usage: %s [--fuel N] [--iters N] [--require-native] <file.wasm> <export> [args...]\n"
                        "       %s [--fuel N] [--require-native] --batch <file.wasm> < calls\n", argv[0], argv[0]);
        return 2;
    }
    size_t len = 0;
    uint8_t *wasm = read_file(argv[a], &len);
    if (!wasm) {
        fprintf(stderr, "cannot read %s\n", argv[a]);
        return 2;
    }
    CwJit ji, jj;
    if (cw_jit_init(&ji, CW_JIT_DEFAULT_VM_WORDS, CW_JIT_DEFAULT_MEM_BYTES) ||
        cw_jit_init(&jj, CW_JIT_DEFAULT_VM_WORDS, CW_JIT_DEFAULT_MEM_BYTES)) {
        fprintf(stderr, "out of memory\n");
        return 2;
    }
    const char *callback = getenv("CW_TEST_GLOBAL_CALLBACK");
    if (callback) {
        CwHostFn fn = *callback == '2' ? specialize_callback : global_callback;
        test_wasm = wasm;
        test_wasm_len = len;
        cw_jit_set_host_fn(&ji, fn, &ji);
        cw_jit_set_host_fn(&jj, fn, &jj);
    }
    int worst = 0;
    if (!batch) {
        uint64_t args[CW_JIT_MAX_PARAMS] = {0};
        uint32_t nargs = 0;
        for (int i = a + 2; i < argc && nargs < CW_JIT_MAX_PARAMS; i++) args[nargs++] = strtoull(argv[i], NULL, 0);
        worst = run_call(&ji, &jj, wasm, len, argv[a + 1], args, nargs, &o);
    } else {
        char line[4096];
        unsigned calls = 0, bad = 0;
        while (fgets(line, sizeof line, stdin)) {
            char *tok[CW_JIT_MAX_PARAMS + 8];
            int nt = 0;
            for (char *t = strtok(line, " \t\r\n"); t && nt < (int)CW_JIT_MAX_PARAMS + 8; t = strtok(NULL, " \t\r\n")) tok[nt++] = t;
            if (nt == 0 || tok[0][0] == '#') continue;
            uint64_t args[CW_JIT_MAX_PARAMS] = {0};
            uint32_t nargs = 0;
            o.nranges = o.result_width = 0;
            for (int i = 1; i < nt; i++) {
                if (tok[i][0] != '@') {
                    if (nargs == CW_JIT_MAX_PARAMS) return 2;
                    args[nargs++] = strtoull(tok[i], NULL, 0);
                    continue;
                }
                unsigned w, start, count, k = o.nranges;
                if (sscanf(tok[i], "@%u,%u,%u", &w, &start, &count) != 3 ||
                    (w != 4 && w != 8) || k >= 4) return 2;
                if (!count) { o.result_width = w; continue; }
                o.ranges[k].width = w;
                o.ranges[k].start = start;
                o.ranges[k].count = count;
                o.nranges++;
            }
            int r = run_call(&ji, &jj, wasm, len, tok[0], args, nargs, &o);
            calls++;
            if (r) bad++;
            if (r > worst) worst = r;
        }
        printf("batch calls=%u disagreements=%u\n", calls, bad);
    }
    cw_jit_free(&ji);
    cw_jit_free(&jj);
    cw_jit_cache_clear();
    free(wasm);
    return worst;
}
