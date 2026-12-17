/* The native half of tests/fuzz/kwemu_diff.mjs: runs kwemu's region modules through both tiers of
 * jit/unkernel_kwemu_jit.c and compares with what V8 computed from the same state.
 *   clang -O2 -mcpu=native -Ijit -Iout/jit tests/fuzz/kwemu_diff.c -o out/kwemu_diff */
#include "../../jit/unkernel_kwemu_jit.c"
#include <errno.h>
#include <signal.h>
#include <sys/mman.h>

enum { NF = 64, TABLE_SIZE = 9377, ARENA = 8 << 20 };
#define GUEST_X 0x20000000u
#define CPU_AT 0x22000000u
#define GUEST_WORD 0x24000000u
#define GUEST_DATA 0x28000000u
enum { DATA = 8 << 12, X_BYTES = 1024 };

static CwJit jit;
static CwJitImage *image;
static U *code_;
static uint8_t *mem, *data0;
static KwJit *kw;
static uint16_t index_of[NF];
static uint64_t slots_[8];
static sigjmp_buf escape;
static const char *escaped;

/* ---- what the module calls ---- */

static uint64_t other(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    (void)a, (void)b;
    return (c * 0x9e3779b97f4a7c15ull ^ d) | 1;
}

/* The same page of data for every address; sometimes nothing, for "handed back". */
static uint64_t load_split(uint64_t a, uint64_t b, uint64_t va, uint64_t size) {
    (void)a, (void)b, (void)size;
    return va >> 12 & 1 ? GUEST_DATA + (va & 0x3fff) : 0;
}

/* The guest's FP instruction on this CPU, with the guest's registers, FPCR and FPSR. */
static uint64_t run_word(uint64_t x, uint64_t cpu, uint64_t word, uint64_t pc) {
    static U *page;
    static U cached;
    (void)cpu, (void)pc;
    uint8_t *s = mem + (U)x;
    U w = (U)word, general = (w & 0x5f20fc00) == 0x1e200000 || (w & 0x5f200000) == 0x1e000000, in = 0, out = 0;
    if (general) { /* x9 is the general register */
        U op = w >> 16 & 7;
        if (op == 2 || op == 3 || op == 7) in = w >> 5 & 31, w = (w & ~(31u << 5)) | 9 << 5, in |= 64;
        else out = (w & 31) | 64, w = (w & ~31u) | 9;
    }
    if (!page) page = mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (cached != w) {
        pthread_jit_write_protect_np(0);
        page[0] = w;
        page[1] = 0xd65f03c0;
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(page, 8);
        cached = w;
    }
    uint64_t g = in ? (in & 31) == 31 ? 0 : ((uint64_t *)s)[in & 31] : 0, fpcr = *(U *)(s + 268), fpsr = 0;
    uint8_t *v = s + 288;
    __asm__ volatile("mrs x13, fpcr\n msr fpcr, %[cr]\n msr fpsr, xzr\n mov x9, %[g]\n mov x10, %[v]\n mov x12, x10\n"
                     "ld1 {v0.16b-v3.16b}, [x10], #64\n ld1 {v4.16b-v7.16b}, [x10], #64\n ld1 {v8.16b-v11.16b}, [x10], #64\n"
                     "ld1 {v12.16b-v15.16b}, [x10], #64\n ld1 {v16.16b-v19.16b}, [x10], #64\n ld1 {v20.16b-v23.16b}, [x10], #64\n"
                     "ld1 {v24.16b-v27.16b}, [x10], #64\n ld1 {v28.16b-v31.16b}, [x10]\n blr %[f]\n"
                     "st1 {v0.16b-v3.16b}, [x12], #64\n st1 {v4.16b-v7.16b}, [x12], #64\n st1 {v8.16b-v11.16b}, [x12], #64\n"
                     "st1 {v12.16b-v15.16b}, [x12], #64\n st1 {v16.16b-v19.16b}, [x12], #64\n st1 {v20.16b-v23.16b}, [x12], #64\n"
                     "st1 {v24.16b-v27.16b}, [x12], #64\n st1 {v28.16b-v31.16b}, [x12]\n mrs %[sr], fpsr\n msr fpcr, x13\n mov %[g], x9\n"
                     : [g] "+r"(g), [sr] "=&r"(fpsr)
                     : [cr] "r"(fpcr), [v] "r"(v), [f] "r"(page)
                     : "x9", "x10", "x12", "x13", "x30", "memory", "cc", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10",
                       "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27",
                       "v28", "v29", "v30", "v31");
    *(U *)(s + 272) |= (U)fpsr;
    if (out && (out & 31) != 31) ((uint64_t *)s)[out & 31] = g;
    return 1;
}

