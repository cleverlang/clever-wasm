/* Deep and endless recursion on threads with small stacks: every call must return its result or
 * trap with "call stack exhausted" (6) or "value stack exhausted" (7), and never run off the stack.
 *
 *   stack_limits tests/conformance/regressions/limits_depth.wasm      exit status 0 iff it holds
 *
 * Build with the objects of adapters/wasm-fyi/build.sh (adapters/wasm-fyi/bin/obj):
 *   cc -std=gnu11 -O2 -Ijit tests/conformance/stack_limits.c OBJ/cw_interp.o OBJ/cw_jit.o OBJ/jit_*.o -lm -lpthread */
#if defined(__aarch64__)
#include "arm64_jit.h"
#else
#include "x86_64_jit.h"
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint32_t clever_wasm_find_export(const uint8_t *, uint64_t, const uint64_t *, uint64_t, const uint8_t *, uint64_t);

static uint8_t wasm[1 << 20];
static size_t len;
typedef struct { CwJit *j; uint32_t f; uint64_t arg; uint32_t rc; uint64_t res; } Job;

static void *call(void *p) {
    Job *t = p;
    uint64_t res[8] = {0};
    uint32_t n = 0;
    t->rc = cw_jit_call(t->j, t->f, &t->arg, 1, 0, res, &n);
    t->res = res[0];
    return NULL;
}

static void on_thread(Job *t, size_t stack) {
    pthread_t h;
    pthread_attr_t a;
    pthread_attr_init(&a);
    if (pthread_attr_setstacksize(&a, stack) || pthread_create(&h, &a, call, t)) { perror("thread"); exit(2); }
    pthread_join(h, NULL);
    pthread_attr_destroy(&a);
}

int main(int argc, char **argv) {
    static const char *const names[] = {"live0", "live4", "live16", "live64", "fpbits", "even", "indirect", "frames"};
    static const uint32_t depths[] = {0, 1, 100, 300, 1000, 2000, 4000, 8000, 12000, 16000, 4000000000u};
    static const size_t stacks[] = {8u << 20, 1u << 20, 512u << 10, 256u << 10, 192u << 10, 160u << 10, 128u << 10};
    FILE *f = argc > 1 ? fopen(argv[1], "rb") : NULL;
    if (!f || !(len = fread(wasm, 1, sizeof wasm, f))) { fprintf(stderr, "usage: stack_limits MODULE\n"); return 2; }
    fclose(f);
    CwJit j;
    if (cw_jit_init(&j, 1u << 21, 4ull << 30) || cw_jit_load(&j, wasm, len) || cw_jit_compile(&j, wasm, len)) return 2;
    int bad = 0, calls = 0;
    uint64_t want[8][11];
    for (size_t s = 0; s < sizeof stacks / sizeof *stacks; s++) {
        int ok = 0, trapped = 0;
        for (int n = 0; n < 8; n++)
            for (int d = 0; d < 11; d++) {
                Job t = {.j = &j, .arg = depths[d]};
                t.f = clever_wasm_find_export(wasm, len, j.vm, j.vm_words, (const uint8_t *)names[n], strlen(names[n]));
                on_thread(&t, stacks[s]);
                calls++;
                if (!s) want[n][d] = t.rc ? ~0ull : t.res;
                int fine = t.rc ? (t.rc == 6 || t.rc == 7) && depths[d] >= 100 : want[n][d] == ~0ull ? depths[d] < 4000000000u : t.res == want[n][d];
                if (t.rc) trapped++; else ok++;
                if (!fine) { bad++; printf("FAIL %s(%u) on %zu KiB: rc %u result %llu, on %zu KiB %llu\n", names[n], depths[d], stacks[s] >> 10, t.rc, (unsigned long long)t.res, stacks[0] >> 10, (unsigned long long)want[n][d]); }
            }
        printf("%5zu KiB: %d calls returned, %d trapped\n", stacks[s] >> 10, ok, trapped);
    }
    cw_jit_free(&j);
    printf("stack_limits: %d calls, %d failed\n", calls, bad);
    return bad != 0;
}
