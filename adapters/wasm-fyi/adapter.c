/* wasm.fyi adapter for clever-wasm: protocol v1, NDJSON over stdio (adapters/PROTOCOL.md upstream).
 *
 *   --backend=jit      native JIT for the host CPU; a module it declines runs in the interpreter
 *   --backend=interp   the bytecode interpreter only
 *
 * Timed regions contain engine calls only: no JSON, no file I/O, no allocation of this program's own.
 * One source file for AArch64 (macOS, Linux, Android) and x86_64 (Linux). */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _GNU_SOURCE
#endif
#if defined(__aarch64__)
#include "arm64_jit.h"
#elif defined(__x86_64__)
#include "x86_64_jit.h"
#else
#error "clever-wasm: AArch64 or x86_64 required"
#endif
#include "cw_interp.h"
#include "wasi_p1.h" /* wasi_p1_func_sig */

#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

/* Interpreter workspace (vmBuf) layout, src/vm_layout.clvr. */
#define HDR_MEM_PAGES 5u
#define HDR_START_FUNC 9u
#define HDR_MEM_EXT 29u /* not a single i32 memory */
#define HDR_W3X 31u     /* extension block; word 0: 1-byte pages */
#define NO_START 0xffffffffull
#define OFF_VSTACK 159264ull
#define OFF_BRTAB 450080ull
#define OFF_CODE 712224ull

#define RC_WORKSPACE 22u
#define RC_MEMORY 23u
#define RC_UNSUPPORTED 24u

#define MEM_BYTES (4ull << 30) /* address space only: pages are committed on first touch */
#define MAX_WORDS (1ull << 27)
#define CHUNK 4096u
#define PAGE 65536ull
#define MAX_SLOTS 64
#define MAX_ARGS 64
#define MAX_RESULTS 2048 /* a v128 takes two */
#define MAX_IMPORTS 16

/* The non-zero parts, in 4 KiB chunks, of a range that is otherwise zero. */
typedef struct { uint64_t off, len; } Run;
typedef struct { Run *run; size_t n, cap; } Sparse;

typedef struct {
    int live, dropped, refs;
    unsigned id;
    uint8_t *wasm;
    size_t len;
    uint64_t words;
    CwJit pristine;                 /* the instance compile loaded; never called */
    int snapshot;                   /* instantiate by copying from it; else by loading again */
    Sparse vm, mem;
    int nimports;                   /* -1: something other than env.host_id / env.host_add */
    uint8_t import[MAX_IMPORTS];    /* 0 = host_id, 1 = host_add */
} Module;

typedef struct {
    int live;
    unsigned id;
    Module *m;
    CwJit jit;
} Instance;

static Module modules[MAX_SLOTS];
static Instance instances[MAX_SLOTS];
static unsigned next_module = 1, next_instance = 1;
static int use_jit = 1;

static uint64_t now_ns(void) {
    struct timespec ts;
#ifdef __APPLE__
    clock_gettime(CLOCK_UPTIME_RAW, &ts); /* CLOCK_MONOTONIC ticks in microseconds there */
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t rss_bytes(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru)) return 0;
#ifdef __APPLE__
    return (uint64_t)ru.ru_maxrss;
#else
    return (uint64_t)ru.ru_maxrss * 1024u;
#endif
}

/* ---- replies ---- */
static void fail(const char *status, const char *what, const char *detail) {
    printf("{\"ok\":false,\"status\":\"%s\",\"error\":\"%s", status, what);
    for (const char *p = detail; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c >= 0x20) putchar(c);
        else printf("\\u%04x", c);
    }
    fputs("\"}\n", stdout);
}

static void fail_rc(const char *phase, uint32_t rc) {
    static const char *const traps[] = {
        "", "unreachable", "integer divide by zero", "integer overflow", "out of bounds memory access",
        "out of fuel", "call stack exhausted", "value stack exhausted", "undefined table element",
        "uninitialized table element", "indirect call type mismatch", "out of bounds table access"};
    char msg[96];
    if (rc < sizeof traps / sizeof *traps) snprintf(msg, sizeof msg, "%s: wasm trap: %s", phase, traps[rc]);
    else if (rc < 20u || (rc >= 27u && rc <= 30u)) snprintf(msg, sizeof msg, "%s: wasm trap (status %u)", phase, rc);
    else if (rc == 145u || rc == 146u) snprintf(msg, sizeof msg, "%s: module exceeds an engine limit (status %u)", phase, rc);
    else if (rc >= 100u) snprintf(msg, sizeof msg, "%s: invalid module (status %u)", phase, rc);
    else snprintf(msg, sizeof msg, "%s: engine error (status %u)", phase, rc);
    fail(rc == RC_UNSUPPORTED || rc == 145u || rc == 146u ? "unsupported" : "failed", msg, "");
}