static void on_trap(void) {
    escaped = "trap";
    siglongjmp(escape, 1);
}

static void on_fault(int sig, siginfo_t *info, void *ctx) {
    (void)info, (void)ctx;
    escaped = sig == SIGSEGV || sig == SIGBUS ? "fault" : "illegal instruction";
    siglongjmp(escape, 1);
}

__attribute__((naked)) static uint64_t enter(uint64_t a, uint64_t b, uint64_t c, uint64_t d, void *f, void *m, void *ctx) {
    __asm__("stp x29, x30, [sp, #-160]!\n stp x19, x20, [sp, #16]\n stp x21, x22, [sp, #32]\n stp x23, x24, [sp, #48]\n"
            "stp x25, x26, [sp, #64]\n stp x27, x28, [sp, #80]\n stp d8, d9, [sp, #96]\n stp d10, d11, [sp, #112]\n"
            "stp d12, d13, [sp, #128]\n stp d14, d15, [sp, #144]\n mov x27, x5\n mov x28, x6\n mov x19, #19\n mov x26, #26\n"
            "fmov d8, #8.0\n fmov d15, #15.0\n blr x4\n"
            /* what a callee must keep */
            "cmp x19, #19\n ccmp x26, #26, #0, eq\n b.ne 9f\n fmov d16, #8.0\n fcmp d16, d8\n b.ne 9f\n fmov d16, #15.0\n fcmp d16, d15\n b.eq 8f\n"
            "9: brk #1\n 8:\n"
            "ldp d14, d15, [sp, #144]\n ldp d12, d13, [sp, #128]\n ldp d10, d11, [sp, #112]\n ldp d8, d9, [sp, #96]\n"
            "ldp x27, x28, [sp, #80]\n ldp x25, x26, [sp, #64]\n ldp x23, x24, [sp, #48]\n ldp x21, x22, [sp, #32]\n"
            "ldp x19, x20, [sp, #16]\n ldp x29, x30, [sp], #160\n ret\n");
}

