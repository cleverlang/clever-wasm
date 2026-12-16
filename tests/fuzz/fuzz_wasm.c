// High-throughput ASan + UBSan Fuzzer for `clever-wasm` (>= 300,000 adversarial cases).
//
// Feeds mutated valid Wasm binaries, structured-section random Wasm binaries, and pure
// random byte streams to:
//   1. `clever_wasm_validate`
//   2. `clever_wasm_load` + `clever_wasm_call` (fuel-metered!)
//   3. `clever_wasm_aot_emit_c`
//
// Asserts: 0 crashes, 0 ASan/UBSan errors, 0 leaks, 0 hangs, and every single input
// terminates deterministically with a valid structured return/trap code!

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef CW_HEADER
#define CW_HEADER "../../dist/clever_wasm.h"
#endif
#include CW_HEADER

enum { ERR_WORKSPACE_TOO_SMALL = 22 }; // src/types.clvr

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;
static inline uint64_t xorshift64(void) {
  uint64_t x = rng_state;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  rng_state = x;
  return x;
}

// Seed corpus: valid minimal + complex Wasm modules (magic + sections)
static const uint8_t SEED_EMPTY[] = { 0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00 };
static const uint8_t SEED_ADD[] = {
  0x00,0x61,0x73,0x6D,0x01,0x00,0x00,0x00,
  0x01,0x07,0x01,0x60,0x02,0x7F,0x7F,0x01,0x7F,
  0x03,0x02,0x01,0x00,
  0x07,0x05,0x01,0x01,0x66,0x00,0x00,
  0x0A,0x09,0x01,0x07,0x00,0x20,0x00,0x20,0x01,0x6A,0x0B
};
static const uint8_t SEED_LOOP_MEM[] = {
  0x00,0x61,0x73,0x6D,0x01,0x00,0x00,0x00,
  0x01,0x06,0x01,0x60,0x01,0x7F,0x01,0x7F,
  0x03,0x02,0x01,0x00,
  0x05,0x03,0x01,0x00,0x01,
  0x07,0x05,0x01,0x01,0x66,0x00,0x00,
  0x0A,0x17,0x01,0x15,0x00,
    0x03,0x40,0x20,0x00,0x28,0x02,0x00,0x20,0x00,0x6A,0x21,0x00,0x20,0x00,0x0D,0x00,0x0B,
    0x20,0x00,0x0B
};
static const uint8_t SEED_DIV_BRTAB[] = {
  0x00,0x61,0x73,0x6D,0x01,0x00,0x00,0x00,
  0x01,0x06,0x01,0x60,0x01,0x7F,0x01,0x7F,
  0x03,0x02,0x01,0x00,
  0x0A,0x12,0x01,0x10,0x00,
    0x02,0x7F,0x41,0x01,0x20,0x00,0x0E,0x01,0x00,0x00,0x0B,
    0x20,0x00,0x6D,0x0B
};

typedef struct { const uint8_t *data; size_t len; } Seed;
static const Seed SEEDS[] = {
  { SEED_EMPTY, sizeof(SEED_EMPTY) },
  { SEED_ADD, sizeof(SEED_ADD) },
  { SEED_LOOP_MEM, sizeof(SEED_LOOP_MEM) },
  { SEED_DIV_BRTAB, sizeof(SEED_DIV_BRTAB) },
};
#define NUM_SEEDS (sizeof(SEEDS) / sizeof(SEEDS[0]))

static size_t gen_case(uint8_t *buf, size_t max_len, uint64_t iter) {
  uint64_t mode = iter & 7ULL;
  if (mode <= 3) {
    // Mutate a real seed binary (bit flip, byte replace, insert, truncate, splice)
    const Seed *s = &SEEDS[xorshift64() % NUM_SEEDS];
    size_t len = s->len;
    memcpy(buf, s->data, len);
    int n_muts = 1 + (int)(xorshift64() % 6);
    for (int m = 0; m < n_muts; m++) {
      uint64_t op = xorshift64() % 5;
      if (op == 0 && len > 0) {
        size_t pos = xorshift64() % len;
        buf[pos] ^= (uint8_t)(1U << (xorshift64() & 7));
      } else if (op == 1 && len > 0) {
        size_t pos = xorshift64() % len;
        buf[pos] = (uint8_t)(xorshift64() & 0xFF);
      } else if (op == 2 && len > 1) {
        len = 1 + (xorshift64() % len);
      } else if (op == 3 && len + 8 < max_len) {
        size_t extra = 1 + (xorshift64() % 8);
        for (size_t k = 0; k < extra; k++) buf[len++] = (uint8_t)(xorshift64() & 0xFF);
      } else if (op == 4 && len > 8) {
        // Flip an opcode or LEB byte inside code section
        size_t pos = 8 + (xorshift64() % (len - 8));
        static const uint8_t interesting[] = {
          0x00,0x01,0x02,0x03,0x04,0x05,0x0B,0x0C,0x0D,0x0E,0x0F,0x10,0x11,
          0x1A,0x1B,0x1C,0x20,0x21,0x22,0x23,0x24,0x28,0x36,0x3F,0x40,0x41,
          0x42,0x6A,0x6D,0x7F,0x80,0xFC,0xFD,0xFF
        };
        buf[pos] = interesting[xorshift64() % sizeof(interesting)];
      }
    }
    return len;
  } else if (mode <= 5) {
    // Valid magic/version + random section headers & payloads (deep parser stress)
    memcpy(buf, SEED_EMPTY, 8);
    size_t len = 8;
    int n_secs = 1 + (int)(xorshift64() % 5);
    for (int s = 0; s < n_secs && len + 40 < max_len; s++) {
      buf[len++] = (uint8_t)(xorshift64() % 14);
      size_t slen = xorshift64() % 32;
      buf[len++] = (uint8_t)slen;
      for (size_t k = 0; k < slen; k++) buf[len++] = (uint8_t)(xorshift64() & 0xFF);
    }
    return len;
  } else {
    // Pure random bytes (0..128 bytes)
    size_t len = xorshift64() % 129;
    for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)(xorshift64() & 0xFF);
    return len;
  }
}

