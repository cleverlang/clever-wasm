// High-resolution monotonic C11 benchmark harness for `clever-wasm` (validate + interpreter).
//
//   clang -std=c11 -O3 -march=native bench/cw_bench.c dist/clever_wasm.c -o cw_bench
//   clang -std=c11 -O3 -march=native -DCW_HEADER='"cw_interp.h"' -Iout/jit bench/cw_bench.c out/jit/cw_interp.c -o cw_bench
//
// The second form measures the C that tools/build_jit_bin.sh generated from the current sources.
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef CW_HEADER
#define CW_HEADER "../dist/clever_wasm.h"
#endif
#include CW_HEADER

enum { ERR_WORKSPACE_TOO_SMALL = 22 }; // src/types.clvr

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static uint8_t *read_all(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
  *out_len = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  return buf;
}

// Load `wasm` into a workspace of the size this build needs. The layout (src/vm_layout.clvr) differs
// between releases and the code area grows with the module, so the loader is the judge: the workspace
// doubles for as long as it reports ERR_WORKSPACE_TOO_SMALL. Returns NULL when the load fails.
static uint64_t *load_module(const uint8_t *wasm, size_t len, uint8_t *mem, size_t mem_bytes, size_t *vm_words) {
  for (size_t words = 1u << 16; words <= (size_t)1 << 28; words *= 2) {
    uint64_t *vm = (uint64_t *)calloc(words, sizeof(uint64_t));
    if (!vm) break;
    uint32_t rc = clever_wasm_load(wasm, (uint64_t)len, vm, words, mem, mem_bytes);
    if (rc == 0) {
      *vm_words = words;
      return vm;
    }
    free(vm);
    if (rc != ERR_WORKSPACE_TOO_SMALL) {
      fprintf(stderr, "load failed: %u\n", rc);
      return NULL;
    }
  }
  fprintf(stderr, "load failed: no workspace is large enough\n");
  return NULL;
}

int main(int argc, char **argv) {
  if (argc < 4 || (strcmp(argv[1], "exec") == 0 && argc < 5)) {
    fprintf(stderr, "Usage:\n  %s val <file.wasm> <iters>\n  %s exec <file.wasm> <export> <iters> [args...]\n", argv[0], argv[0]);
    return 2;
  }
  size_t len = 0;
  uint8_t *wasm = read_all(argv[2], &len);
  if (!wasm) return 2;

  if (strcmp(argv[1], "val") == 0) {
    uint64_t iters = strtoull(argv[3], NULL, 10);
    uint64_t *samples = (uint64_t *)malloc(iters * sizeof(uint64_t));
    // warmup
    volatile uint32_t sink = clever_wasm_validate(wasm, (uint64_t)len);
    if (sink != 0) { fprintf(stderr, "validate failed: %u\n", sink); return 1; }
    for (uint64_t i = 0; i < iters; i++) {
      uint64_t t0 = now_ns();
      sink = clever_wasm_validate(wasm, (uint64_t)len);
      uint64_t t1 = now_ns();
      samples[i] = t1 - t0;
    }
    qsort(samples, iters, sizeof(uint64_t), cmp_u64);
    printf("cw_val_ns=%llu bytes=%zu\n", (unsigned long long)samples[iters / 2], len);
    free(samples); free(wasm);
    return 0;
  }

  if (strcmp(argv[1], "exec") == 0) {
    const char *exp_name = argv[3];
    uint64_t iters = strtoull(argv[4], NULL, 10);
    uint32_t n_args = (uint32_t)(argc - 5);
    uint64_t args[8] = {0};
    if (n_args > 8) { fprintf(stderr, "at most 8 arguments\n"); return 2; }
    for (uint32_t i = 0; i < n_args; i++) args[i] = strtoull(argv[5 + i], NULL, 0);

    size_t mem_bytes = 4 * 1024 * 1024, vm_words = 0;
    uint8_t *mem = (uint8_t *)calloc(mem_bytes, 1);
    uint64_t *vm_buf = mem ? load_module(wasm, len, mem, mem_bytes, &vm_words) : NULL;
    if (!vm_buf) return 1;
    uint32_t fidx = clever_wasm_find_export(wasm, (uint64_t)len, vm_buf, vm_words,
                                            (const uint8_t *)exp_name, strlen(exp_name));
    if (fidx == 0xFFFFFFFFu) { fprintf(stderr, "export not found: %s\n", exp_name); return 1; }

    uint64_t out_res[4] = {0};
    // warmup
    uint32_t rc = clever_wasm_call(vm_buf, vm_words, mem, mem_bytes, fidx, args, 8, n_args, 5000000000ULL, out_res, 4);
    if (rc != 0) { fprintf(stderr, "exec failed: %u\n", rc); return 1; }

    uint64_t *samples = (uint64_t *)malloc(iters * sizeof(uint64_t));
    uint64_t fuel_used = 0;
    for (uint64_t i = 0; i < iters; i++) {
      uint64_t t0 = now_ns();
      rc = clever_wasm_call(vm_buf, vm_words, mem, mem_bytes, fidx, args, 8, n_args, 5000000000ULL, out_res, 4);
      uint64_t t1 = now_ns();
      if (rc != 0) { fprintf(stderr, "exec failed iter %llu: %u\n", (unsigned long long)i, rc); return 1; }
      samples[i] = t1 - t0;
      fuel_used = 5000000000ULL - clever_wasm_fuel_remaining(vm_buf, vm_words);
    }
    qsort(samples, iters, sizeof(uint64_t), cmp_u64);
    printf("cw_interp_ns=%llu res=%llu fuel_used=%llu\n",
           (unsigned long long)samples[iters / 2],
           (unsigned long long)out_res[0],
           (unsigned long long)fuel_used);
    free(samples); free(vm_buf); free(mem); free(wasm);
    return 0;
  }
  return 2;
}