static void setup(void) {
    size_t code_bytes = (ARENA + 65536) * 4ull;
    code_ = mmap(NULL, code_bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    mem = mmap(NULL, 9ull << 30, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (code_ == MAP_FAILED || mem == MAP_FAILED || mprotect(mem, 1u << 30, PROT_READ | PROT_WRITE)) exit(2);
    image = calloc(1, sizeof *image);
    image->code = code_;
    size_t words = FUNCS + 2 * NF + 16 + CW_JIT_CTX_WORDS;
    uint64_t *block = calloc(words + MAX_TABLE, 8);
    jit.ctx = (CwJitCtx *)block;
    jit.vm = block + CW_JIT_CTX_WORDS;
    jit.mem = jit.ctx->mem = mem;
    jit.ctx->reserved[0] = 1u << 30;
    jit.ctx->reserved[KW_CTX_SLOTS_WORD] = (uintptr_t)slots_;
    jit.image = image;
    jit.vm[TABLE_LEN] = TABLE_SIZE;
    for (U i = 0; i < TABLE_SIZE; i++) jit.vm[TABLE + i] = i == 0 ? 4 : i == 8350 || i == 7802 ? 1 : i == 8352 || i == 7804 ? 2 : i == 9 ? 5 : i == 10 ? 6 : i & 1 ? 7 : 3; /* 9, 10: the modules */
    for (U f = 0; f < NF; f++) jit.vm[FUNCS + 2 * f + 1] = 1ull << 48 | 4u << 16 | 7;
    index_of[5] = 1;
    index_of[6] = 2;
    index_of[7] = 3; /* one of kwemu's stubs, too, but with no compiled code: other() */
    image->meta[CW_META_NFUNCS] = NF;
    image->meta[CW_META_FUNCTAB] = 256;
    image->meta[CW_META_TRAP_EXIT] = 64;
    void *target[] = {on_trap, run_word, load_split, other, on_trap};
    pthread_jit_write_protect_np(0);
    for (U f = 0; f < 5; f++) { /* ldr x16, #8; br x16; .quad; the first is the trap exit */
        U at = 64 + 8 * f;
        code_[at] = 0x58000050;
        code_[at + 1] = 0xd61f0200;
        memcpy(code_ + at + 2, &target[f], 8);
    }
    for (U k = 0; k < 3; k++) { /* as unkernel_host.c's thunks */
        U at = 64 + 8 * (5 + k);
        code_[at] = 0xf9400000u | (KW_CTX_SLOTS / 8) << 10 | 28u << 5 | 16;
        code_[at + 1] = 0xf9400000u | k << 10 | 16u << 5 | 16;
        code_[at + 2] = 0xd61f0200u;
    }
    for (U f = 0; f < NF; f++) code_[256 + f] = 0x14000000 | ((64 + 8 * (f && f < 8 ? f : 4) - (256 + f)) & 0x3ffffff);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code_, 4096);
    slots_[2] = (uintptr_t)(code_ + 64 + 8 * 3);
    kw = kw_jit_create(&jit, 0, (KwSlots){8, index_of, slots_}, 1024, ARENA);
    struct sigaction sa = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP};
    stack_t st = {.ss_sp = malloc(1 << 20), .ss_size = 1 << 20};
    sigaltstack(&st, NULL);
    for (int i = 0; i < 4; i++) sigaction(sigs[i], &sa, NULL);
}

/* ---- cases ---- */

typedef struct {
    uint32_t addr, size; /* 4 or 8 */
    uint64_t value;
} Put;

static uint64_t mix(uint64_t h, uint64_t v) {
    return (h ^ v) * 0x100000001b3ull ^ h >> 29;
}

