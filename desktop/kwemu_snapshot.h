/* Snapshot of the kwemu JIT bridge (jit/unkernel_kwemu_jit.c): which guest code regions are
 * compiled, and the machine code itself, which the bridge patches in place. */
#ifndef KWEMU_SNAPSHOT_H
#define KWEMU_SNAPSHOT_H
#include "unkernel_kwemu_jit.h"

typedef struct KwSnapshot KwSnapshot;
KwSnapshot *kw_snapshot_save(const KwJit *kw, KwSnapshot *reuse);
void kw_snapshot_restore(KwJit *kw, const KwSnapshot *s);
size_t kw_snapshot_bytes(const KwSnapshot *s);
void kw_snapshot_free(KwSnapshot *s);
#endif
