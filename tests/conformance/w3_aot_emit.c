// Emit AOT-C for a .wasm through the verified CleverLang entry point (out/jit/cw_interp.o).
//   w3_aot_emit <in.wasm> <out.c>   prints "status=N bytes=M"
//   w3_aot_emit --validate <in.wasm>  prints "status=N" (clever_wasm_validate)
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cw_interp.h"

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    int validate = !strcmp(argv[1], "--validate");
    FILE *f = fopen(argv[validate ? 2 : 1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *wasm = malloc((size_t)n + 1);
    if (!wasm || fread(wasm, 1, (size_t)n, f) != (size_t)n) return 2;
    fclose(f);
    if (validate) {
        printf("status=%u\n", clever_wasm_validate(wasm, (uint64_t)n));
        free(wasm);
        return 0;
    }
    uint64_t cap = 64u << 20, len[1] = {0};
    uint8_t *out = malloc(cap);
    if (!out) return 2;
    uint32_t rc = clever_wasm_aot_emit_c(wasm, (uint64_t)n, out, cap, len, 1);
    printf("status=%u bytes=%llu\n", rc, (unsigned long long)len[0]);
    if (rc == 0) {
        FILE *o = fopen(argv[2], "wb");
        if (!o) return 2;
        fwrite(out, 1, (size_t)len[0], o);
        fclose(o);
    }
    free(out);
    free(wasm);
    return 0;
}