/* ---- requests: one flat JSON object per line ---- */
static const char *value_of(const char *line, const char *key) {
    size_t n = strlen(key);
    int depth = 0;
    for (const char *p = line; *p; p++) {
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') depth--;
        else if (*p == '"') {
            const char *s = ++p;
            while (*p && *p != '"') p += *p == '\\' && p[1] ? 2 : 1;
            if (!*p) return NULL;
            if (depth != 1 || (size_t)(p - s) != n || memcmp(s, key, n)) continue;
            const char *q = p + 1;
            while (*q == ' ' || *q == '\t') q++;
            if (*q != ':') continue; /* a string value that looks like the key */
            for (q++; *q == ' ' || *q == '\t'; q++) {}
            return q;
        }
    }
    return NULL;
}

static int hex4(const char *p, unsigned *out) {
    *out = 0;
    for (int i = 0; i < 4; i++) {
        unsigned c = (unsigned char)p[i], d = c - '0' < 10u ? c - '0' : (c | 32u) - 'a' < 6u ? (c | 32u) - 'a' + 10u : 16u;
        if (d > 15u) return 0;
        *out = *out << 4 | d;
    }
    return 1;
}

static int get_str(const char *line, const char *key, char *out, size_t cap) {
    const char *p = value_of(line, key);
    size_t n = 0;
    out[0] = 0;
    if (!p || *p++ != '"') return 0;
    while (*p && *p != '"') {
        unsigned c = (unsigned char)*p++;
        if (c == '\\' && *p) {
            c = (unsigned char)*p++;
            if (c == 'u') {
                unsigned lo;
                if (!hex4(p, &c)) return 0;
                p += 4;
                if (c >= 0xd800u && c < 0xe000u) { /* a surrogate pair, or nothing that has a UTF-8 form */
                    if (c >= 0xdc00u || p[0] != '\\' || p[1] != 'u' || !hex4(p + 2, &lo) || lo < 0xdc00u || lo > 0xdfffu) return 0;
                    c = 0x10000u + ((c - 0xd800u) << 10) + (lo - 0xdc00u);
                    p += 6;
                }
                if (n + 4 >= cap) return 0;
                if (c >= 0x10000u) { out[n++] = (char)(0xf0u | c >> 18); out[n++] = (char)(0x80u | (c >> 12 & 63u)); }
                else if (c >= 0x800u) out[n++] = (char)(0xe0u | c >> 12);
                if (c >= 0x800u) out[n++] = (char)(0x80u | (c >> 6 & 63u));
                else if (c >= 0x80u) out[n++] = (char)(0xc0u | c >> 6);
                out[n++] = (char)(c >= 0x80u ? 0x80u | (c & 63u) : c);
                continue;
            }
            c = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
        }
        if (n + 1 >= cap) return 0;
        out[n++] = (char)c;
    }
    out[n] = 0;
    return *p == '"';
}

static uint64_t get_int(const char *line, const char *key, uint64_t def, uint64_t min) {
    const char *p = value_of(line, key);
    uint64_t v = p ? strtoull(p, NULL, 10) : def;
    return v < min ? min : v;
}

/* Integers, or integers in strings (64-bit values). Returns -1 when there are too many. */
static int get_args(const char *line, uint64_t *args) {
    const char *p = value_of(line, "args");
    int n = 0;
    if (!p || *p != '[') return 0;
    for (p++;;) {
        while (*p == ' ' || *p == ',' || *p == '"' || *p == '\t') p++;
        char *end;
        uint64_t v = strtoull(p, &end, 10); /* accepts a minus sign and wraps */
        if (end == p) return n;
        if (n == MAX_ARGS) return -1;
        args[n++] = v;
        p = end;
    }
}

static unsigned get_id(const char *line, const char *key, char prefix) {
    char s[32];
    return get_str(line, key, s, sizeof s) && s[0] == prefix ? (unsigned)strtoul(s + 1, NULL, 10) : 0;
}

