/* Batch driver of tools/wasm_smith_fuzz.py: validator, verified interpreter and the JIT of this machine.
 *
 *   smith_diff <plan> [fuel]
 *
 * Plan lines:
 *   M <id> <file.wasm>                       validate the module and load it once on both engines
 *   V <id> <file.wasm>                       validate only
 *   I <ordinal> <params>:<results>           function import: one letter per value (i l f d)
 *   C <call id> <export name in hex> [u64...]  call on two fresh instances of the last M module
 * Output lines (one per plan line, `B <id>` precedes each module so that a crash names it):
 *   M <id> validate=N load=N jit_load=N compile=N natives=N funcs=N
 *   V <id> validate=N
 *   C <call id> si=N sj=N native=N mem=crc32 pages=N globals=hex,... res=hex,... [DIFF=what]
 *
 * The interpreter runs fuel metered; a call on which it runs out of fuel (status 5) is not compared
 * and not run on the JIT. Every other call must agree on status, results, linear memory, memory
 * size and globals. Trapping calls compare memory and globals too. */
#define _DARWIN_C_SOURCE
#define _GNU_SOURCE
#if defined(__x86_64__)
#include "x86_64_jit.h"
#else
#include "arm64_jit.h"
#endif
#include "cw_interp.h"
#ifndef CW_FLAG_PURE
#define CW_FLAG_PURE 16u /* jit/jit_host_fast_call.h */
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <zlib.h>

enum { HDR_NUM_GLOBALS = 3, HDR_MEM_PAGES = 5, OFF_GLOBALS = 32, MAX_IO = 2048, MAX_IMPORTS = 64 };

static char import_params[MAX_IMPORTS][32], import_results[MAX_IMPORTS][32];

/* The host side of `env` functions; tests/fuzz/smith_v8.mjs has the same arithmetic. */
static uint32_t host_fn(void *ud, uint32_t f, const uint64_t *args, uint32_t np, uint64_t *res, uint32_t nr) {
    (void)ud;
    uint32_t acc = f + 1u;
    if (f >= MAX_IMPORTS || np > 31 || nr > 31) return 1u;
    for (uint32_t i = 0; i < np; i++) {
        uint64_t a = args[i]; /* NaN payloads are not visible to a JavaScript host: canonicalize */
        if (import_params[f][i] == 'f' && (a & 0x7FFFFFFFu) > 0x7F800000u) a = 0x7FC00000u;
        if (import_params[f][i] == 'd' && (a & INT64_MAX) > 0x7FF0000000000000u) a = 0x7FF8000000000000u;
        acc = acc * 31u + (uint32_t)(a ^ (a >> 32));
    }
    for (uint32_t i = 0; i < nr; i++) {
        char t = import_results[f][i];
        uint32_t v = acc + i;
        if (t == 'f') {
            float x = (float)(v & 0xFFFFu);
            uint32_t b;
            memcpy(&b, &x, 4);
            res[i] = b;
        } else if (t == 'd') {
            double x = (double)(v & 0xFFFFu);
            memcpy(&res[i], &x, 8);
        } else {
            res[i] = v;
        }
    }
    if ((acc & 63u) == 63u) return 1u;
    return 0;
}

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc(n > 0 ? (size_t)n : 1); /* exact size: ASan sees any over-read */
    if (buf && n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *len = (size_t)(n > 0 ? n : 0);
    return buf;
}

static size_t unhex(const char *s, uint8_t *out, size_t cap) {
    size_t n = 0;
    for (; s[0] && s[1] && n < cap; s += 2) {
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1) break;
        out[n++] = (uint8_t)v;
    }
    return n;
}

static CwJit ji, jj;
static uint8_t *wasm;
static size_t len;