static uint64_t digest(const Put *put, U n, U upto) {
    uint64_t h = 1469598103934665603ull, v;
    for (U i = 0; i < upto; i += 8) memcpy(&v, mem + GUEST_X + i, 8), h = mix(h, v);
    for (U i = 0; i < DATA; i += 8) memcpy(&v, mem + GUEST_DATA + i, 8), h = mix(h, v);
    for (U i = 0; i < n; i++) v = 0, memcpy(&v, mem + put[i].addr, put[i].size), h = mix(h, v);
    return h;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    int verbose = argc > 2;
    setenv("CW_KWEMU_OPT", "sync", 0);
    setup();
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END);
    size_t len = (size_t)ftell(f);
    uint8_t *all = malloc(len), *p = all;
    fseek(f, 0, SEEK_SET);
    if (fread(all, 1, len, f) != len) return 2;
    fclose(f);
    data0 = p;
    p += DATA;
    for (U e = 0; e < 16384; e++) /* an empty entry's tag matches no address */
        for (U w = 0; w <= 0x40000; w += 0x40000) memset(mem + CPU_AT + w + 0x708 + 16 * e, 255, 8);
    U nstatic = *(U *)p;
    p += 8;
    for (U i = 0; i < nstatic; i++, p += sizeof(Put)) {
        Put *q = (Put *)p;
        memcpy(mem + q->addr, &q->value, q->size);
    }
    U modules = 0, cases = 0, bad[2] = {0, 0}, declined = 0, rejected = 0, early = 0;
    while (p < all + len) {
        U *h = (U *)p, wlen = h[0], nput = h[1], ncase = h[2], id = h[3];
        p += 16;
        memcpy(mem + 4096, p, wlen);
        p += (wlen + 7) & ~7u;
        const Put *put = (Put *)p;
        p += nput * sizeof(Put);
        U before = (U)kw->declined;
        U slot = 9 + (modules & 1);
        modules++;
        if (modules == 1) /* nothing before the first one: other() */
            slots_[1] = (uintptr_t)(code_ + 64 + 8 * 3);
        int rc = kw_host_jit_compile(kw, 4096, wlen, slot, 0);
        rejected += rc != 0;
        if (kw->declined != before) {
            declined++;
            if (verbose) printf("module %u declined at line %u\n", id, ({ U w = 0; for (U i = 1; i < 4096; i++) if (helpers.why[i]) w = i; memset(helpers.why, 0, sizeof helpers.why); w; }));
        }
        U shown = 0;
        for (U i = 0; i < ncase; i++, p += X_BYTES + 32) {
            uint64_t *q = (uint64_t *)(p + X_BYTES), irq = q[0], jl = q[1], want = q[2], hash = q[3];
            cases++;
            static uint8_t first[X_BYTES];
            static uint8_t first_data[DATA];
            for (U tier = 0; tier < 2 && !rc; tier++) {
                Range r = tier ? kw->slots[slot].better : kw->slots[slot].range;
                if (!r.size) continue;
                memcpy(mem + GUEST_X, p, X_BYTES);
                memcpy(mem + GUEST_DATA, data0, DATA);
                for (U k = 0; k < nput; k++) memcpy(mem + put[k].addr, &put[k].value, put[k].size);
                *(U *)(mem + GUEST_WORD + 16) = 1; /* a raised interrupt, for the cases that point there */
                uint64_t got = 0;
                escaped = NULL;
                if (!sigsetjmp(escape, 1)) got = enter(GUEST_X, CPU_AT, irq, jl, code_ + r.start, mem, jit.ctx);
                int ok = !escaped && got == want && digest(put, nput, X_BYTES) == hash;
                U *fpsr = (U *)(mem + GUEST_X + 272);
                U raised = tier || kw->slots[19 - slot].better.size; /* this module's code, or the one it chains to */
                if (!ok && raised && !escaped && got == want && (got & 255) < 64 && (*fpsr & 1)) {
                    /* An FCMP handed back for a signalling NaN: the interpreter runs it next, before anything
                     * else, and that sets IOC. The second tier may have set it already; nothing else may differ. */
                    *fpsr &= ~1u;
                    ok = digest(put, nput, X_BYTES) == hash;
                    *fpsr |= 1;
                    early += ok;
                }
                bad[tier] += !ok;
                if (!tier) memcpy(first, mem + GUEST_X, X_BYTES), memcpy(first_data, mem + GUEST_DATA, DATA);
                if (ok || shown++ > 3) continue;
                printf("module %u case %u tier %u: %s result %llx, V8 %llx\n", id, i, tier + 1, escaped ? escaped : "", (unsigned long long)got,
                       (unsigned long long)want);
                if (tier)
                    for (U k = 0, n = 0; k < X_BYTES && n < 8; k += 8)
                        if (memcmp(first + k, mem + GUEST_X + k, 8))
                            n++, printf("    x+%u: tier 1 %016llx tier 2 %016llx\n", k, *(unsigned long long *)(first + k),
                                        *(unsigned long long *)(mem + GUEST_X + k));
                if (tier)
                    for (U k = 0, n = 0; k < DATA && n < 4; k += 8)
                        if (memcmp(first_data + k, mem + GUEST_DATA + k, 8)) n++, printf("    data+%x differs\n", k);
            }
        }
    }
    printf("%u modules, %u cases: tier 1 %u wrong, tier 2 %u wrong, %u modules declined by tier 2, %u rejected, %u with IOC early\n", modules, cases,
           bad[0], bad[1], declined, rejected, early);
    kw_jit_destroy(kw, 1);
    return bad[0] || bad[1] || rejected;
}