/* ---- modules ---- */
static uint8_t *slurp(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    long n;
    uint8_t *p = NULL;
    if (f && !fseek(f, 0, SEEK_END) && (n = ftell(f)) >= 0 && !fseek(f, 0, SEEK_SET) && (p = malloc((size_t)n + 1u))) {
        *len = fread(p, 1, (size_t)n, f);
        if (*len != (size_t)n) { free(p); p = NULL; }
    }
    if (f) fclose(f);
    return p;
}

static int leb(const uint8_t **p, const uint8_t *end, uint32_t *v) {
    *v = 0;
    for (unsigned s = 0; s < 35u && *p < end; s += 7) {
        uint8_t b = *(*p)++;
        *v |= (uint32_t)(b & 127u) << s;
        if (b < 128u) return 1;
    }
    return 0;
}

/* The protocol defines env.host_id (and the reference adapter env.host_add) as the only imports. */
static void read_imports(Module *m) {
    const uint8_t *p = m->wasm + 8, *end = m->wasm + m->len;
    m->nimports = 0;
    while (p < end) {
        uint8_t id = *p++;
        uint32_t size, count;
        if (!leb(&p, end, &size) || size > (size_t)(end - p)) return;
        if (id != 2u) { p += size; continue; }
        end = p + size;
        if (!leb(&p, end, &count)) count = 0;
        m->nimports = -1;
        if (count > MAX_IMPORTS) return;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t *s[2];
            uint32_t n[2], type;
            for (int k = 0; k < 2; k++) {
                if (!leb(&p, end, &n[k]) || n[k] > (size_t)(end - p)) return;
                s[k] = p;
                p += n[k];
            }
            if (p == end || *p++ != 0 || !leb(&p, end, &type)) return;
            int add = n[1] == 8 && !memcmp(s[1], "host_add", 8), id_ = n[1] == 7 && !memcmp(s[1], "host_id", 7);
            char sig[16];
            if (n[0] != 3 || memcmp(s[0], "env", 3) || (!add && !id_) ||
                wasi_p1_func_sig(m->wasm, m->len, i, sig, sizeof sig) || strcmp(sig, add ? "ii>i" : "i>i")) return;
            m->import[i] = (uint8_t)add;
        }
        m->nimports = (int)count;
        return;
    }
}

/* Compiled code calls this once per import call (calls/wasm-to-host: about five cycles a call). Its
 * own cache line keeps that cost from depending on how much host code the linker puts before it. */
__attribute__((aligned(64))) static uint32_t host_call(void *ud, uint32_t f, const uint64_t *a, uint32_t n,
                                                       uint64_t *r, uint32_t nr) {
    const Module *m = ud;
    if ((int)f >= m->nimports || !n || !nr) return RC_UNSUPPORTED; /* a start function calling an unknown import */
    r[0] = m->import[f] ? (uint32_t)(a[0] + a[1]) : (uint32_t)a[0];
    return 0;
}

static int zero(const uint8_t *p, size_t n) { return !n || (!p[0] && !memcmp(p, p + 1, n - 1)); }

/* Which of `n` pages from `page` (aligned) nobody ever touched, as far as the kernel can tell: those
 * are zero, and reading them would fault them in. Pages paged out count as touched. One system call
 * for the whole window, because the workspace is mostly empty reserved tables. */
enum { WINDOW = 256 };

static void touched_pages(const uint8_t *page, size_t n, size_t size, int private, uint8_t touched[WINDOW]) {
    memset(touched, 1, WINDOW);
#ifdef __APPLE__
    (void)private;
    char v[WINDOW];
    if (mincore((void *)page, n * size, v) == 0)
        for (size_t i = 0; i < n; i++) touched[i] = (v[i] & 127) != 0; /* bit 7 only says "anonymous" */
#elif defined(__linux__)
    /* mincore does not tell a page in swap from one that never existed; pagemap does (bits 62, 63).
     * It knows only this mapping, and the linear memory may have been written through an alias. */
    static int fd = -2;
    uint64_t v[WINDOW];
    if (private && fd == -2) fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (private && fd >= 0 && pread(fd, v, n * 8, (off_t)((uintptr_t)page / size * 8)) == (ssize_t)(n * 8))
        for (size_t i = 0; i < n; i++) touched[i] = (v[i] >> 62) != 0;
#else
    (void)page;
    (void)n;
    (void)size;
    (void)private;
#endif
}

