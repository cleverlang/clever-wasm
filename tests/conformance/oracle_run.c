/* Oracle driver of tests/conformance/run_oscorp_seeds.py: run one wasm.fyi workload in the ARM64 JIT.
 *
 *   oracle_run <file.wasm> <export> <calls> [u64 args...]
 *
 * Loads and compiles the module (CW_JIT_THREADS / CW_JIT_LAZY pick the compilation mode), then calls
 * the export <calls> times on one instance, as the wasm.fyi adapter does, and prints one line per call:
 *   R <status> <native> <result0> [result1 ...]
 * The only import a wasm.fyi workload may have, env.host_id(i32) -> i32, is the identity. */
#define _DARWIN_C_SOURCE
#include "arm64_jit.h"
#include "cw_interp.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t host_id(void *ud, uint32_t f, const uint64_t *args, uint32_t np, uint64_t *res, uint32_t nr) {
    (void)ud, (void)f;
    if (np != 1 || nr != 1) return 1u;
    res[0] = (uint32_t)args[0];
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4) return fprintf(stderr, "usage: %s <file.wasm> <export> <calls> [args...]\n", argv[0]), 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint8_t *wasm = malloc((size_t)n);
    if (!wasm || fread(wasm, 1, (size_t)n, f) != (size_t)n) return 2;
    fclose(f);
    static uint64_t args[64], res[64];
    uint32_t na = 0;
    for (int i = 4; i < argc && na < 64; i++) args[na++] = strtoull(argv[i], NULL, 0);
    /* Sized as adapters/wasm-fyi/adapter.c does: 4 GiB of address space, the VM grown on demand. */
    CwJit j;
    uint32_t s = 22u;
    for (uint64_t words = 712224u + 2u * (uint64_t)n + 65536u; s == 22u && words <= (1ull << 27); words *= 2) {
        if (s != 22u || words > 712224u + 2u * (uint64_t)n + 65536u) cw_jit_free(&j);
        if (cw_jit_init(&j, words, 4ull << 30)) return 3;
        cw_jit_set_host_fn(&j, host_id, NULL);
        s = cw_jit_load(&j, wasm, (size_t)n);
        if (!s) s = cw_jit_compile(&j, wasm, (size_t)n);
    }
    if (s) return printf("X %u\n", s), 0;
    uint32_t fn = clever_wasm_find_export(wasm, (size_t)n, j.vm, j.vm_words, (const uint8_t *)argv[2], strlen(argv[2]));
    if (fn == 0xFFFFFFFFu) return printf("E\n"), 0;
    long calls = strtol(argv[3], NULL, 10);
    /* The adapter's path: prepare once, then cw_jit_call_fn (pure leaves are entered directly). */
    CwJitFn cf;
    int prepared = cw_jit_prepare(&j, fn, &cf) == 0;
    for (long c = 0; c < calls; c++) {
        uint32_t nr = 0;
        memset(res, 0, sizeof res);
        s = prepared ? cw_jit_call_fn(&j, &cf, args, na, res, &nr) : cw_jit_call(&j, fn, args, na, 0, res, &nr);
        printf("R %u %d", s, cw_jit_native(&j, fn));
        for (uint32_t r = 0; r < nr && r < 64; r++) printf(" %" PRIu64, res[r]);
        printf("\n");
    }
    cw_jit_free(&j);
    free(wasm);
    return 0;
}
