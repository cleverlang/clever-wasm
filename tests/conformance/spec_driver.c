/* spec_driver.c: WebAssembly spec-testsuite driver for clever-wasm (tests/conformance/run_wasm3_spec.py).
 *
 * Every module is instantiated twice through the JIT host (jit/jit_host.c): instance I runs every
 * call in the fuel-metered verified interpreter, instance J runs it natively when the JIT compiled
 * the module (else the host's interpreter fallback). Both results are reported.
 *
 *   spec_driver session      line protocol on stdin / stdout:
 *     VALIDATE <path>                          -> "V <rc>"
 *     LINK <slot> [- | <slot>:<function> | T<slot>:<tag> ...]
 *                                              -> "K": targets of the next LOAD's function imports, in
 *                                                 order (- = host stub), and of its tag imports. Calls
 *                                                 go to the same kind of instance (I or J) of the
 *                                                 target slot; an exception the callee lets escape is
 *                                                 rethrown in the caller under its own tag index
 *     LOAD <slot 0..15> <path>                 -> "L <interp rc> <jit-instance rc> <jit compile rc>"
 *     CALL <slot> <export hex | -> <n> [u64 args]
 *                                              -> "C <interp rc> <jit rc> <native> <ni> <res,..|-> <nj> <res,..|->"
 *     WORD <slot> <vm word index>              -> "W <interp instance word> <jit instance word>"
 *     QUIT
 *
 * The host stub (the `spectest` print functions) returns no results.
 *
 * Build: see run_wasm3_spec.py (links out/jit/cw_interp.o cw_jit.o jit_host.o jit_cache.o).
 */
#define _DARWIN_C_SOURCE
#if defined(__x86_64__)
#include "x86_64_jit.h"
#else
#include "arm64_jit.h"
#endif
#include "cw_interp.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SPEC_MEM_BYTES (128ull * 1024ull * 1024ull)
#define SPEC_FUEL 100000000ull
#define MAX_SLOTS 16
#define MAX_ARGS 64
#define MAX_RES 64
#define MAX_LINKS 256

typedef struct {
    int slot;
    uint32_t func;
} Link;

typedef struct {
    int inited, loaded;
    int nlinks;
    Link links[MAX_LINKS];
    int ntags;
    Link tags[MAX_LINKS]; /* func = tag index in the exporting instance */
    CwJit ji, jj;
    uint8_t *wasm;
    size_t wasm_len;
} Slot;

static Slot g_slots[MAX_SLOTS];