static int find_runs(Sparse *s, const uint8_t *base, uint64_t lo, uint64_t hi, int private) {
    static size_t page;
    if (!page) page = (size_t)sysconf(_SC_PAGESIZE);
    uint8_t touched[WINDOW];
    uintptr_t first = 0, last = ((uintptr_t)(base + hi) + page - 1) / page; /* page numbers; `touched` starts at first */
    size_t n;
    for (uint64_t at = lo; at < hi; at += n) {
        uintptr_t no = (uintptr_t)(base + at) / page;
        if (!first || no - first >= WINDOW) {
            first = no;
            touched_pages((const uint8_t *)(no * page), last - no < WINDOW ? last - no : WINDOW, page, private, touched);
        }
        n = (touched[no - first] ? CHUNK : page); /* aligned: never reads into the next page */
        n -= (uintptr_t)(base + at) & (n - 1u);
        if (n > hi - at) n = (size_t)(hi - at);
        if (!touched[no - first] || zero(base + at, n)) continue;
        if (s->n && s->run[s->n - 1].off + s->run[s->n - 1].len == at) { s->run[s->n - 1].len += n; continue; }
        if (s->n == s->cap) {
            size_t cap = s->cap ? s->cap * 2 : 32;
            Run *r = realloc(s->run, cap * sizeof *r);
            if (!r) return 0;
            s->run = r;
            s->cap = cap;
        }
        s->run[s->n++] = (Run){at, n};
    }
    return 1;
}

static void copy_runs(const Sparse *s, uint8_t *to, const uint8_t *from) {
    for (size_t i = 0; i < s->n; i++) memcpy(to + s->run[i].off, from + s->run[i].off, (size_t)s->run[i].len);
}

static void module_free(Module *m) {
    cw_jit_free(&m->pristine);
    cw_jit_cache_clear(); /* unreferenced images only */
    free(m->wasm);
    free(m->vm.run);
    free(m->mem.run);
    memset(m, 0, sizeof *m);
}

static void instance_free(Instance *i) {
    Module *m = i->m;
    i->jit.image = NULL; /* borrowed from the module */
    cw_jit_free(&i->jit);
    memset(i, 0, sizeof *i);
    if (--m->refs == 0 && m->dropped) module_free(m);
}

static void op_compile(const char *line) {
    static char path[16384];
    Module *m = NULL;
    for (int i = 0; i < MAX_SLOTS && !m; i++) if (!modules[i].live) m = &modules[i];
    if (!m) { fail("failed", "too many live modules", ""); return; }
    if (!get_str(line, "path", path, sizeof path)) { fail("failed", "compile needs a path", ""); return; }
    if (!(m->wasm = slurp(path, &m->len))) { fail("failed", "cannot read ", path); return; }
    if (m->len >= 8) read_imports(m);

    /* Each byte of code is at most one two-word instruction; tables and segments need the slack. */
    CwJit *j = &m->pristine;
    uint32_t rc = RC_WORKSPACE;
    uint64_t ns = 0;
    for (m->words = OFF_CODE + 2u * m->len + 65536u; rc == RC_WORKSPACE && m->words <= MAX_WORDS; m->words *= 2) {
        if (cw_jit_init(j, m->words, MEM_BYTES)) { module_free(m); fail("failed", "cannot reserve memory", ""); return; }
        cw_jit_set_host_fn(j, host_call, m);
        uint64_t t = now_ns();
        rc = cw_jit_load(j, m->wasm, m->len);
        if (rc == 0 && use_jit) {
            uint32_t jrc = cw_jit_compile(j, m->wasm, m->len);
            if (jrc && jrc != RC_UNSUPPORTED) rc = jrc;
        }
        ns += now_ns() - t;
        if (rc == 0) break;
        cw_jit_free(j);
    }
    if (rc) { module_free(m); fail_rc("compile", rc); return; }

    /* Without a start function the post-load state is a pure function of the module: copy it. Several
     * memories, 64-bit ones and 1-byte pages have their own layouts: load those modules again. */
    m->snapshot = j->vm[HDR_START_FUNC] == NO_START && !j->vm[HDR_MEM_EXT] && !j->vm[j->vm[HDR_W3X]] &&
                  /* the interpreter's stacks are dead between calls */
                  find_runs(&m->vm, (const uint8_t *)j->vm, 0, OFF_VSTACK * 8u, 1) &&
                  find_runs(&m->vm, (const uint8_t *)j->vm, OFF_BRTAB * 8u, m->words * 8u, 1) &&
                  find_runs(&m->mem, j->mem, j->init_begin, j->init_end, 0);
    m->live = 1;
    m->id = next_module++;
    printf("{\"ok\":true,\"module_id\":\"m%u\",\"time_ns\":%" PRIu64 ",\"rss_bytes\":%" PRIu64 ",\"tier\":\"%s\"}\n",
           m->id, ns, rss_bytes(), j->image ? "jit" : "interpreter");
}

