/* The JIT's output is a function of the module: compile each file again and again, with several
 * thread counts, and compare every image with the first one.
 *
 *   jit_determinism [--threads 1,4,8] [--reps N] [--force] [--time] [-v] FILE...
 *
 * Compared per function: whether it is native, and a hash of its code. Where a function was placed is
 * not part of the result, so a branch or an address that leaves the function is hashed by what it
 * refers to: a function and the distance from its entry, or a word of the shared code in front of all
 * functions. -v prints the hash of each module, -v -v that of each function too. --force uses the
 * threads for small modules too (CW_JIT_FORCE_THREADS). --time prints the best compile time per
 * thread count. Exit status: 0 all equal, 1 a difference, 2 a file that did not load or compile.
 *
 * The code of the x86_64 backend, which compiles on one thread, is compared byte for byte. */
#if defined(__x86_64__)
#include "x86_64_jit.h"
#else
#include "arm64_jit.h"
#endif
#include "cw_interp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define HDR_NUM_IMPORTED_FUNCS 15u /* jit/jit_host_imports.h */
#define MAX_COUNTS 8
#define CODE_END 0x0000DEADu /* CODE_END in jit/jit_host.c */

typedef struct {
    uint32_t entry, func;
} Entry;

typedef struct {
    uint64_t *hash; /* by function; bit 0 = native */
    uint32_t n, native;
    uint64_t all;
} Print;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * UINT64_C(0x9E3779B97F4A7C15);
    return h ^ (h >> 29);
}

static int by_entry(const void *a, const void *b) {
    const Entry *x = a, *y = b;
    if (x->entry != y->entry) return x->entry < y->entry ? -1 : 1;
    return x->func < y->func ? -1 : x->func > y->func;
}

#if !defined(__x86_64__)
static int64_t sext(uint64_t v, unsigned bits) { return (int64_t)(v << (64 - bits)) >> (64 - bits); }

/* The word that an instruction at `at` refers to if it is one that can leave its function: B, BL or
 * ADRP (then the first word of the page). Otherwise -1. */
static int64_t target_of(uint32_t w, uint32_t at) {
    if ((w & 0x7C000000u) == 0x14000000u) return (int64_t)at + sext(w & 0x3FFFFFFu, 26);
    int64_t imm = sext(((uint64_t)((w >> 5) & 0x7FFFFu) << 2) | ((w >> 29) & 3u), 21);
    return (w & 0x9F000000u) == 0x90000000u ? ((int64_t)(at >> 10) + imm) * 1024 : -1;
}

/* The instruction without its displacement. */
static uint32_t form_of(uint32_t w) { return w & ((w & 0x7C000000u) == 0x14000000u ? 0xFC000000u : 0x9F00001Fu); }

static const Entry *owner(const Entry *e, uint32_t n, uint32_t word) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (e[mid].entry <= word) lo = mid + 1;
        else hi = mid;
    }
    return lo ? &e[lo - 1] : NULL;
}

/* An image with its functions in the order of their code. The trampoline has an entry too. */
typedef struct {
    const uint32_t *code;
    Entry *e;
    uint32_t n, shared; /* entries; the words of shared code in front of all functions */
} Map;

static int map_image(const CwJitImage *img, uint32_t imports, Map *m) {
    uint32_t n = img->meta[CW_META_NFUNCS];
    *m = (Map){img->code, malloc((n + 2u) * sizeof *m->e), n + 1u, img->meta[CW_META_WORDS]};
    if (!m->e) return -1;
    for (uint32_t f = 0; f < n; f++) {
        m->e[f] = (Entry){img->meta[CW_META_ENTRY(f)], f};
        if (f >= imports && m->e[f].entry < m->shared) m->shared = m->e[f].entry;
    }
    m->e[n] = (Entry){img->meta[CW_META_FAST_TRAMPOLINE], n};
    qsort(m->e, n + 1u, sizeof *m->e, by_entry);
    m->e[n + 1u] = (Entry){img->meta[CW_META_WORDS], n + 1u};
    return 0;
}

/* The words of the function at m->e[k], without the alignment of the next one. */
static uint32_t length(const Map *m, uint32_t k) {
    uint32_t lo = m->e[k].entry, at = lo, hi = m->e[k + 1u].entry;
    while (at < hi && m->code[at] != CODE_END) at++;
    while (at > lo && (m->code[at - 1] == 0xD503201Fu || !m->code[at - 1])) at--;
    return at - lo;
}