static void do_module(const char *id, const char *path) {
    free(wasm);
    wasm = read_file(path, &len);
    if (!wasm) {
        printf("M %s error=read\n", id);
        return;
    }
    uint32_t v = clever_wasm_validate(wasm, len), a = 999, b = 999, c = 999, natives = 0, funcs = 0, pures = 0;
    cw_jit_reset(&ji);
    cw_jit_reset(&jj);
    if (v == 0) {
        a = cw_jit_load(&ji, wasm, len);
        b = cw_jit_load(&jj, wasm, len);
        if (b == 0) {
            c = cw_jit_compile(&jj, wasm, len);
            if (c == 0) {
                funcs = jj.image->meta[CW_META_NFUNCS];
                for (uint32_t f = 0; f < funcs; f++) {
                    natives += (uint32_t)cw_jit_native(&jj, f);
                    pures += (jj.image->meta[CW_META_FLAGS(f)] & CW_FLAG_PURE) != 0;
                }
            }
        }
    }
    printf("M %s validate=%u load=%u jit_load=%u compile=%u natives=%u funcs=%u pures=%u\n", id, v, a, b, c, natives, funcs, pures);
}

static void do_call(const char *id, const char *hex, const uint64_t *args, uint32_t na, uint64_t fuel) {
    static uint64_t ri[MAX_IO], rj[MAX_IO];
    uint8_t name[2048];
    size_t nl = unhex(hex, name, sizeof name);
    memset(ri, 0, sizeof ri);
    memset(rj, 0, sizeof rj);
    cw_jit_reset(&ji);
    cw_jit_reset(&jj);
    uint32_t a = cw_jit_load(&ji, wasm, len), b = cw_jit_load(&jj, wasm, len);
    if (a || b) {
        printf("C %s load=%u jit_load=%u%s\n", id, a, b, a == b ? "" : " DIFF=load");
        return;
    }
    cw_jit_compile(&jj, wasm, len);
    uint32_t func = clever_wasm_find_export(wasm, len, ji.vm, ji.vm_words, name, nl);
    if (func == 0xFFFFFFFFu) {
        printf("C %s error=export\n", id);
        return;
    }
    uint32_t ni = 0, nj = 0, si = 0, sj = 0;
    const char *diff = NULL;
    /* CW_DIFF_FAST=1 calls the JIT through cw_jit_prepare + cw_jit_call_fn, the path of the wasm.fyi
     * adapter (it alone enters pure leaves directly). CW_DIFF_REPEAT=n makes n calls on the same
     * pair of instances, as the adapter's samples do, comparing after each. */
    static int fast = -1, repeat = 1;
    if (fast < 0) {
        fast = getenv("CW_DIFF_FAST") && atoi(getenv("CW_DIFF_FAST")) > 0;
        repeat = getenv("CW_DIFF_REPEAT") ? atoi(getenv("CW_DIFF_REPEAT")) : 1;
        if (repeat < 1) repeat = 1;
    }
    CwJitFn fn;
    int prepared = fast && cw_jit_prepare(&jj, func, &fn) == 0;
    for (int rep = 0; rep < repeat && !diff; rep++) {
        si = cw_jit_call(&ji, func, args, na, fuel, ri, &ni);
        if (si == 5u) {
            printf("C %s si=5\n", id);
            return;
        }
        printf("J %s\n", id); /* a crash after this line happened in the JIT call */
        sj = prepared ? cw_jit_call_fn(&jj, &fn, args, na, rj, &nj) : cw_jit_call(&jj, func, args, na, 0, rj, &nj);
        if (si != sj) diff = "status";
        else if (si == 0 && (ni != nj || (ni <= MAX_IO && memcmp(ri, rj, ni * 8u)))) diff = "results";
        if (si) break;
    }
    uint64_t pi = ji.vm[HDR_MEM_PAGES], pj = jj.vm[HDR_MEM_PAGES];
    uint64_t bytes = pi * 65536u > ji.mem_len ? ji.mem_len : pi * 65536u;
    if (!diff && pi != pj) diff = "pages";
#if !defined(__x86_64__)
    /* The host protects pages past the current size; with 1-byte pages `bytes` can reach them. The
     * x86_64 host maps every byte of `pages` itself and relies on the rest staying protected. */
    mprotect(ji.mem, ji.mem_len, PROT_READ | PROT_WRITE);
    mprotect(jj.mem, jj.mem_len, PROT_READ | PROT_WRITE);
#endif
    if (!diff && bytes && memcmp(ji.mem, jj.mem, bytes)) diff = "memory";
    uint64_t ng = ji.vm[HDR_NUM_GLOBALS];
    if (ng > 512) ng = 512;
    if (!diff && (ng != jj.vm[HDR_NUM_GLOBALS] || memcmp(ji.vm + OFF_GLOBALS, jj.vm + OFF_GLOBALS, ng * 8u))) diff = "globals";
    printf("C %s si=%u sj=%u native=%d mem=%lx pages=%llu globals=", id, si, sj, cw_jit_native(&jj, func),
           bytes ? crc32(0, ji.mem, (uInt)bytes) : 0ul, (unsigned long long)pi);
    for (uint64_t i = 0; i < ng; i++) printf("%s%llx", i ? "," : "", (unsigned long long)ji.vm[OFF_GLOBALS + i]);
    printf(" res=");
    if (si == 0) for (uint32_t i = 0; i < ni && i < MAX_IO; i++) printf("%s%llx", i ? "," : "", (unsigned long long)ri[i]);
    if (diff) {
        printf(" DIFF=%s jit_res=", diff);
        if (sj == 0) for (uint32_t i = 0; i < nj && i < MAX_IO; i++) printf("%s%llx", i ? "," : "", (unsigned long long)rj[i]);
        printf(" jit_globals=");
        for (uint64_t i = 0; i < ng; i++) printf("%s%llx", i ? "," : "", (unsigned long long)jj.vm[OFF_GLOBALS + i]);
    }
    printf("\n");
}