static uint8_t *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = malloc(n > 0 ? (size_t)n : 1u);
    if (!buf) { fclose(f); return NULL; }
    if (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)n;
    return buf;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int decode_hex(const char *hex, uint8_t *out, size_t cap, size_t *out_len) {
    if (!strcmp(hex, "-")) { *out_len = 0; return 0; }
    size_t n = strlen(hex);
    if ((n & 1u) || n / 2u > cap) return -1;
    for (size_t i = 0; i < n / 2u; i++) {
        int hi = hex_val(hex[2u * i]), lo = hex_val(hex[2u * i + 1u]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    *out_len = n / 2u;
    return 0;
}

static void print_res(const uint64_t *r, uint32_t n) {
    if (n == 0) { fputc('-', stdout); return; }
    for (uint32_t i = 0; i < n && i < MAX_RES; i++) printf("%s%llu", i ? "," : "", (unsigned long long)r[i]);
}

/* ---- exceptions crossing instances ---- */

#define MAX_PAYLOAD 64
#define FOREIGN_TAG 0x10000u
typedef struct {
    Link tag; /* defining instance and tag index */
    uint32_t n;
    uint64_t w[MAX_PAYLOAD];
} Exn;
static Exn g_exn;          /* the exception escaping right now */
static Exn g_foreign[256]; /* exceptions passing through instances that do not know their tag */
static uint32_t g_nforeign;

static Link tag_owner(int slot, uint32_t tag) {
    for (int hops = 0; hops < MAX_SLOTS && tag < (uint32_t)g_slots[slot].ntags; hops++) {
        Link l = g_slots[slot].tags[tag];
        slot = l.slot;
        tag = l.func;
    }
    return (Link){slot, tag};
}

/* Read the exception instance `j` of slot `slot` let escape; one it merely passed on stays as it is. */
static void exn_take(int slot, const CwJit *j) {
    uint64_t h = clever_wasm_exception(j->vm, j->vm_words);
    if (!h) return;
    uint32_t tag = (uint32_t)h;
    if (tag >= FOREIGN_TAG) { g_exn = g_foreign[(tag - FOREIGN_TAG) & 255u]; return; }
    g_exn.tag = tag_owner(slot, tag);
    g_exn.n = (uint32_t)((h >> 32) & 0xFFFFu);
    for (uint32_t i = 0; i < g_exn.n && i < MAX_PAYLOAD; i++) g_exn.w[i] = clever_wasm_exception_word(j->vm, j->vm_words, i);
}

/* Throw g_exn from the pending import call of instance `j`. Native frames have no handlers, so a call
 * made by one (no interpreter frame is suspended) just reports the exception. */
static uint32_t exn_raise(int slot, CwJit *j) {
    const Slot *s = &g_slots[slot];
    uint32_t tag = FOREIGN_TAG, n = g_exn.n < MAX_PAYLOAD ? g_exn.n : MAX_PAYLOAD;
    for (uint32_t i = 0; i < (uint32_t)s->ntags && tag == FOREIGN_TAG; i++) {
        Link o = tag_owner(slot, i);
        if (o.slot == g_exn.tag.slot && o.func == g_exn.tag.func) tag = i;
    }
    if (tag == FOREIGN_TAG && g_exn.tag.slot == slot) tag = g_exn.tag.func;
    if (tag == FOREIGN_TAG) {
        g_foreign[g_nforeign & 255u] = g_exn;
        tag += g_nforeign++ & 255u;
        n = 0;
    }
    return clever_wasm_throw_host(j->vm, j->vm_words, tag, g_exn.w, n) == 0 ? 0u : 12u;
}

static uint32_t host_call(Slot *s, int jit, uint32_t func_idx, const uint64_t *args, uint32_t nargs,
                          uint64_t *results, uint32_t nresults) {
    for (uint32_t i = 0; i < nresults; i++) results[i] = 0;
    if (func_idx >= (uint32_t)s->nlinks || s->links[func_idx].slot < 0) return 0;
    Slot *t = &g_slots[s->links[func_idx].slot];
    uint64_t r[MAX_RES] = {0};
    uint32_t n = 0;
    if (!t->loaded) return 24u;
    uint32_t rc = cw_jit_call(jit ? &t->jj : &t->ji, s->links[func_idx].func, args, nargs, SPEC_FUEL, r, &n);
    for (uint32_t i = 0; i < nresults && i < n && i < MAX_RES; i++) results[i] = r[i];
    if (rc == 12u) {
        exn_take((int)(t - g_slots), jit ? &t->jj : &t->ji);
        return exn_raise((int)(s - g_slots), jit ? &s->jj : &s->ji);
    }
    return rc;
}

static uint32_t host_interp(void *ud, uint32_t func_idx, const uint64_t *args, uint32_t nargs,
                            uint64_t *results, uint32_t nresults) {
    return host_call(ud, 0, func_idx, args, nargs, results, nresults);
}

static uint32_t host_jit(void *ud, uint32_t func_idx, const uint64_t *args, uint32_t nargs,
                         uint64_t *results, uint32_t nresults) {
    return host_call(ud, 1, func_idx, args, nargs, results, nresults);
}

static int slot_init(Slot *s) {
    if (s->inited) return 0;
    if (cw_jit_init(&s->ji, CW_JIT_DEFAULT_VM_WORDS, SPEC_MEM_BYTES) != 0) return -1;
    if (cw_jit_init(&s->jj, CW_JIT_DEFAULT_VM_WORDS, SPEC_MEM_BYTES) != 0) { cw_jit_free(&s->ji); return -1; }
    cw_jit_set_host_fn(&s->ji, host_interp, s);
    cw_jit_set_host_fn(&s->jj, host_jit, s);
    s->inited = 1;
    return 0;
}

static void cmd_load(int slot, const char *path) {
    if (slot < 0 || slot >= MAX_SLOTS) { printf("L 998 998 998\n"); return; }
    Slot *s = &g_slots[slot];
    if (slot_init(s) != 0) { printf("L 997 997 997\n"); return; }
    cw_jit_reset(&s->ji);
    cw_jit_reset(&s->jj);
    cw_jit_set_host_fn(&s->ji, host_interp, s);
    cw_jit_set_host_fn(&s->jj, host_jit, s);
    free(s->wasm);
    s->wasm = NULL;
    s->loaded = 0;
    size_t len = 0;
    uint8_t *wasm = read_file(path, &len);
    if (!wasm) { printf("L 996 996 996\n"); return; }
    uint32_t li = cw_jit_load(&s->ji, wasm, len), lj = cw_jit_load(&s->jj, wasm, len), cst = 0;
    if (li == 0 && lj == 0) {
        cst = cw_jit_compile(&s->jj, wasm, len);
        s->wasm = wasm;
        s->wasm_len = len;
        s->loaded = 1;
    } else {
        free(wasm);
    }
    printf("L %u %u %u\n", li, lj, cst);
}

static void cmd_call(char *rest) {
    static uint8_t name[16384];
    char *tok[MAX_ARGS + 8];
    int nt = 0;
    for (char *t = strtok(rest, " \t"); t && nt < MAX_ARGS + 8; t = strtok(NULL, " \t")) tok[nt++] = t;
    size_t name_len = 0;
    int slot = nt >= 3 ? atoi(tok[0]) : -1;
    if (slot < 0 || slot >= MAX_SLOTS || !g_slots[slot].loaded ||
        decode_hex(tok[1], name, sizeof name, &name_len) != 0) {
        printf("C 998 998 0 0 - 0 -\n");
        return;
    }
    Slot *s = &g_slots[slot];
    uint32_t nargs = (uint32_t)strtoul(tok[2], NULL, 10);
    if (nargs > MAX_ARGS) nargs = MAX_ARGS;
    uint64_t args[MAX_ARGS] = {0};
    for (uint32_t i = 0; i < nargs && (int)(3 + i) < nt; i++) args[i] = strtoull(tok[3 + i], NULL, 10);
    uint32_t func = clever_wasm_find_export(s->wasm, s->wasm_len, s->ji.vm, s->ji.vm_words,
                                            name_len ? name : (const uint8_t *)"", name_len);
    if (func == 0xFFFFFFFFu) { printf("C 20 20 0 0 - 0 -\n"); return; }
    int native = cw_jit_native(&s->jj, func);
    uint64_t ri[MAX_RES] = {0}, rj[MAX_RES] = {0};
    uint32_t ni = 0, nj = 0;
    uint32_t si = cw_jit_call(&s->ji, func, args, nargs, SPEC_FUEL, ri, &ni);
    uint32_t sj = si == 5u ? 5u : cw_jit_call(&s->jj, func, args, nargs, 0, rj, &nj);
    if (si != 0) ni = 0;
    if (sj != 0) nj = 0;
    printf("C %u %u %d %u ", si, sj, native, ni);
    print_res(ri, ni);
    printf(" %u ", nj);
    print_res(rj, nj);
    fputc('\n', stdout);
}

int main(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[1], "session") != 0) {
        fprintf(stderr, "usage: %s session\n", argv[0]);
        return 2;
    }
    static char line[1 << 16];
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (!n) continue;
        if (!strcmp(line, "QUIT")) break;
        if (!strncmp(line, "VALIDATE ", 9)) {
            size_t len = 0;
            uint8_t *wasm = read_file(line + 9, &len);
            printf("V %u\n", wasm ? clever_wasm_validate(wasm, len) : 999u);
            free(wasm);
        } else if (!strncmp(line, "LINK ", 5)) {
            char *t = strtok(line + 5, " ");
            int slot = t ? atoi(t) : -1;
            if (slot >= 0 && slot < MAX_SLOTS) {
                Slot *s = &g_slots[slot];
                s->nlinks = s->ntags = 0;
                while ((t = strtok(NULL, " ")) && s->nlinks < MAX_LINKS) {
                    if (*t == 'T') {
                        char *c = strchr(t, ':');
                        int from = atoi(t + 1);
                        if (c && from >= 0 && from < MAX_SLOTS && s->ntags < MAX_LINKS)
                            s->tags[s->ntags++] = (Link){.slot = from, .func = (uint32_t)strtoul(c + 1, NULL, 10)};
                        continue;
                    }
                    char *colon = strchr(t, ':');
                    int target = colon ? atoi(t) : -1;
                    s->links[s->nlinks++] = (Link){.slot = target < MAX_SLOTS ? target : -1,
                                                   .func = colon ? (uint32_t)strtoul(colon + 1, NULL, 10) : 0u};
                }
            }
            printf("K\n");
        } else if (!strncmp(line, "LOAD ", 5)) {
            char *sp = strchr(line + 5, ' ');
            if (!sp) printf("L 999 999 999\n");
            else { *sp = '\0'; cmd_load(atoi(line + 5), sp + 1); }
        } else if (!strncmp(line, "CALL ", 5)) {
            cmd_call(line + 5);
        } else if (!strncmp(line, "WORD ", 5)) {
            char *end = NULL;
            long slot = strtol(line + 5, &end, 10);
            unsigned long at = strtoul(end, NULL, 10);
            if (slot < 0 || slot >= MAX_SLOTS || !g_slots[slot].loaded || at >= g_slots[slot].ji.vm_words) printf("W 0 0\n");
            else printf("W %llu %llu\n", (unsigned long long)g_slots[slot].ji.vm[at], (unsigned long long)g_slots[slot].jj.vm[at]);
        } else {
            printf("E unknown\n");
        }
        fflush(stdout);
    }
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (g_slots[i].inited) { cw_jit_free(&g_slots[i].ji); cw_jit_free(&g_slots[i].jj); }
        free(g_slots[i].wasm);
    }
    cw_jit_cache_clear();
    return 0;
}
