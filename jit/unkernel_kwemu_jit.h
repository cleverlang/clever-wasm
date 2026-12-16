#ifndef UNKERNEL_KWEMU_JIT_H
#define UNKERNEL_KWEMU_JIT_H
#include "arm64_jit.h"

/* One compiled kernel image is shared, read-only, by every sandbox and vCPU in the
 * process (and through the page cache by other processes). kwemu installs host code into
 * function-table slots per instance, so the function-table branch of every candidate
 * function leads to a thunk that loads the target from the instance's own slot table:
 *
 *     ldr x16, [x28, #KW_CTX_SLOTS]   ; this instance's slot table
 *     ldr x16, [x16, #8 * k]          ; slot k, at first the function's original entry
 *     br  x16
 *
 * The word at KW_CTX_SLOTS is CwJitCtx.reserved[35], which neither the JIT nor its host uses. */
#define KW_CTX_SLOTS 480u
#define KW_CTX_SLOTS_WORD 35u
#define KW_MAX_THUNKS 4096u

typedef struct {
    uint32_t count;
    const uint16_t *index_of; /* by function: slot + 1, or 0 for no thunk */
    uint64_t *slots;          /* this instance's table */
} KwSlots;

typedef struct KwJit KwJit;
/* `arena_start` and `arena_words` (32-bit words from image->code) delimit writable MAP_JIT
 * memory that belongs to this instance alone, within branch range of the image. */
KwJit *kw_jit_create(CwJit *jit, int disabled, KwSlots slots, uint32_t arena_start, uint32_t arena_words);
uint32_t kw_host_jit_caps(const KwJit *kw);
int kw_host_jit_compile(KwJit *kw, uint64_t ptr, uint64_t len, uint32_t slot, uint32_t flags);
void kw_host_jit_free(KwJit *kw, uint32_t slot);
void kw_jit_stats(const KwJit *kw, uint64_t *compiled, uint64_t *failed, double *ms);
void kw_jit_destroy(KwJit *kw, int report);
#endif
