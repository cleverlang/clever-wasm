/* Builds the unmodified kwemu bridge and adds save/restore, which needs its private layout. */
#include "../jit/unkernel_kwemu_jit.c"
#include "kwemu_snapshot.h"

struct KwSnapshot {
    U first, words, ntab;   /* arena range in use, function table length */
    size_t cap;
    W stamp;                /* compiled + freed: unchanged means unchanged code */
    KwJit state;
    U *code;                /* ntab function table words, then the arena */
};

static void *grow(void *p, size_t *cap, size_t need) {
    if (*cap >= need) return p;
    void *q = realloc(p, need);
    if (q) *cap = need;
    return q;
}

KwSnapshot *kw_snapshot_save(const KwJit *kw, KwSnapshot *s) {
    if (!kw->original_image) return NULL;       /* bridge disabled: no state */
    if (!s && !(s = calloc(1, sizeof *s))) return NULL;
    const CwJitImage *im = kw->j->image;
    U end = (U)(im->code_bytes / 4), top = end;
    s->first = (kw->original_image->meta[CW_META_WORDS] + 15) & ~15u;
    /* the last free range normally runs to the end of the arena */
    if (kw->nfree && kw->ranges[kw->nfree - 1].start + kw->ranges[kw->nfree - 1].size == end) top = kw->ranges[kw->nfree - 1].start;
    s->words = top - s->first;
    s->ntab = im->meta[CW_META_NFUNCS];
    U *code = grow(s->code, &s->cap, ((size_t)s->ntab + s->words) * 4);
    if (!code) return NULL;
    s->code = code;
    memcpy(code, im->code + im->meta[CW_META_FUNCTAB], s->ntab * 4ul);
    memcpy(code + s->ntab, im->code + s->first, s->words * 4ul);
    s->state = *kw;
    s->stamp = kw->compiled + kw->freed;
    return s;
}

void kw_snapshot_restore(KwJit *kw, const KwSnapshot *s) {
    if (!s || kw->compiled + kw->freed == s->stamp) return;
    const CwJitImage *im = kw->j->image;
    U *tab = im->code + im->meta[CW_META_FUNCTAB], *arena = im->code + s->first;
    pthread_jit_write_protect_np(0);
    memcpy(tab, s->code, s->ntab * 4ul);
    memcpy(arena, s->code + s->ntab, s->words * 4ul);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(tab, s->ntab * 4ul);
    sys_icache_invalidate(arena, s->words * 4ul);
    *kw = s->state;      /* `view`, `compiler` and `j` never change after creation */
}

size_t kw_snapshot_bytes(const KwSnapshot *s) { return s ? sizeof *s + ((size_t)s->ntab + s->words) * 4 : 0; }
void kw_snapshot_free(KwSnapshot *s) { if (s) { free(s->code); free(s); } }