/* The word at `at` of a function [lo, hi), with what it refers to in place of a distance. */
static uint64_t meaning(const Map *m, uint32_t at, uint32_t lo, uint32_t hi) {
    uint32_t w = m->code[at];
    int64_t to = target_of(w, at);
    if (to < 0 || (to >= lo && to < hi)) return w;
    if (to < m->shared) return (uint64_t)form_of(w) << 32 | (uint64_t)to;
    /* A call may skip the guard at the start of its target. Nothing else leads into a function. */
    const Entry *o = owner(m->e, m->n, (uint32_t)to);
    return o && to - o->entry < 256 ? (uint64_t)form_of(w) << 32 | 1u << 31 | (uint64_t)o->func << 8 | (uint64_t)(to - o->entry) : w;
}
#endif

static int print_image(const CwJitImage *img, uint32_t imports, Print *p) {
    uint32_t n = img->meta[CW_META_NFUNCS];
    p->hash = calloc(n + 1u, sizeof *p->hash);
    if (!p->hash) return -1;
    p->n = n;
    p->native = img->meta[CW_META_NATIVE];
    p->all = 1;
#if defined(__x86_64__)
    (void)imports, (void)by_entry;
    for (uint32_t k = 0; k < img->meta[CW_META_BYTES]; k++) p->all = mix(p->all, ((const uint8_t *)img->code)[k]);
    for (uint32_t f = 0; f < n; f++) p->hash[f] = (uint64_t)img->meta[CW_META_ENTRY(f)] << 1 | (img->meta[CW_META_FLAGS(f)] & CW_FLAG_NATIVE);
#else
    Map m;
    if (map_image(img, imports, &m)) return -1;
    for (uint32_t k = 0; k <= n; k++) {
        uint32_t f = m.e[k].func, lo = m.e[k].entry, hi = lo + length(&m, k);
        uint64_t h = 1;
        for (uint32_t at = lo; at < hi; at++) h = mix(h, meaning(&m, at, lo, hi));
        p->hash[f] = h << 1 | (f < n ? img->meta[CW_META_FLAGS(f)] & CW_FLAG_NATIVE : 0);
    }
    free(m.e);
#endif
    for (uint32_t f = 0; f <= n; f++) p->all = mix(p->all, p->hash[f]);
    return 0;
}

/* Compare function `f` of two images word by word and print the first differences. Returns whether it
 * has any. Hashes of equal functions can differ: data between the instructions may look like a branch
 * to a function. Then the words themselves are equal. */
static int differs(const CwJitImage *a, const CwJitImage *b, uint32_t imports, uint32_t f) {
#if defined(__x86_64__)
    (void)a, (void)b, (void)imports, (void)f;
    return 1;
#else
    Map m[2];
    uint32_t lo[2], hi[2], shown = 0;
    if (map_image(a, imports, &m[0]) || map_image(b, imports, &m[1])) return 1;
    for (int i = 0; i < 2; i++) {
        uint32_t k = 0;
        while (m[i].e[k].func != f) k++;
        lo[i] = m[i].e[k].entry;
        hi[i] = lo[i] + length(&m[i], k);
    }
    for (uint32_t k = 0; shown < 6 && (lo[0] + k < hi[0] || lo[1] + k < hi[1]); k++) {
        int have = (lo[0] + k < hi[0]) + 2 * (lo[1] + k < hi[1]);
        if (have == 3 && (a->code[lo[0] + k] == b->code[lo[1] + k] ||
                          meaning(&m[0], lo[0] + k, lo[0], hi[0]) == meaning(&m[1], lo[1] + k, lo[1], hi[1]))) continue;
        printf("    function %u + %u: %08x, was %08x\n", f, k, have & 2 ? b->code[lo[1] + k] : 0, have & 1 ? a->code[lo[0] + k] : 0);
        shown++;
    }
    free(m[0].e);
    free(m[1].e);
    return shown != 0;
#endif
}

static uint32_t host(void *ud, uint32_t f, const uint64_t *args, uint32_t np, uint64_t *results, uint32_t nr) {
    (void)ud, (void)f, (void)args, (void)np;
    for (uint32_t k = 0; k < nr; k++) results[k] = 0;
    return 0;
}

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *buf = NULL;
    long n = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
    if (n > 0 && !fseek(f, 0, SEEK_SET) && (buf = malloc((size_t)n)) && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *len = n > 0 ? (size_t)n : 0;
    return buf;
}

