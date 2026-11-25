// Thin C11 CLI harness for `dist/clever_wasm.{c,h}` used by differential conformance,
// AOT-C testing, and benchmarks.
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../dist/clever_wasm.h"

static uint8_t *read_file_all(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long sz = ftell(f);
  if (sz < 0) { fclose(f); return NULL; }
  if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
  uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
  if (!buf) { fclose(f); return NULL; }
  size_t n = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  *out_len = n;
  return buf;
}

int main(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "Usage:\n  %s validate <file.wasm>\n  %s run <file.wasm> <export> <fuel> [args...]\n  %s aot <file.wasm> <out.c>\n", argv[0], argv[0], argv[0]);
    return 2;
  }
  const char *cmd = argv[1];
  size_t len = 0;
  uint8_t *wasm = read_file_all(argv[2], &len);
  if (!wasm) {
    fprintf(stderr, "failed to read %s\n", argv[2]);
    return 2;
  }

  if (strcmp(cmd, "validate") == 0) {
    uint32_t rc = clever_wasm_validate(wasm, (uint64_t)len);
    printf("status=%u\n", rc);
    free(wasm);
    return 0;
  }

  if (strcmp(cmd, "run") == 0) {
    if (argc < 5) { free(wasm); return 2; }
    const char *exp_name = argv[3];
    uint64_t fuel = strtoull(argv[4], NULL, 0);
    uint32_t n_args = (uint32_t)(argc - 5);
    uint64_t args[16] = {0};
    for (uint32_t i = 0; i < n_args && i < 16; i++) {
      args[i] = strtoull(argv[5 + i], NULL, 0);
    }

    size_t vm_words = 131072; // 1 MiB workspace
    uint64_t *vm_buf = (uint64_t *)calloc(vm_words, sizeof(uint64_t));
    size_t mem_bytes = 4 * 1024 * 1024; // 4 MiB linear memory cap
    uint8_t *mem = (uint8_t *)calloc(mem_bytes, 1);
    if (!vm_buf || !mem) { free(wasm); free(vm_buf); free(mem); return 2; }

    uint32_t rc = clever_wasm_load(wasm, (uint64_t)len, vm_buf, (uint64_t)vm_words, mem, (uint64_t)mem_bytes);
    if (rc != 0) {
      printf("stage=load status=%u\n", rc);
      free(wasm); free(vm_buf); free(mem);
      return 0;
    }

    uint32_t fidx = clever_wasm_find_export(wasm, (uint64_t)len, vm_buf, (uint64_t)vm_words,
                                            (const uint8_t *)exp_name, (uint64_t)strlen(exp_name));
    if (fidx == 0xFFFFFFFFu) {
      printf("stage=export status=20\n");
      free(wasm); free(vm_buf); free(mem);
      return 0;
    }

    uint64_t out_res[8] = {0};
    rc = clever_wasm_call(vm_buf, (uint64_t)vm_words, mem, (uint64_t)mem_bytes,
                          fidx, args, n_args, n_args, fuel, out_res, 8);
    uint64_t rem = clever_wasm_fuel_remaining(vm_buf, (uint64_t)vm_words);
    printf("stage=call status=%u res=%llu fuel_rem=%llu\n",
           rc, (unsigned long long)out_res[0], (unsigned long long)rem);
    free(wasm); free(vm_buf); free(mem);
    return 0;
  }

  if (strcmp(cmd, "aot") == 0) {
    if (argc < 4) { free(wasm); return 2; }
    size_t cap = 4 * 1024 * 1024;
    uint8_t *out_c = (uint8_t *)malloc(cap);
    uint64_t out_len[1] = {0};
    if (!out_c) { free(wasm); return 2; }
    uint32_t rc = clever_wasm_aot_emit_c(wasm, (uint64_t)len, out_c, (uint64_t)cap, out_len, 1);
    printf("status=%u bytes=%llu\n", rc, (unsigned long long)out_len[0]);
    if (rc == 0) {
      FILE *f = fopen(argv[3], "wb");
      if (!f) { free(out_c); free(wasm); return 2; }
      fwrite(out_c, 1, (size_t)out_len[0], f);
      fclose(f);
    }
    free(out_c);
    free(wasm);
    return 0;
  }

  free(wasm);
  return 2;
}