static uint32_t restore(const Module *m, CwJit *j) {
    const CwJit *from = &m->pristine;
    uint64_t bytes = from->vm[HDR_MEM_PAGES] * PAGE;
    copy_runs(&m->vm, (uint8_t *)j->vm, (const uint8_t *)from->vm);
    if (bytes && mprotect(j->mem, (size_t)bytes, PROT_READ | PROT_WRITE)) return RC_MEMORY;
    copy_runs(&m->mem, j->mem, from->mem);
    j->ctx->reserved[0] = bytes;
    j->ctx->memlim = (int64_t)bytes - 8;
    return 0;
}

static void op_instantiate(const char *line) {
    unsigned id = get_id(line, "module_id", 'm');
    char imports[32];
    Module *m = NULL;
    Instance *in = NULL;
    for (int i = 0; i < MAX_SLOTS; i++) {
        if (modules[i].live && !modules[i].dropped && modules[i].id == id) m = &modules[i];
        if (!instances[i].live && !in) in = &instances[i];
    }
    if (!m) { fail("failed", "unknown module_id", ""); return; }
    if (!in) { fail("failed", "too many live instances", ""); return; }
    if (get_str(line, "imports", imports, sizeof imports) && strcmp(imports, "none") && strcmp(imports, "host_bench")) {
        fail("unsupported", "unknown import set ", imports);
        return;
    }
    if (m->nimports < 0 || (m->nimports && strcmp(imports, "host_bench"))) {
        fail("unsupported", "the module imports something this request does not provide", "");
        return;
    }
    uint64_t t = now_ns();
    uint32_t rc = cw_jit_init(&in->jit, m->words, MEM_BYTES) ? RC_WORKSPACE : 0;
    if (rc == 0) {
        cw_jit_set_host_fn(&in->jit, host_call, m);
        rc = m->snapshot ? restore(m, &in->jit) : cw_jit_load(&in->jit, m->wasm, m->len);
        if (rc == 0) in->jit.image = m->pristine.image; /* borrowed: modules outlive their instances */
    }
    uint64_t ns = now_ns() - t;
    if (rc) {
        in->jit.image = NULL;
        cw_jit_free(&in->jit);
        memset(in, 0, sizeof *in);
        fail_rc("instantiate", rc);
        return;
    }
    in->live = 1;
    in->id = next_instance++;
    in->m = m;
    m->refs++;
    printf("{\"ok\":true,\"instance_id\":\"i%u\",\"time_ns\":%" PRIu64 ",\"rss_bytes\":%" PRIu64 "}\n", in->id, ns, rss_bytes());
}

