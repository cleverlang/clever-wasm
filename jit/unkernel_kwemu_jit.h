#ifndef UNKERNEL_KWEMU_JIT_H
#define UNKERNEL_KWEMU_JIT_H
#include "arm64_jit.h"

typedef struct KwJit KwJit;
KwJit *kw_jit_create(CwJit *jit, int disabled);
uint32_t kw_host_jit_caps(const KwJit *kw);
int kw_host_jit_compile(KwJit *kw, uint64_t ptr, uint64_t len, uint32_t slot, uint32_t flags);
void kw_host_jit_free(KwJit *kw, uint32_t slot);
void kw_jit_destroy(KwJit *kw);
#endif