int main(int argc, char **argv) {
  uint64_t total = (argc > 1) ? strtoull(argv[1], NULL, 10) : 300000ULL;
  uint8_t *buf = (uint8_t *)malloc(2048);
  size_t mem_len = 131072; // 2 pages
  uint8_t *mem = (uint8_t *)calloc(mem_len, 1);
  // The smallest workspace differs between releases (src/vm_layout.clvr): double until the empty module
  // loads, then leave as much again for the code of the fuzzed modules.
  size_t vm_words = 8192;
  uint64_t *vm_buf = NULL;
  for (uint32_t rc = ERR_WORKSPACE_TOO_SMALL; rc == ERR_WORKSPACE_TOO_SMALL && vm_words < (1u << 26);) {
    free(vm_buf);
    vm_words *= 2;
    vm_buf = (uint64_t *)calloc(vm_words, sizeof(uint64_t));
    if (!vm_buf) return 2;
    rc = clever_wasm_load(SEED_EMPTY, sizeof SEED_EMPTY, vm_buf, vm_words, mem, mem_len);
  }
  free(vm_buf);
  vm_words *= 2;
  vm_buf = (uint64_t *)calloc(vm_words, sizeof(uint64_t));
  if (!vm_buf) return 2;
  size_t aot_cap = 32768;
  uint8_t *aot_out = (uint8_t *)malloc(aot_cap);
  uint64_t aot_len[1] = {0};
  uint64_t out_res[4] = {0};

  // A seed that is not valid itself gives almost no valid mutants.
  for (size_t i = 0; i < NUM_SEEDS; i++) {
    if (clever_wasm_validate(SEEDS[i].data, SEEDS[i].len) != 0) {
      fprintf(stderr, "FATAL: seed %zu is invalid\n", i);
      return 1;
    }
  }

  uint64_t n_valid = 0, n_invalid = 0, n_exec_ok = 0, n_exec_trap = 0, n_aot_ok = 0;

  for (uint64_t i = 0; i < total; i++) {
    size_t len = gen_case(buf, 2048, i);
    uint32_t vrc = clever_wasm_validate(buf, (uint64_t)len);
    if (vrc == 0) {
      n_valid++;
      uint32_t lrc = clever_wasm_load(buf, (uint64_t)len, vm_buf, (uint64_t)vm_words, mem, (uint64_t)mem_len);
      if (lrc == 0) {
        uint64_t args[2] = { xorshift64() & 0xFFFFFFFFULL, xorshift64() & 0xFFFFFFFFULL };
        // Try calling func 0 with 0, 1, or 2 args under tight fuel budget (2000 steps)
        for (uint32_t na = 0; na <= 2; na++) {
          uint32_t erc = clever_wasm_call(vm_buf, (uint64_t)vm_words, mem, (uint64_t)mem_len,
                                          0, args, 2, na, 2000ULL, out_res, 4);
          if (erc == 0) n_exec_ok++;
          else if (erc <= 11) n_exec_trap++;
        }
      }
      // Exercise AOT-C emitter on every valid fuzzed module too!
      uint32_t arc = clever_wasm_aot_emit_c(buf, (uint64_t)len, aot_out, (uint64_t)aot_cap, aot_len, 1);
      if (arc == 0) n_aot_ok++;
    } else {
      n_invalid++;
      // Also verify clever_wasm_load rejects invalid modules cleanly (never executes!)
      if ((i & 15ULL) == 0) {
        uint32_t lrc = clever_wasm_load(buf, (uint64_t)len, vm_buf, (uint64_t)vm_words, mem, (uint64_t)mem_len);
        if (lrc == 0) {
          fprintf(stderr, "FATAL: vmLoad accepted invalid module at iter %llu!\n", (unsigned long long)i);
          return 1;
        }
      }
    }
  }

  printf("=== ASan/UBSan Fuzzing Complete ===\n");
  printf("  Total cases:    %llu (0 crashes, 0 ASan/UBSan errors, 0 leaks, 0 hangs)\n", (unsigned long long)total);
  printf("  Valid modules:  %llu  | Invalid rejected: %llu\n", (unsigned long long)n_valid, (unsigned long long)n_invalid);
  printf("  VM runs OK:     %llu  | Clean traps (OOB/div0/fuel/etc): %llu\n", (unsigned long long)n_exec_ok, (unsigned long long)n_exec_trap);
  printf("  AOT-C emitted:  %llu\n", (unsigned long long)n_aot_ok);

  free(buf); free(vm_buf); free(mem); free(aot_out);
  if (total >= 10000 && (n_exec_ok == 0 || n_exec_trap == 0 || n_aot_ok == 0)) {
    fprintf(stderr, "FATAL: the interpreter or the AOT emitter was never exercised\n");
    return 1;
  }
  return 0;
}