int main(int argc, char **argv) {
    if (argc < 2) return fprintf(stderr, "usage: %s <plan> [fuel]\n", argv[0]), 2;
    uint64_t fuel = argc > 2 ? strtoull(argv[2], NULL, 0) : 2000000u;
    FILE *plan = fopen(argv[1], "r");
    if (!plan) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (cw_jit_init(&ji, CW_JIT_DEFAULT_VM_WORDS, CW_JIT_DEFAULT_MEM_BYTES) ||
        cw_jit_init(&jj, CW_JIT_DEFAULT_VM_WORDS, CW_JIT_DEFAULT_MEM_BYTES)) return 2;
    cw_jit_set_host_fn(&ji, host_fn, NULL);
    cw_jit_set_host_fn(&jj, host_fn, NULL);
    static char line[1 << 16];
    static uint64_t args[MAX_IO];
    unsigned modules = 0;
    while (fgets(line, sizeof line, plan)) {
        char *kind = strtok(line, " \n"), *a = strtok(NULL, " \n"), *b = strtok(NULL, " \n");
        if (!kind || !a || !b) continue;
        if (*kind == 'M') {
            printf("B %s\n", a);
            memset(import_params, 0, sizeof import_params);
            memset(import_results, 0, sizeof import_results);
            do_module(a, b);
            if (++modules % 64 == 0) cw_jit_cache_clear();
        } else if (*kind == 'V') {
            printf("B %s\n", a);
            size_t n = 0;
            uint8_t *w = read_file(b, &n);
            printf("V %s validate=%u\n", a, w ? clever_wasm_validate(w, n) : 999u);
            free(w);
        } else if (*kind == 'I') {
            unsigned k = (unsigned)strtoul(a, NULL, 10);
            char *colon = strchr(b, ':');
            if (k < MAX_IMPORTS && colon) {
                *colon = 0;
                snprintf(import_params[k], sizeof import_params[k], "%s", b);
                snprintf(import_results[k], sizeof import_results[k], "%s", colon + 1);
            }
        } else if (*kind == 'C' && wasm) {
            uint32_t na = 0;
            for (char *t; na < MAX_IO && (t = strtok(NULL, " \n"));) args[na++] = strtoull(t, NULL, 0);
            do_call(a, b, args, na, fuel);
        }
    }
    fclose(plan);
    cw_jit_free(&ji);
    cw_jit_free(&jj);
    cw_jit_cache_clear();
    free(wasm);
    printf("END\n");
    return 0;
}
