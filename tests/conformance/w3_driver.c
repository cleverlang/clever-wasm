// Batch driver for tests/conformance/test_wasm3_eh_threads.py.
//
// Links the C that `clever c src/api.clvr --require-noabort` generates (the verified interpreter,
// validator and loader). Usage:
//   w3_driver validate <file.wasm>          -> "status=N"
//   w3_driver aot <file.wasm>               -> "status=N" of the AOT-to-C11 emitter
//   w3_driver batch <file.wasm> [fuel]      -> loads once, then for each stdin line
//                                              "<export> [u64 args...]" prints
//                                              "status=N nres=K res=r0,r1,..."
// A load failure prints "load status=N" once and exits.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint32_t clever_wasm_validate(const uint8_t *bytes, uint64_t bytes_len);
uint32_t clever_wasm_load(const uint8_t *bytes, uint64_t bytes_len, uint8_t *vmBuf, uint64_t vmBuf_len,
                          uint8_t *mem, uint64_t mem_len);
uint32_t clever_wasm_find_export(const uint8_t *bytes, uint64_t bytes_len, const uint8_t *vmBuf,
                                 uint64_t vmBuf_len, const uint8_t *name, uint64_t name_len);
uint32_t clever_wasm_aot_emit_c(const uint8_t *bytes, uint64_t bytes_len, uint8_t *outC, uint64_t outC_len,
                               uint8_t *outLen, uint64_t outLen_len);
uint32_t clever_wasm_call(uint8_t *vmBuf, uint64_t vmBuf_len, uint8_t *mem, uint64_t mem_len, uint32_t funcIdx,
                          const uint8_t *args, uint64_t args_len, uint32_t nArgs, uint64_t fuel,
                          uint8_t *outRes, uint64_t outRes_len);

#define VM_WORDS (1u << 20)
#define MEM_BYTES (4u << 20)
#define HDR_FUNCS 16928u
#define HDR_LAST_NRES 13u

static uint8_t *read_file(const char *path, size_t *len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *b = malloc((size_t)n + 1);
  if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
  fclose(f);
  *len = (size_t)n;
  return b;
}

int main(int argc, char **argv) {
  if (argc < 3) { fprintf(stderr, "usage: %s validate|batch <file.wasm> [fuel]\n", argv[0]); return 2; }
  size_t len = 0;
  uint8_t *wasm = read_file(argv[2], &len);
  if (!wasm) { fprintf(stderr, "cannot read %s\n", argv[2]); return 2; }
  if (strcmp(argv[1], "validate") == 0) {
    printf("status=%u\n", clever_wasm_validate(wasm, len));
    return 0;
  }
  if (strcmp(argv[1], "aot") == 0) {
    static uint8_t out[16u << 20];
    uint64_t outLen[1] = {0};
    printf("status=%u\n", clever_wasm_aot_emit_c(wasm, len, out, sizeof out, (uint8_t *)outLen, 1));
    return 0;
  }
  uint64_t fuel = argc > 3 ? strtoull(argv[3], NULL, 0) : 100000000ull;
  uint64_t *vm = calloc(VM_WORDS, 8);
  uint8_t *mem = calloc(MEM_BYTES, 1);
  if (!vm || !mem) return 2;
  uint32_t rc = clever_wasm_load(wasm, len, (uint8_t *)vm, VM_WORDS, mem, MEM_BYTES);
  if (rc != 0) { printf("load status=%u\n", rc); return 0; }
  char line[4096];
  while (fgets(line, sizeof line, stdin)) {
    char *tok = strtok(line, " \t\r\n");
    if (!tok) continue;
    uint32_t f = clever_wasm_find_export(wasm, len, (const uint8_t *)vm, VM_WORDS, (const uint8_t *)tok, strlen(tok));
    uint64_t args[64] = {0}, res[64] = {0};
    uint32_t n = 0;
    while ((tok = strtok(NULL, " \t\r\n")) && n < 64) args[n++] = strtoull(tok, NULL, 0);
    if (f == 0xFFFFFFFFu) { printf("status=20 nres=0 res=\n"); fflush(stdout); continue; }
    rc = clever_wasm_call((uint8_t *)vm, VM_WORDS, mem, MEM_BYTES, f, (const uint8_t *)args, 64, n, fuel,
                          (uint8_t *)res, 64);
    uint32_t nres = rc == 0 ? (uint32_t)vm[HDR_LAST_NRES] : 0;
    printf("status=%u nres=%u res=", rc, nres);
    for (uint32_t i = 0; i < nres && i < 64; i++) printf(i ? ",%llu" : "%llu", (unsigned long long)res[i]);
    printf("\n");
    fflush(stdout);
  }
  return 0;
}
