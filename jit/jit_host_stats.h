/* What runs in the interpreter and why, for --stats. Shared by both JIT hosts. */
uint32_t cw_jit_why(const CwJit *j, uint32_t f) {
    if (!j->image || f >= CW_JIT_MAX_FUNCS || f >= j->image->meta[CW_META_NFUNCS]) return CW_WHY_ANALYSIS;
    return j->image->meta[CW_META_WHY(f)];
}

void cw_jit_print_interpreted(const CwJit *j, uint32_t first, FILE *out) {
    enum { REASONS = CW_WHY_LAZY + 1, SHOWN = 16 };
    uint32_t count[REASONS] = {0}, top[SHOWN], ntop = 0, n = j->image ? j->image->meta[CW_META_NFUNCS] : 0;
    uint64_t insns[REASONS] = {0};
#define CW_STAT_INSNS(f) ((j->vm[OFF_FUNCS + 2u * (f)] >> 32) - (j->vm[OFF_FUNCS + 2u * (f)] & 0xffffffffu))
    for (uint32_t f = first; f < n; f++) {
        uint32_t why = cw_jit_why(j, f);
        if (why == CW_WHY_NATIVE || why >= REASONS) continue;
        count[why]++;
        insns[why] += CW_STAT_INSNS(f);
        if (why == CW_WHY_MOVED || why == CW_WHY_LAZY) continue;
        uint32_t at = ntop < SHOWN ? ntop++ : SHOWN;
        while (at && CW_STAT_INSNS(top[at - 1]) < CW_STAT_INSNS(f)) {
            if (at < SHOWN) top[at] = top[at - 1];
            at--;
        }
        if (at < SHOWN) top[at] = f;
    }
    for (uint32_t why = 1; why < REASONS; why++)
        if (count[why])
            fprintf(out, "[clever-wasm] %s %u function%s, %llu instructions: %s\n",
                    why == CW_WHY_MOVED ? "inlined" : why == CW_WHY_LAZY ? "pending" : "interpreted", count[why],
                    count[why] == 1 ? "" : "s", (unsigned long long)insns[why], cw_jit_why_name(why));
    for (uint32_t i = 0; i < ntop; i++)
        fprintf(out, "[clever-wasm]   func %u, %llu instructions: %s\n", top[i],
                (unsigned long long)CW_STAT_INSNS(top[i]), cw_jit_why_name(cw_jit_why(j, top[i])));
#undef CW_STAT_INSNS
}