static int check(const char *path, const unsigned *counts, unsigned ncounts, unsigned reps, int timed, int verbose) {
    size_t len;
    uint8_t *wasm = read_file(path, &len);
    if (!wasm) { printf("%s: cannot read\n", path); return 2; }
    uint64_t vm_words = 1u << 22;
    while (vm_words < (uint64_t)len * 8u) vm_words <<= 1;
    CwJit j;
    CwJitImage *img = calloc(1, sizeof *img), *was = calloc(1, sizeof *was);
    if (!img || !was || cw_jit_init(&j, vm_words, UINT64_C(1) << 30)) { printf("%s: out of memory\n", path); return 2; }
    cw_jit_set_host_fn(&j, host, NULL);
    uint32_t rc = cw_jit_load(&j, wasm, len);
    Print first = {0};
    int status = rc ? 2 : 0;
    uint64_t best[MAX_COUNTS];
    if (rc) printf("%s: load failed: %u\n", path, rc);
    for (unsigned r = 0; r < reps && !status; r++) {
        for (unsigned c = 0; c < ncounts && !status; c++) {
            char text[16];
            snprintf(text, sizeof text, "%u", counts[c]);
            setenv("CW_JIT_THREADS", text, 1);
            memset(img, 0, sizeof *img);
            uint64_t t = now_ns();
            int bad = cw_jit_image_build(img, wasm, len, j.vm, j.vm_words);
            t = now_ns() - t;
            if (!r || t < best[c]) best[c] = t;
            if (bad) { printf("%s: compile failed: %u\n", path, img->status); status = 2; break; }
            Print p;
            if (print_image(img, (uint32_t)j.vm[HDR_NUM_IMPORTED_FUNCS], &p)) { status = 2; break; }
            if (!first.hash) { first = p; *was = *img; continue; }
            if (p.all != first.all || p.n != first.n || p.native != first.native) {
                uint32_t imports = (uint32_t)j.vm[HDR_NUM_IMPORTED_FUNCS], differ = 0, sets = 0;
                for (uint32_t f = 0; f <= p.n && p.n == first.n; f++) {
                    int set = (p.hash[f] ^ first.hash[f]) & 1u;
                    if (p.hash[f] == first.hash[f] || (!differs(was, img, imports, f) && !set)) continue;
                    differ++, sets += (uint32_t)set;
                }
                if (differ || p.n != first.n || p.native != first.native) {
                    status = 1;
                    printf("%s: DIFFERS with %u threads, repetition %u: native %u, was %u; %u functions differ, %u of them in the native set\n",
                           path, counts[c], r, p.native, first.native, differ, sets);
                }
            }
            free(p.hash);
            cw_jit_image_free(img);
        }
    }
    for (uint32_t f = 0; !status && verbose > 1 && f < first.n; f++) printf("%s: %u %016llx\n", path, f, (unsigned long long)first.hash[f]);
    if (!status && (verbose || timed)) {
        printf("%s: funcs=%u native=%u hash=%016llx", path, first.n, first.native, (unsigned long long)first.all);
        for (unsigned c = 0; timed && c < ncounts; c++) printf(" t%u=%.2fms", counts[c], (double)best[c] / 1e6);
        putchar('\n');
    }
    free(first.hash);
    cw_jit_free(&j);
    cw_jit_image_free(was);
    free(was);
    free(img);
    free(wasm);
    return status;
}

int main(int argc, char **argv) {
    unsigned counts[MAX_COUNTS] = {1, 4, 8}, ncounts = 3, reps = 10, files = 0, bad[3] = {0};
    int timed = 0, verbose = 0;
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "--threads") && a + 1 < argc) {
            ncounts = 0;
            for (char *s = argv[++a]; *s && ncounts < MAX_COUNTS; s += *s == ',') counts[ncounts++] = (unsigned)strtoul(s, &s, 10);
        } else if (!strcmp(argv[a], "--reps") && a + 1 < argc) reps = (unsigned)strtoul(argv[++a], NULL, 10);
        else if (!strcmp(argv[a], "--force")) setenv("CW_JIT_FORCE_THREADS", "1", 1);
        else if (!strcmp(argv[a], "--time")) timed = 1;
        else if (!strcmp(argv[a], "-v")) verbose++;
        else {
            int s = check(argv[a], counts, ncounts, reps, timed, verbose);
            bad[s]++, files++;
            fflush(stdout);
        }
    }
    printf("jit_determinism: %u modules, %u equal, %u differ, %u not compiled (%u compilations each)\n", files, bad[0], bad[1], bad[2], reps * ncounts);
    return bad[1] ? 1 : bad[2] || !files ? 2 : 0;
}