static void op_call(const char *line) {
    unsigned id = get_id(line, "instance_id", 'i');
    Instance *in = NULL;
    for (int i = 0; i < MAX_SLOTS; i++) if (instances[i].live && instances[i].id == id) in = &instances[i];
    if (!in) { fail("failed", "unknown instance_id", ""); return; }
    char name[1024], sig[MAX_ARGS + 1100];
    if (!get_str(line, "export", name, sizeof name)) { fail("failed", "call needs an export", ""); return; }
    CwJit *j = &in->jit;
    uint32_t f = clever_wasm_find_export(in->m->wasm, in->m->len, j->vm, j->vm_words, (const uint8_t *)name, strlen(name));
    if (f == 0xffffffffu) { fail("failed", "no exported function ", name); return; }
    uint64_t args[MAX_ARGS];
    int n = get_args(line, args);
    if (wasi_p1_func_sig(in->m->wasm, in->m->len, f, sig, sizeof sig) || strchr(sig, 'v') || strchr(sig, 'r')) {
        fail("unsupported", "only numeric signatures can be called", "");
        return;
    }
    const char *gt = strchr(sig, '>');
    if (n != gt - sig) { fail("failed", "wrong number of arguments for ", name); return; }
    for (int k = 0; k < n; k++) if (sig[k] == 'i' || sig[k] == 'f') args[k] = (uint32_t)args[k];

    static uint64_t results[MAX_RESULTS];
    uint64_t samples = get_int(line, "samples", 1, 1), warmup = get_int(line, "warmup", 0, 0), repeat = get_int(line, "repeat", 1, 1);
    uint64_t *ns = samples < 1u << 24 ? calloc((size_t)samples, sizeof *ns) : NULL;
    if (!ns) { fail("failed", "too many samples", ""); return; }
    CwJitFn fn;
    int fast = j->image && cw_jit_prepare(j, f, &fn) == 0;
    uint32_t rc = 0, nres = 0, nargs = (uint32_t)n;
    for (uint64_t i = 0; i < warmup && !rc; i++) rc = cw_jit_call(j, f, args, nargs, 0, results, &nres);
    for (uint64_t s = 0; s < samples && !rc; s++) {
        uint64_t t = now_ns();
        if (fast) for (uint64_t i = 0; i < repeat && !rc; i++) rc = cw_jit_call_fn(j, &fn, args, nargs, results, &nres);
        else for (uint64_t i = 0; i < repeat && !rc; i++) rc = cw_jit_call(j, f, args, nargs, 0, results, &nres);
        ns[s] = now_ns() - t;
    }
    if (rc) {
        fail_rc("call", rc);
    } else {
        printf("{\"ok\":true,\"first_ns\":%" PRIu64 ",\"samples_ns\":[", ns[0]);
        for (uint64_t s = 0; s < samples; s++) printf("%s%" PRIu64, s ? "," : "", ns[s]);
        printf("],\"rss_bytes\":%" PRIu64 ",\"results\":[", rss_bytes());
        for (uint32_t r = 0; r < nres && r < strlen(gt + 1); r++) printf("%s\"%" PRIu64 "\"", r ? "," : "", results[r]);
        fputs("]}\n", stdout);
    }
    free(ns);
}

static void op_drop(const char *line) {
    unsigned i = get_id(line, "instance_id", 'i'), m = get_id(line, "module_id", 'm');
    for (int k = 0; k < MAX_SLOTS; k++) if (i && instances[k].live && instances[k].id == i) instance_free(&instances[k]);
    for (int k = 0; k < MAX_SLOTS; k++) {
        if (!m || !modules[k].live || modules[k].id != m) continue;
        modules[k].dropped = 1;
        if (!modules[k].refs) module_free(&modules[k]);
    }
    puts("{\"ok\":true}");
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--backend=interp")) use_jit = 0;
        else if (strcmp(argv[i], "--backend=jit")) { fprintf(stderr, "usage: %s [--backend=jit|interp]\n", argv[0]); return 2; }
    }
    /* wasm.fyi times single-threaded compilation (GOVERNANCE.md: one compiler thread). The host
     * compiles with up to 8 threads by default, and CW_JIT_FORCE_THREADS would override a 1. */
    setenv("CW_JIT_THREADS", "1", 1);
    unsetenv("CW_JIT_FORCE_THREADS");
    char *line = NULL, op[32];
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stdin)) >= 0) {
        if ((ssize_t)strspn(line, " \t\r\n") == n) continue; /* blank; every other line gets a reply */
        if (!get_str(line, "op", op, sizeof op)) fail("failed", "expected a JSON object with an op", "");
        else if (!strcmp(op, "info")) {
            uint32_t v = clever_wasm_version();
            printf("{\"ok\":true,\"id\":\"clever-wasm\",\"version\":\"%u.%u.%u\",\"backend\":\"%s\",\"kind\":\"%s\",\"rss_bytes\":%" PRIu64
                   ",\"capabilities\":[\"compile\",\"instantiate\",\"call\",\"host_call\"]}\n",
                   v >> 16 & 255u, v >> 8 & 255u, v & 255u, use_jit ? "jit" : "interp", use_jit ? "jit" : "interpreter", rss_bytes());
        } else if (!strcmp(op, "compile")) op_compile(line);
        else if (!strcmp(op, "instantiate")) op_instantiate(line);
        else if (!strcmp(op, "call")) op_call(line);
        else if (!strcmp(op, "drop")) op_drop(line);
        else if (!strcmp(op, "quit")) { puts("{\"ok\":true}"); break; }
        else fail("unsupported", "unknown op ", op);
        fflush(stdout);
    }
    free(line);
    return 0;
}
