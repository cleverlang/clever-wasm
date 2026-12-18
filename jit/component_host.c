/* clever-wasm Component Model host. See component_host.h for the overview. */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _GNU_SOURCE
#endif
#if defined(__aarch64__)
#include "arm64_jit.h"
#define CW_ARCH "arm64"
#elif defined(__x86_64__)
#include "x86_64_jit.h"
#define CW_ARCH "x86_64"
#else
#error "clever-wasm: unsupported host"
#endif
#include "component_host.h"
#include "cw_component.h"
#include "cw_interp.h"
#include "wasi_p2.h"

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>

/* ---- constants shared with src/component_model.clvr ---- */
enum { X_FUNC, X_VALUE, X_TYPE, X_COMPONENT, X_INSTANCE, X_CFUNC, X_CTABLE, X_CMEM, X_CGLOBAL, X_CTYPE, X_CMODULE, X_CINSTANCE, X_CTAG, X_COUNT };
enum {
    OP_CORE_MODULE = 1, OP_CORE_INSTANTIATE, OP_CORE_EXPORTS, OP_CORE_TYPE, OP_COMPONENT, OP_END, OP_INSTANTIATE,
    OP_EXPORTS, OP_ALIAS_EXPORT, OP_ALIAS_CORE, OP_ALIAS_OUTER, OP_TYPE_VALUE, OP_TYPE_FUNC, OP_TYPE_COMPONENT,
    OP_TYPE_INSTANCE, OP_TYPE_RESOURCE, OP_LIFT, OP_LOWER, OP_RESOURCE_NEW, OP_RESOURCE_DROP, OP_RESOURCE_REP,
    OP_START, OP_IMPORT, OP_EXPORT,
};
enum { D_CORE_MODULE = 1, D_FUNC, D_VALUE_EQ, D_VALUE, D_TYPE_EQ, D_TYPE_SUB, D_COMPONENT, D_INSTANCE };
enum {
    K_BOOL = 1, K_S8, K_U8, K_S16, K_U16, K_S32, K_U32, K_S64, K_U64, K_F32, K_F64, K_CHAR, K_STRING, K_LIST,
    K_RECORD, K_TUPLE, K_VARIANT, K_ENUM, K_OPTION, K_RESULT, K_FLAGS, K_OWN, K_BORROW, K_FUNC,
};
#define V_PRIM (1ull << 32)
#define V_NONE (2ull << 32)
#define NF_PTR 1u
#define MAX_FLAT_PARAMS 16u
#define LOWER_PLAN 0u
#define LOWER_STORE 1u

#define PAGE 65536ull
#define VM_HOST_FUNC 16u     /* suspended interpreter: imported function + 1 */
#define VM_HOST_BASE 17u
#define VM_HOST_CSP 21u
#define VM_FUNCS 16928u
#define VM_VSTACK 84000u
#define VM_VSTACK_WORDS 16384u
#define VM_CSTACK 100384u
#define VM_CSTACK_FRAMES 1024u
#define VM_PAGES 5u

#define MAX_COMPONENT_INSTANCES 4096u
#define MAX_CORE_INSTANCES 4096u
#define MAX_NESTING 64u
#define MAX_RECORDS (1u << 20)  /* records elaborated, all instantiations together */
#define MAX_TYPE_WORDS (1ull << 24)
#define MAX_GLOBAL_CHAIN 64u    /* global initialized from a global initialized from ... */
#define STACK_RESERVE (2u << 20) /* host stack one guest activation may use (1024 frames) */
#define STACK_MAX (64u << 20)
#define MAX_STREAM (1ull << 29)
#define MAX_HANDLE_WORDS (1ull << 23)
#define COMPONENT_TRAP_RC 0x434d5452u
#define TRAP_EXIT_STATUS 134

/* ---- link-time arena, strings and errors ----
 * Everything below lives until cw_component_run returns. Link errors longjmp out of elaboration;
 * no guest code is on the stack at that point. */
typedef struct Chunk { struct Chunk *next; size_t used, cap; } Chunk;
typedef struct { const char *p; uint32_t n; } Str;
typedef struct { void **v; uint32_t n, cap; } Vec;

typedef struct Func Func;
typedef struct CFunc CFunc;
typedef struct CInst CInst;
typedef struct Group Group;

/* One component instance: its handle table and reentrance state. */
typedef struct {
    uint32_t id;
    uint64_t *ht, ht_len;
    int may_leave, entered;
    Vec res;                  /* CFunc* destructor (or NULL) of each resource type it defines */
} CompInst;

typedef struct { int space; void *p; } Item;
typedef struct { uint32_t n, cap; Str *names; Item *items; } Inst;

typedef struct Env {
    struct Env *up;
    CompInst *inst;
    Vec sp[X_COUNT];
} Env;

typedef enum { T_VALUE, T_FUNC, T_COMPONENT, T_INSTANCE, T_RESOURCE } TypeKind;
typedef struct { TypeKind k; uint32_t id; uint64_t pc; Env *env; } CType; /* id: arena node or resource id */
typedef struct { uint64_t pc; Env *env; } Comp;

/* ---- core modules ---- */
typedef struct { uint8_t kind; Str mod, name; const char *sig; uint8_t t, flags; uint32_t min, max; } CoreImport;
typedef struct { uint8_t kind; Str name; uint32_t idx; } CoreExport;
typedef struct { uint8_t t, flags; uint32_t min, max; } CoreLimits; /* table (t = element type) or memory */
typedef struct { uint8_t t, mut; const uint8_t *init, *init_end; } CoreGlobal;
typedef struct {
    uint8_t flags;            /* 0..7 */
    uint8_t reftype;
    uint32_t table, n;
    const uint8_t *off, *off_end, *items, *end;
} CoreElem;
typedef struct { uint8_t flags; uint32_t mem, n; const uint8_t *off, *off_end, *bytes; } CoreData;
typedef struct {
    uint64_t off;             /* in the component */
    const char **types; uint32_t ntypes;
    CoreImport *imports; uint32_t nimports;
    uint32_t nif, nit, nim, nig, nitag; /* imported functions, tables, memories, globals, tags */
    uint32_t *funcs; uint32_t nfuncs; /* type of each defined function */
    CoreLimits *tables; uint32_t ntables;
    CoreLimits *mems; uint32_t nmems;
    CoreGlobal *globals; uint32_t nglobals;
    const char **tags; uint32_t ntags; /* signature of each defined tag (section 13) */
    CoreExport *exports; uint32_t nexports;
    int64_t start;
    CoreElem *elems; uint32_t nelems;
    CoreData *datas; uint32_t ndatas;
    const uint8_t **bodies; uint32_t *body_len;
} CoreMod;

typedef struct { uint32_t enc; struct CMem *mem; CFunc *realloc; } Opts;

typedef enum { F_DEFINED, F_LOWER, F_RES_NEW, F_RES_DROP, F_RES_REP } CFuncKind;
struct CFunc {
    CFuncKind kind;
    const char *sig;          /* "iI>f": i I f F v, r funcref, e externref */
    CInst *inst; uint32_t local;  /* F_DEFINED: defined function `local` of inst */
    uint32_t gidx;            /* index in the merged module (F_DEFINED, after merging) */
    Group *mark; uint32_t mark_idx; /* import index while merging `mark` */
    CompInst *ci;
    Opts o;
    Func *f;                  /* F_LOWER */
    uint32_t rt;              /* F_RES_* */
};
typedef struct { CInst *inst; uint32_t local, gidx; CoreLimits lim; } CTable;
typedef struct CMem { CInst *inst; uint32_t local, gidx; CoreLimits lim; int canon; } CMem;
typedef struct { CInst *inst; uint32_t local, gidx; const CoreGlobal *def; } CGlobal;
typedef struct { CInst *inst; uint32_t local, gidx; const char *sig; } CTag; /* exception tag */

struct CInst {
    CoreMod *m;               /* NULL: a bag of exports */
    uint32_t id;
    CInst *uf;                /* union-find parent */
    Group *g;
    CFunc **fn; CTable **tb; CMem **me; CGlobal **gl; CTag **tg;
    uint32_t nexp; Str *names; Item *exps;
    uint32_t elem_base, data_base, *type_map;
    uint32_t nmem;            /* union-find root: memories defined in the set */
    uint32_t init;            /* merged index of the instantiation function, or UINT32_MAX */
};

struct Group {
    struct Host *h;
    uint32_t id;
    CInst **insts; uint32_t ninsts;
    CFunc **imports; uint32_t nimports;
    CwBuf wasm;
    CwJit jit;
    int live, loading;
};

struct Func {
    uint32_t type;            /* K_FUNC node */
    WasiP2Fn host;            /* host function, or: */
    CFunc *core; CFunc *post; Opts o; CompInst *ci;
};

typedef struct { CInst *inst; Func *start; } Action;

typedef struct Host {
    const CwComponentConfig *cfg;
    WasiP2 *wasi;
    const uint8_t *bytes; size_t len;
    uint64_t *ir, nir;
    uint64_t *ty, ty_len;
    Vec labels;               /* Str* by id - 1 */
    uint32_t *label_hash, label_cap;
    Vec host_ifaces;          /* HostIface* */
    uint32_t nhost_res;
    Vec comp_insts, core_insts, actions, groups;
    Vec modules;              /* CoreMod* already validated and read */
    uint32_t nesting, budget;
    Chunk *chunks;
    jmp_buf fail;
    char err[512];
    const char *why;          /* reason of a COMPONENT_TRAP_RC */
    uintptr_t stack_base;     /* guest code may nest through the host (destructors): bound its stack */
    size_t stack_limit;
    uint64_t lifted_calls;
} Host;

static _Noreturn __attribute__((format(printf, 2, 3))) void fail(Host *h, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(h->err, sizeof h->err, fmt, ap);
    va_end(ap);
    longjmp(h->fail, 1);
}

static void *alloc(Host *h, size_t n, size_t size) {
    if (size && n > (SIZE_MAX / 4) / size) fail(h, "out of memory");
    size_t bytes = (n * size + 15u) & ~(size_t)15u;
    if (bytes == 0) bytes = 16;
    Chunk *c = h->chunks;
    if (!c || c->cap - c->used < bytes) {
        size_t cap = bytes > 65536u ? bytes : 65536u;
        c = calloc(1, ((sizeof *c + 15u) & ~(size_t)15u) + cap);
        if (!c) fail(h, "out of memory");
        c->cap = cap;
        if (h->chunks && bytes > 65536u) { c->next = h->chunks->next; h->chunks->next = c; c->used = cap; }
        else { c->next = h->chunks; h->chunks = c; }
        if (c->used) return (char *)c + ((sizeof *c + 15u) & ~(size_t)15u);
    }
    void *p = (char *)c + ((sizeof *c + 15u) & ~(size_t)15u) + c->used;
    c->used += bytes;
    return p;
}
#define NEW(h, T) ((T *)alloc(h, 1, sizeof(T)))
#define NEWN(h, T, n) ((T *)alloc(h, n, sizeof(T)))

static void push(Host *h, Vec *v, void *p) {
    if (v->n == v->cap) {
        uint32_t cap = v->cap ? v->cap * 2 : 8;
        void **n = NEWN(h, void *, cap);
        if (v->n) memcpy(n, v->v, v->n * sizeof *n);
        v->v = n;
        v->cap = cap;
    }
    v->v[v->n++] = p;
}

static Str cstr(const char *s) { return (Str){s, (uint32_t)strlen(s)}; }
static int eq(Str a, Str b) { return a.n == b.n && memcmp(a.p, b.p, a.n) == 0; }
#define S(x) (int)((x).n > 200 ? 200 : (x).n), (x).p

static const char *dupn(Host *h, const char *s, size_t n) {
    char *d = NEWN(h, char, n + 1);
    memcpy(d, s, n);
    return d;
}

/* Records are produced by the verified decoder; reads stay in range even so. */
static uint64_t ir(const Host *h, uint64_t i) { return i < h->nir ? h->ir[i] : 0; }
static Str ir_str(Host *h, uint64_t w) {
    uint64_t off = w & UINT32_MAX, n = w >> 32;
    if (off > h->len || n > h->len - off) fail(h, "internal error: string out of range");
    return (Str){(const char *)h->bytes + off, (uint32_t)n};
}

/* ---- component types ---- */
static uint32_t label_id(Host *h, Str s) {
    if (h->labels.n * 2 >= h->label_cap) {
        uint32_t cap = h->label_cap ? h->label_cap * 2 : 256;
        uint32_t *t = NEWN(h, uint32_t, cap);
        for (uint32_t i = 0; i < h->labels.n; i++) {
            Str *l = h->labels.v[i];
            uint32_t x = 2166136261u;
            for (uint32_t k = 0; k < l->n; k++) x = (x ^ (uint8_t)l->p[k]) * 16777619u;
            while (t[x &= cap - 1]) x++;
            t[x] = i + 1;
        }
        h->label_hash = t;
        h->label_cap = cap;
    }
    uint32_t x = 2166136261u;
    for (uint32_t k = 0; k < s.n; k++) x = (x ^ (uint8_t)s.p[k]) * 16777619u;
    for (; h->label_hash[x &= h->label_cap - 1]; x++) {
        uint32_t id = h->label_hash[x];
        if (eq(*(Str *)h->labels.v[id - 1], s)) return id;
    }
    Str *l = NEW(h, Str);
    *l = s;
    push(h, &h->labels, l);
    return h->label_hash[x] = h->labels.n;
}

static uint32_t type_add(Host *h, uint32_t kind, uint64_t a, uint32_t n, const uint64_t *kids, const uint64_t *labels) {
    static const uint64_t none[1] = {0};
    uint64_t need = h->ty[0] + 4u + 2u * (uint64_t)n;
    if (need > h->ty_len) {
        uint64_t len = h->ty_len * 2 > need ? h->ty_len * 2 : need * 2;
        uint64_t *t = realloc(h->ty, len * sizeof *t);
        if (!t) fail(h, "out of memory");
        memset(t + h->ty_len, 0, (len - h->ty_len) * sizeof *t);
        h->ty = t;
        h->ty_len = len;
    }
    uint32_t id = cw_cm_type_add(h->ty, h->ty_len, kind, a, n, kids ? kids : none, kids ? n : 0, labels ? labels : none, labels ? n : 0);
    if (!id) fail(h, "invalid component type (too large, too deep, or a borrow in a result)");
    return id;
}
static uint32_t prim(Host *h, uint32_t kind) { return type_add(h, kind, 0, 0, NULL, NULL); }

static uint32_t ty_kind(const Host *h, uint32_t t) { return (uint32_t)(h->ty[t] & 0xff); }
static uint32_t ty_flat(const Host *h, uint32_t t) { return t ? (uint32_t)((h->ty[t] >> 8) & 0xff) : 0; }
static uint32_t ty_lg(const Host *h, uint32_t t) { return (uint32_t)((h->ty[t] >> 16) & 0xf); }
static uint32_t ty_flags(const Host *h, uint32_t t) { return t ? (uint32_t)((h->ty[t] >> 24) & 0xf) : 0; }
static uint32_t ty_n(const Host *h, uint32_t t) { return (uint32_t)(h->ty[t] >> 40); }
static uint64_t ty_size(const Host *h, uint32_t t) { return h->ty[t + 1]; }
static uint64_t ty_a(const Host *h, uint32_t t) { return h->ty[t + 3]; }
static uint32_t ty_kid(const Host *h, uint32_t t, uint32_t i) { return (uint32_t)h->ty[t + 4 + i]; }
static Str ty_label(const Host *h, uint32_t t, uint32_t i) {
    uint64_t l = h->ty[t + 4 + ty_n(h, t) + i];
    return l ? *(Str *)h->labels.v[l - 1] : (Str){"", 0};
}
static uint32_t func_params(const Host *h, uint32_t f) { return ty_kid(h, f, 0); }
static uint32_t func_result(const Host *h, uint32_t f) { return (uint32_t)ty_a(h, f); }

static uint32_t func_type(Host *h, uint32_t n, const uint64_t *kids, const uint64_t *labels, uint32_t result) {
    /* a = 1 permits an empty parameter list */
    uint64_t params = type_add(h, K_RECORD, 1, n, kids, labels);
    return type_add(h, K_FUNC, result, 1, &params, NULL);
}

static CType *new_type(Host *h, TypeKind k, uint32_t id) {
    CType *t = NEW(h, CType);
    t->k = k;
    t->id = id;
    return t;
}

static void inst_add(Host *h, Inst *i, Str name, Item it) {
    if (i->n == i->cap) {
        uint32_t cap = i->cap ? i->cap * 2 : 8;
        Str *ns = NEWN(h, Str, cap);
        Item *is = NEWN(h, Item, cap);
        if (i->n) { memcpy(ns, i->names, i->n * sizeof *ns); memcpy(is, i->items, i->n * sizeof *is); }
        i->names = ns;
        i->items = is;
        i->cap = cap;
    }
    i->names[i->n] = name;
    i->items[i->n++] = it;
}
static Item *inst_find(const Inst *i, Str name) {
    for (uint32_t k = 0; k < i->n; k++) if (eq(i->names[k], name)) return &i->items[k];
    return NULL;
}

/* Core signature of a lifted / lowered component function. */
static const char *core_sig(Host *h, uint32_t ftype, int lower) {
    uint8_t p[MAX_FLAT_PARAMS], r[2];
    uint32_t P = func_params(h, ftype), R = func_result(h, ftype);
    char s[MAX_FLAT_PARAMS + 4];
    uint32_t n = 0, np = cw_cm_flatten(h->ty, h->ty_len, P, p, sizeof p), nr = 0;
    if (R) nr = cw_cm_flatten(h->ty, h->ty_len, R, r, sizeof r);
    if (np > MAX_FLAT_PARAMS) s[n++] = 'i';
    else { memcpy(s, p, np); n = np; }
    if (lower && nr > 1) s[n++] = 'i';
    s[n++] = '>';
    if (nr == 1) s[n++] = (char)r[0];
    else if (nr > 1 && !lower) s[n++] = 'i';
    return dupn(h, s, n);
}

/* ---- WIT: the host's own interfaces ---- */
typedef struct { Str name; Inst *inst; } HostIface; /* "wasi:io/poll", without version */
typedef struct { Host *h; const char *p; Str tok; Str pkg; Inst *scope; } Wit;

static void wit_next(Wit *w) {
    while (*w->p == ' ' || *w->p == '\n') w->p++;
    const char *s = w->p;
    if (*s == '-' && s[1] == '>') w->p += 2;
    else if ((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9')) {
        while ((*w->p >= 'a' && *w->p <= 'z') || (*w->p >= '0' && *w->p <= '9') || (*w->p == '-' && w->p[1] != '>')) w->p++;
    } else if (*s) w->p++;
    w->tok = (Str){s, (uint32_t)(w->p - s)};
}
static int wit_is(const Wit *w, const char *t) { return eq(w->tok, cstr(t)); }
static int wit_accept(Wit *w, const char *t) { if (!wit_is(w, t)) return 0; wit_next(w); return 1; }
static void wit_expect(Wit *w, const char *t) {
    if (!wit_accept(w, t)) fail(w->h, "internal error: host WIT: expected '%s' before '%.40s'", t, w->tok.p);
}
static Str wit_ident(Wit *w) { Str s = w->tok; wit_next(w); return s; }

static CType *wit_lookup(Wit *w, Str name) {
    Item *i = inst_find(w->scope, name);
    if (!i || i->space != X_TYPE) fail(w->h, "internal error: host WIT: unknown type '%.*s'", S(name));
    return i->p;
}

static uint32_t wit_type(Wit *w) {
    static const struct { const char *n; uint32_t k; } P[] = {
        {"bool", K_BOOL}, {"s8", K_S8}, {"u8", K_U8}, {"s16", K_S16}, {"u16", K_U16}, {"s32", K_S32}, {"u32", K_U32},
        {"s64", K_S64}, {"u64", K_U64}, {"f32", K_F32}, {"f64", K_F64}, {"char", K_CHAR}, {"string", K_STRING}};
    Host *h = w->h;
    Str id = wit_ident(w);
    for (size_t i = 0; i < sizeof P / sizeof *P; i++) if (eq(id, cstr(P[i].n))) return prim(h, P[i].k);
    uint64_t k[16] = {0};
    if (eq(id, cstr("list")) || eq(id, cstr("option"))) {
        int list = id.p[0] == 'l';
        wit_expect(w, "<");
        k[1] = wit_type(w);
        wit_expect(w, ">");
        return list ? type_add(h, K_LIST, k[1], 0, NULL, NULL) : type_add(h, K_OPTION, 0, 2, k, NULL);
    }
    if (eq(id, cstr("tuple"))) {
        uint32_t n = 0;
        wit_expect(w, "<");
        do { if (n == 16) fail(h, "internal error: host WIT tuple"); k[n++] = wit_type(w); } while (wit_accept(w, ","));
        wit_expect(w, ">");
        return type_add(h, K_TUPLE, 0, n, k, NULL);
    }
    if (eq(id, cstr("result"))) {
        if (wit_accept(w, "<")) {
            if (!wit_accept(w, "_")) k[0] = wit_type(w);
            if (wit_accept(w, ",")) k[1] = wit_type(w);
            wit_expect(w, ">");
        }
        return type_add(h, K_RESULT, 0, 2, k, NULL);
    }
    int borrow = eq(id, cstr("borrow"));
    if (borrow) { wit_expect(w, "<"); id = wit_ident(w); wit_expect(w, ">"); }
    CType *t = wit_lookup(w, id);
    if (t->k == T_RESOURCE) return type_add(h, borrow ? K_BORROW : K_OWN, t->id, 0, NULL, NULL);
    return t->id;
}

static void wit_func(Wit *w, Str iface, Str name, CType *self) {
    Host *h = w->h;
    uint64_t kids[16], labels[16];
    uint32_t n = 0, result = 0;
    if (self) {
        kids[0] = type_add(h, K_BORROW, self->id, 0, NULL, NULL);
        labels[0] = label_id(h, cstr("self"));
        n = 1;
    }
    wit_expect(w, "func");
    wit_expect(w, "(");
    while (!wit_accept(w, ")")) {
        if (n == 16) fail(h, "internal error: host WIT parameters");
        labels[n] = label_id(h, wit_ident(w));
        wit_expect(w, ":");
        kids[n++] = wit_type(w);
        wit_accept(w, ",");
    }
    if (wit_accept(w, "->")) result = wit_type(w);
    wit_expect(w, ";");
    Func *f = NEW(h, Func);
    f->type = func_type(h, n, kids, labels, result);
    f->host = wasi_p2_find(iface.p, iface.n, name.p, name.n);
    if (!f->host) fail(h, "internal error: no host function '%.*s' in %.*s", S(name), S(iface));
    inst_add(h, w->scope, name, (Item){X_FUNC, f});
}

static void wit_body(Wit *w, Str iface) {
    Host *h = w->h;
    enum { CAP = 64 };
    uint64_t kids[CAP], labels[CAP];
    while (!wit_accept(w, "}")) {
        Str id = wit_ident(w);
        uint32_t kind = eq(id, cstr("record")) ? K_RECORD : eq(id, cstr("variant")) ? K_VARIANT :
                        eq(id, cstr("enum")) ? K_ENUM : eq(id, cstr("flags")) ? K_FLAGS : 0;
        if (wit_is(w, ":")) { wit_next(w); wit_func(w, iface, id, NULL); continue; }
        if (eq(id, cstr("use"))) {
            const char *s = w->tok.p;
            while (!wit_is(w, ".")) wit_next(w);
            Str path = {s, (uint32_t)(w->tok.p - s)};
            char full[128];
            int local = memchr(path.p, ':', path.n) == NULL;
            snprintf(full, sizeof full, "%.*s%s%.*s", local ? (int)w->pkg.n : 0, w->pkg.p, local ? "/" : "", S(path));
            Inst *from = NULL;
            for (uint32_t i = 0; i < h->host_ifaces.n; i++) {
                HostIface *f = h->host_ifaces.v[i];
                if (eq(f->name, cstr(full))) from = f->inst;
            }
            if (!from) fail(h, "internal error: host WIT: unknown interface '%s'", full);
            wit_next(w);
            wit_expect(w, "{");
            while (!wit_accept(w, "}")) {
                Str t = wit_ident(w);
                Item *it = inst_find(from, t);
                if (!it) fail(h, "internal error: host WIT: '%.*s' not in %s", S(t), full);
                inst_add(h, w->scope, t, *it);
                wit_accept(w, ",");
            }
            wit_expect(w, ";");
        } else if (eq(id, cstr("type"))) {
            Str name = wit_ident(w);
            wit_expect(w, "=");
            inst_add(h, w->scope, name, (Item){X_TYPE, new_type(h, T_VALUE, wit_type(w))});
            wit_expect(w, ";");
        } else if (eq(id, cstr("resource"))) {
            Str name = wit_ident(w);
            CType *r = new_type(h, T_RESOURCE, ++h->nhost_res);
            inst_add(h, w->scope, name, (Item){X_TYPE, r});
            if (wit_accept(w, ";")) continue;
            wit_expect(w, "{");
            while (!wit_accept(w, "}")) {
                Str m = wit_ident(w);
                char full[128];
                int k = snprintf(full, sizeof full, "[method]%.*s.%.*s", S(name), S(m));
                wit_expect(w, ":");
                wit_func(w, iface, (Str){dupn(h, full, (size_t)k), (uint32_t)k}, r);
            }
        } else if (kind) {
            Str name = wit_ident(w);
            uint32_t n = 0;
            wit_expect(w, "{");
            while (!wit_accept(w, "}")) {
                if (n == CAP) fail(h, "internal error: host WIT: too many members");
                labels[n] = label_id(h, wit_ident(w));
                kids[n] = 0;
                if (kind == K_RECORD) { wit_expect(w, ":"); kids[n] = wit_type(w); }
                else if (kind == K_VARIANT && wit_accept(w, "(")) { kids[n] = wit_type(w); wit_expect(w, ")"); }
                n++;
                wit_accept(w, ",");
            }
            inst_add(h, w->scope, name, (Item){X_TYPE, new_type(h, T_VALUE, type_add(h, kind, 0, n, kids, labels))});
        } else fail(h, "internal error: host WIT near '%.*s'", S(id));
    }
}

static void load_host_wit(Host *h) {
    Wit w = {.h = h, .p = WASI_P2_WIT};
    wit_next(&w);
    while (w.tok.n) {
        if (wit_accept(&w, "package")) {
            const char *s = w.tok.p;
            while (!wit_is(&w, ";")) wit_next(&w);
            w.pkg = (Str){s, (uint32_t)(w.tok.p - s)};
            wit_next(&w);
            continue;
        }
        wit_expect(&w, "interface");
        Str id = wit_ident(&w);
        char full[128];
        int n = snprintf(full, sizeof full, "%.*s/%.*s", S(w.pkg), S(id));
        HostIface *f = NEW(h, HostIface);
        f->name = (Str){dupn(h, full, (size_t)n), (uint32_t)n};
        f->inst = w.scope = NEW(h, Inst);
        wit_expect(&w, "{");
        wit_body(&w, f->name);
        push(h, &h->host_ifaces, f);
    }
}

/* Host interface for an import such as "wasi:io/poll@0.2.3": any 0.2.x release is compatible. */
static Inst *find_host_iface(Host *h, Str name) {
    const char *at = memchr(name.p, '@', name.n);
    if (!at) return NULL;
    uint32_t base = (uint32_t)(at - name.p), v = base + 1;
    if (name.n < v + 5 || memcmp(name.p + v, "0.2.", 4) != 0) return NULL;
    for (uint32_t i = v + 4; i < name.n; i++) if (name.p[i] < '0' || name.p[i] > '9') return NULL; /* no pre-releases */
    for (uint32_t i = 0; i < h->host_ifaces.n; i++) {
        HostIface *f = h->host_ifaces.v[i];
        if (eq(f->name, (Str){name.p, base})) return f->inst;
    }
    return NULL;
}

/* ---- core module reader (the module has passed the verified validator) ---- */
typedef struct { Host *h; const uint8_t *p, *end; } Cur;

static _Noreturn void bad_core(Host *h) { fail(h, "malformed core module"); }
static uint8_t c_u8(Cur *c) { if (c->p >= c->end) bad_core(c->h); return *c->p++; }
static uint64_t c_leb(Cur *c) {
    uint64_t v = 0;
    for (unsigned s = 0; s < 70; s += 7) {
        uint8_t b = c_u8(c);
        if (s < 64) v |= (uint64_t)(b & 0x7fu) << s;
        if (!(b & 0x80u)) return v;
    }
    bad_core(c->h);
}
static uint32_t c_u32(Cur *c) { uint64_t v = c_leb(c); if (v > UINT32_MAX) bad_core(c->h); return (uint32_t)v; }
static uint32_t c_count(Cur *c) { uint32_t n = c_u32(c); if (n > (size_t)(c->end - c->p)) bad_core(c->h); return n; }
static const uint8_t *c_bytes(Cur *c, uint64_t n) {
    if (n > (size_t)(c->end - c->p)) bad_core(c->h);
    const uint8_t *p = c->p;
    c->p += n;
    return p;
}
static Str c_name(Cur *c) { uint32_t n = c_u32(c); return (Str){(const char *)c_bytes(c, n), n}; }

static char type_char(Host *h, uint8_t t) {
    switch (t) {
    case 0x7f: return 'i';
    case 0x7e: return 'I';
    case 0x7d: return 'f';
    case 0x7c: return 'F';
    case 0x7b: return 'v';
    case 0x70: return 'r';
    case 0x6f: return 'e';
    case 0x69: return 'x';
    default: fail(h, "unsupported core value type 0x%02x", t);
    }
}
static uint8_t type_byte(char c) {
    switch (c) {
    case 'i': return 0x7f;
    case 'I': return 0x7e;
    case 'f': return 0x7d;
    case 'F': return 0x7c;
    case 'v': return 0x7b;
    case 'r': return 0x70;
    case 'x': return 0x69;
    default: return 0x6f;
    }
}

static CoreLimits c_limits(Cur *c, uint8_t t) {
    CoreLimits l = {.t = t, .flags = c_u8(c)};
    if (l.flags > 1) fail(c->h, "64-bit and shared memories are not supported in components");
    l.min = c_u32(c);
    l.max = l.flags & 1 ? c_u32(c) : UINT32_MAX;
    return l;
}

/* Skips a constant expression including `end`; returns the byte after it. */
static const uint8_t *c_expr(Cur *c) {
    for (;;) {
        uint8_t op = c_u8(c);
        switch (op) {
        case 0x0b: return c->p;
        case 0x41: case 0x42: c_leb(c); break;
        case 0x43: c_bytes(c, 4); break;
        case 0x44: c_bytes(c, 8); break;
        case 0x23: case 0xd2: c_u32(c); break;
        case 0xd0: c_u8(c); break;
        case 0xfd: if (c_u32(c) != 12) bad_core(c->h); c_bytes(c, 16); break;
        case 0x6a: case 0x6b: case 0x6c: case 0x7c: case 0x7d: case 0x7e: break;
        default: fail(c->h, "unsupported constant instruction 0x%02x", op);
        }
    }
}

static void read_elem(Cur *c, CoreElem *e) {
    uint32_t fl = c_u32(c);
    if (fl > 7) bad_core(c->h);
    e->flags = (uint8_t)fl;
    e->reftype = 0x70;
    if (!(fl & 1)) {
        if (fl & 2) e->table = c_u32(c);
        e->off = c->p;
        e->off_end = c_expr(c);
    }
    if (fl & 3) {
        uint8_t k = c_u8(c);
        if (fl & 4) e->reftype = k;
    }
    e->n = c_count(c);
    e->items = c->p;
    for (uint32_t i = 0; i < e->n; i++) { if (fl & 4) c_expr(c); else c_u32(c); }
    e->end = c->p;
}

/* tagtype: attribute 0x00 and a type index. The validator already checked both. */
static const char *core_tag_type(Cur *c, const CoreMod *m) {
    if (c_u8(c) != 0) bad_core(c->h);
    uint32_t t = c_u32(c);
    if (t >= m->ntypes) bad_core(c->h);
    return m->types[t];
}

static CoreMod *read_core(Host *h, uint64_t off, uint64_t len) {
    if (off > h->len || len > h->len - off) fail(h, "internal error: module out of range");
    for (uint32_t i = 0; i < h->modules.n; i++) { /* a component may be instantiated many times */
        CoreMod *m = h->modules.v[i];
        if (m->off == off) return m;
    }
    const uint8_t *b = h->bytes + off;
    uint32_t v = clever_wasm_validate(b, len);
    if (v) fail(h, "invalid core module at offset %" PRIu64 " (status %u)", off, v);
    CoreMod *m = NEW(h, CoreMod);
    m->start = -1;
    m->off = off;
    push(h, &h->modules, m);
    Cur c = {h, b + 8, b + len};
    while (c.p < c.end) {
        uint8_t id = c_u8(&c);
        uint32_t size = c_u32(&c);
        const uint8_t *body = c_bytes(&c, size);
        Cur s = {h, body, body + size};
        uint32_t n = id == 0 ? 0 : id == 8 || id == 12 ? c_u32(&s) : c_count(&s);
        switch (id) {
        case 0: break;
        case 1:
            m->types = NEWN(h, const char *, n);
            m->ntypes = n;
            for (uint32_t i = 0; i < n; i++) {
                if (c_u8(&s) != 0x60) fail(h, "unsupported core type");
                uint32_t np = c_count(&s);
                const uint8_t *ps = c_bytes(&s, np);
                uint32_t nr = c_count(&s);
                const uint8_t *rs = c_bytes(&s, nr);
                char *sig = NEWN(h, char, (size_t)np + nr + 2);
                for (uint32_t k = 0; k < np; k++) sig[k] = type_char(h, ps[k]);
                sig[np] = '>';
                for (uint32_t k = 0; k < nr; k++) sig[np + 1 + k] = type_char(h, rs[k]);
                m->types[i] = sig;
            }
            break;
        case 2:
            m->imports = NEWN(h, CoreImport, n);
            m->nimports = n;
            for (uint32_t i = 0; i < n; i++) {
                CoreImport *x = &m->imports[i];
                x->mod = c_name(&s);
                x->name = c_name(&s);
                x->kind = c_u8(&s);
                if (x->kind == 0) {
                    uint32_t t = c_u32(&s);
                    if (t >= m->ntypes) bad_core(h);
                    x->sig = m->types[t];
                    m->nif++;
                } else if (x->kind == 1 || x->kind == 2) {
                    CoreLimits l = c_limits(&s, x->kind == 1 ? c_u8(&s) : 0);
                    x->t = l.t; x->flags = l.flags; x->min = l.min; x->max = l.max;
                    if (x->kind == 1) m->nit++; else m->nim++;
                } else if (x->kind == 3) { x->t = c_u8(&s); x->flags = c_u8(&s); m->nig++; }
                else if (x->kind == 4) { x->sig = core_tag_type(&s, m); m->nitag++; }
                else fail(h, "unsupported core import kind %u", x->kind);
            }
            break;
        case 3:
            m->funcs = NEWN(h, uint32_t, n);
            m->nfuncs = n;
            for (uint32_t i = 0; i < n; i++) if ((m->funcs[i] = c_u32(&s)) >= m->ntypes) bad_core(h);
            break;
        case 4:
            m->tables = NEWN(h, CoreLimits, n);
            m->ntables = n;
            for (uint32_t i = 0; i < n; i++) m->tables[i] = c_limits(&s, c_u8(&s));
            break;
        case 5:
            m->mems = NEWN(h, CoreLimits, n);
            m->nmems = n;
            for (uint32_t i = 0; i < n; i++) m->mems[i] = c_limits(&s, 0);
            break;
        case 6:
            m->globals = NEWN(h, CoreGlobal, n);
            m->nglobals = n;
            for (uint32_t i = 0; i < n; i++) {
                CoreGlobal *g = &m->globals[i];
                g->t = c_u8(&s);
                g->mut = c_u8(&s);
                g->init = s.p;
                g->init_end = c_expr(&s);
            }
            break;
        case 7:
            m->exports = NEWN(h, CoreExport, n);
            m->nexports = n;
            for (uint32_t i = 0; i < n; i++) {
                m->exports[i].name = c_name(&s);
                m->exports[i].kind = c_u8(&s);
                m->exports[i].idx = c_u32(&s);
            }
            break;
        case 8: m->start = n; break;
        case 9:
            m->elems = NEWN(h, CoreElem, n);
            m->nelems = n;
            for (uint32_t i = 0; i < n; i++) read_elem(&s, &m->elems[i]);
            break;
        case 10:
            m->bodies = NEWN(h, const uint8_t *, n);
            m->body_len = NEWN(h, uint32_t, n);
            if (n != m->nfuncs) bad_core(h);
            for (uint32_t i = 0; i < n; i++) {
                m->body_len[i] = c_u32(&s);
                m->bodies[i] = c_bytes(&s, m->body_len[i]);
            }
            break;
        case 11:
            m->datas = NEWN(h, CoreData, n);
            m->ndatas = n;
            for (uint32_t i = 0; i < n; i++) {
                CoreData *d = &m->datas[i];
                uint32_t fl = c_u32(&s);
                if (fl > 2) bad_core(h);
                d->flags = (uint8_t)fl;
                if (fl == 2) d->mem = c_u32(&s);
                if (fl != 1) { d->off = s.p; d->off_end = c_expr(&s); }
                d->n = c_u32(&s);
                d->bytes = c_bytes(&s, d->n);
            }
            break;
        case 12: break;
        case 13: /* exception tags: attribute 0 (exception) and a function type without results */
            m->tags = NEWN(h, const char *, n);
            m->ntags = n;
            for (uint32_t i = 0; i < n; i++) m->tags[i] = core_tag_type(&s, m);
            break;
        default: fail(h, "unsupported core section %u", id);
        }
    }
    return m;
}

/* ---- elaboration ---- */
static CInst *uf_root(CInst *i) {
    while (i->uf != i) { i->uf = i->uf->uf; i = i->uf; }
    return i;
}
static void uf_join(CInst *a, CInst *b) {
    a = uf_root(a);
    b = uf_root(b);
    if (a == b) return;
    if (a->id > b->id) { CInst *t = a; a = b; b = t; }
    b->uf = a;
    a->nmem += b->nmem;
}

static Item *core_export(CInst *i, Str name) {
    for (uint32_t k = 0; k < i->nexp; k++) if (eq(i->names[k], name)) return &i->exps[k];
    return NULL;
}

static CInst *new_cinst(Host *h) {
    if (h->core_insts.n >= MAX_CORE_INSTANCES) fail(h, "too many core instances");
    CInst *i = NEW(h, CInst);
    i->id = h->core_insts.n;
    i->uf = i;
    i->init = UINT32_MAX;
    push(h, &h->core_insts, i);
    return i;
}

static int limits_ok(const CoreLimits *have, const CoreImport *want) {
    if (have->min < want->min) return 0;
    return !(want->flags & 1) || ((have->flags & 1) && have->max <= want->max);
}

static CInst *instantiate_core(Host *h, CoreMod *m, uint32_t nargs, const Str *names, CInst *const *args) {
    static const char *const kinds[] = {"function", "table", "memory", "global", "tag"};
    static const int spaces[] = {X_CFUNC, X_CTABLE, X_CMEM, X_CGLOBAL, X_CTAG};
    CInst *ci = new_cinst(h);
    ci->m = m;
    ci->fn = NEWN(h, CFunc *, (size_t)m->nif + m->nfuncs);
    ci->tb = NEWN(h, CTable *, (size_t)m->nit + m->ntables);
    ci->me = NEWN(h, CMem *, (size_t)m->nim + m->nmems);
    ci->gl = NEWN(h, CGlobal *, (size_t)m->nig + m->nglobals);
    ci->tg = NEWN(h, CTag *, (size_t)m->nitag + m->ntags);
    ci->nmem = m->nmems;
    uint32_t nf = 0, nt = 0, nm = 0, ng = 0, nx = 0;
    for (uint32_t i = 0; i < m->nimports; i++) {
        const CoreImport *x = &m->imports[i];
        CInst *from = NULL;
        for (uint32_t k = 0; k < nargs; k++) if (eq(names[k], x->mod)) from = args[k];
        if (!from) fail(h, "missing core instantiation argument '%.*s'", S(x->mod));
        Item *it = core_export(from, x->name);
        if (!it || it->space != spaces[x->kind]) fail(h, "core instance '%.*s' has no %s '%.*s'", S(x->mod), kinds[x->kind], S(x->name));
        int ok = 1;
        if (x->kind == 0) {
            CFunc *f = it->p;
            ok = strcmp(f->sig, x->sig) == 0;
            if (!ok) fail(h, "core import '%.*s' '%.*s' has type %s, expected %s", S(x->mod), S(x->name), f->sig, x->sig);
            ci->fn[nf++] = f;
        } else if (x->kind == 1) {
            CTable *t = it->p;
            ok = t->lim.t == x->t && limits_ok(&t->lim, x);
            ci->tb[nt++] = t;
            uf_join(ci, t->inst);
        } else if (x->kind == 2) {
            CMem *t = it->p;
            ok = limits_ok(&t->lim, x);
            ci->me[nm++] = t;
            uf_join(ci, t->inst);
        } else if (x->kind == 3) {
            CGlobal *g = it->p;
            ok = g->def->t == x->t && g->def->mut == x->flags;
            ci->gl[ng++] = g;
            uf_join(ci, g->inst);
        } else { /* a tag's identity is its defining instance: both must share one merged module */
            CTag *t = it->p;
            ok = strcmp(t->sig, x->sig) == 0;
            ci->tg[nx++] = t;
            uf_join(ci, t->inst);
        }
        if (!ok) fail(h, "core import '%.*s' '%.*s': incompatible %s type", S(x->mod), S(x->name), kinds[x->kind]);
    }
    for (uint32_t i = 0; i < m->nfuncs; i++) {
        CFunc *f = NEW(h, CFunc);
        *f = (CFunc){.kind = F_DEFINED, .sig = m->types[m->funcs[i]], .inst = ci, .local = i};
        ci->fn[nf++] = f;
    }
    for (uint32_t i = 0; i < m->ntables; i++) {
        CTable *t = NEW(h, CTable);
        *t = (CTable){.inst = ci, .local = i, .lim = m->tables[i]};
        ci->tb[nt++] = t;
    }
    for (uint32_t i = 0; i < m->nmems; i++) {
        CMem *t = NEW(h, CMem);
        *t = (CMem){.inst = ci, .local = i, .lim = m->mems[i]};
        ci->me[nm++] = t;
    }
    for (uint32_t i = 0; i < m->nglobals; i++) {
        CGlobal *g = NEW(h, CGlobal);
        *g = (CGlobal){.inst = ci, .local = i, .def = &m->globals[i]};
        ci->gl[ng++] = g;
    }
    for (uint32_t i = 0; i < m->ntags; i++) {
        CTag *t = NEW(h, CTag);
        *t = (CTag){.inst = ci, .local = i, .sig = m->tags[i]};
        ci->tg[nx++] = t;
    }
    ci->nexp = m->nexports;
    ci->names = NEWN(h, Str, m->nexports);
    ci->exps = NEWN(h, Item, m->nexports);
    for (uint32_t i = 0; i < m->nexports; i++) {
        const CoreExport *e = &m->exports[i];
        uint32_t limit[] = {nf, nt, nm, ng, nx};
        if (e->kind > 4 || e->idx >= limit[e->kind]) fail(h, "unsupported core export '%.*s'", S(e->name));
        ci->names[i] = e->name;
        ci->exps[i].space = spaces[e->kind];
        ci->exps[i].p = e->kind == 0 ? (void *)ci->fn[e->idx] : e->kind == 1 ? (void *)ci->tb[e->idx] :
                        e->kind == 2 ? (void *)ci->me[e->idx] : e->kind == 3 ? (void *)ci->gl[e->idx] : (void *)ci->tg[e->idx];
    }
    Action *a = NEW(h, Action);
    a->inst = ci;
    push(h, &h->actions, a);
    return ci;
}

static void *env_get(Host *h, const Env *e, int space, uint64_t idx) {
    if (space < 0 || space >= X_COUNT || idx >= e->sp[space].n) fail(h, "internal error: index out of range");
    void *p = e->sp[space].v[idx];
    if (!p) fail(h, "core module types and component values are not supported here");
    return p;
}
#define GET(T, space, idx) ((T *)env_get(h, env, space, idx))
static void env_put(Host *h, Env *e, Item it) { push(h, &e->sp[it.space], it.p); }

static uint32_t val_type(Host *h, Env *env, uint64_t v) {
    if (v == V_NONE) return 0;
    if (v & V_PRIM) return prim(h, (uint32_t)v);
    CType *t = GET(CType, X_TYPE, v);
    if (t->k != T_VALUE) fail(h, "expected a value type");
    return t->id;
}

static uint32_t resource_id(Host *h, Env *env, uint64_t idx) {
    CType *t = GET(CType, X_TYPE, idx);
    if (t->k != T_RESOURCE) fail(h, "expected a resource type");
    return t->id;
}

static CType *value_type(Host *h, Env *env, uint64_t pc) {
    uint32_t kind = (uint32_t)ir(h, pc + 1), n = (uint32_t)ir(h, pc + 2);
    uint64_t a = ir(h, pc + 3), k2[2] = {0, 0}, at = pc + 4;
    uint32_t id;
    if (kind <= K_STRING) id = prim(h, kind);
    else if (kind == K_LIST) id = type_add(h, kind, val_type(h, env, a), 0, NULL, NULL);
    else if (kind == K_OPTION) { k2[1] = val_type(h, env, a); id = type_add(h, kind, 0, 2, k2, NULL); }
    else if (kind == K_RESULT) {
        k2[0] = val_type(h, env, a);
        k2[1] = val_type(h, env, ir(h, at));
        id = type_add(h, kind, 0, 2, k2, NULL);
    } else if (kind == K_OWN || kind == K_BORROW) id = type_add(h, kind, resource_id(h, env, a), 0, NULL, NULL);
    else {
        uint64_t *kids = NEWN(h, uint64_t, n), *labels = NEWN(h, uint64_t, n);
        for (uint32_t i = 0; i < n; i++) {
            if (kind != K_TUPLE) labels[i] = label_id(h, ir_str(h, ir(h, at++)));
            if (kind != K_ENUM && kind != K_FLAGS) kids[i] = val_type(h, env, ir(h, at++));
        }
        id = type_add(h, kind, 0, n, kids, labels);
    }
    return new_type(h, T_VALUE, id);
}

static CType *function_type(Host *h, Env *env, uint64_t pc) {
    uint32_t n = (uint32_t)ir(h, pc + 1);
    uint64_t *kids = NEWN(h, uint64_t, n), *labels = NEWN(h, uint64_t, n);
    for (uint32_t i = 0; i < n; i++) {
        labels[i] = label_id(h, ir_str(h, ir(h, pc + 3 + 2u * i)));
        kids[i] = val_type(h, env, ir(h, pc + 4 + 2u * i));
    }
    return new_type(h, T_FUNC, func_type(h, n, kids, labels, val_type(h, env, ir(h, pc + 2))));
}

static Env *new_env(Host *h, Env *up, CompInst *ci) {
    Env *e = NEW(h, Env);
    e->up = up;
    e->inst = ci;
    return e;
}

static void alias_outer(Host *h, Env *env, uint64_t pc) {
    Env *e = env;
    for (uint64_t k = ir(h, pc + 2); k; k--) {
        if (!e->up) fail(h, "internal error: outer alias");
        e = e->up;
    }
    int space = (int)ir(h, pc + 1);
    uint64_t idx = ir(h, pc + 3);
    if (space < 0 || space >= X_COUNT || idx >= e->sp[space].n) fail(h, "internal error: index out of range");
    push(h, &env->sp[space], e->sp[space].v[idx]);
}

static void alias_export(Host *h, Env *env, uint64_t pc) {
    Inst *i = GET(Inst, X_INSTANCE, ir(h, pc + 2));
    Str name = ir_str(h, ir(h, pc + 3));
    Item *it = inst_find(i, name);
    if (!it || it->space != (int)ir(h, pc + 1)) fail(h, "instance has no matching export '%.*s'", S(name));
    env_put(h, env, *it);
}

/* Records shared by component bodies and component / instance types. Returns 0 if not handled. */
static int elab_type(Host *h, Env *env, uint32_t op, uint64_t pc, uint64_t *next) {
    if (++h->budget > MAX_RECORDS) fail(h, "component too complex");
    if (h->ty[0] > MAX_TYPE_WORDS) fail(h, "component types too large");
    switch (op) {
    case OP_TYPE_VALUE: push(h, &env->sp[X_TYPE], value_type(h, env, pc)); return 1;
    case OP_TYPE_FUNC: push(h, &env->sp[X_TYPE], function_type(h, env, pc)); return 1;
    case OP_TYPE_COMPONENT:
    case OP_TYPE_INSTANCE: {
        CType *t = new_type(h, op == OP_TYPE_COMPONENT ? T_COMPONENT : T_INSTANCE, 0);
        t->pc = pc;
        t->env = env;
        push(h, &env->sp[X_TYPE], t);
        *next = ir(h, pc + 1) + 1;
        return 1;
    }
    case OP_CORE_TYPE: push(h, &env->sp[X_CTYPE], NULL); return 1; /* checked again at instantiation */
    case OP_ALIAS_OUTER: alias_outer(h, env, pc); return 1;
    case OP_ALIAS_EXPORT: alias_export(h, env, pc); return 1;
    default: return 0;
    }
}

/* Checks `have` against an extern descriptor whose indices live in `env`; returns the item as the
 * importer sees it (instances are restricted to the exports their type names). */
static Item match(Host *h, Env *env, Str name, uint64_t desc, uint64_t arg, Item have) {
    static const int space[] = {X_COUNT, X_CMODULE, X_FUNC, X_VALUE, X_VALUE, X_TYPE, X_TYPE, X_COMPONENT, X_INSTANCE};
    if (desc == D_VALUE || desc == D_VALUE_EQ) fail(h, "component values are not supported");
    if (desc > D_INSTANCE || have.space != space[desc]) fail(h, "'%.*s' is not of the expected kind", S(name));
    if (desc == D_FUNC) {
        CType *t = GET(CType, X_TYPE, arg);
        if (t->k != T_FUNC || t->id != ((Func *)have.p)->type) fail(h, "function '%.*s' has an incompatible type", S(name));
    } else if (desc == D_TYPE_SUB) {
        if (((CType *)have.p)->k != T_RESOURCE) fail(h, "type '%.*s' is not a resource", S(name));
    } else if (desc == D_TYPE_EQ) {
        CType *want = GET(CType, X_TYPE, arg), *t = have.p;
        if (want->k != t->k || want->id != t->id) fail(h, "type '%.*s' is incompatible", S(name));
    } else if (desc == D_INSTANCE) {
        CType *t = GET(CType, X_TYPE, arg);
        if (t->k != T_INSTANCE) fail(h, "expected an instance type");
        if (++h->nesting > MAX_NESTING) fail(h, "component nesting too deep");
        Env *scope = new_env(h, t->env, NULL);
        Inst *view = NEW(h, Inst);
        uint64_t end = ir(h, t->pc + 1), next;
        for (uint64_t pc = t->pc + (ir(h, t->pc) >> 32); pc < end; pc = next) {
            uint64_t w = ir(h, pc);
            next = pc + (w >> 32);
            if (next <= pc) fail(h, "internal error: record");
            if (elab_type(h, scope, (uint32_t)w, pc, &next)) continue;
            if ((uint32_t)w != OP_EXPORT) fail(h, "internal error: declarator");
            Str n = ir_str(h, ir(h, pc + 1));
            Item *it = inst_find(have.p, n);
            if (!it) fail(h, "'%.*s' does not provide '%.*s'", S(name), S(n));
            Item got = match(h, scope, n, ir(h, pc + 2), ir(h, pc + 3), *it);
            env_put(h, scope, got);
            inst_add(h, view, n, got);
        }
        h->nesting--;
        return (Item){X_INSTANCE, view};
    }
    return have;
}

static Opts canon_opts(Host *h, Env *env, uint64_t enc, uint64_t mem, uint64_t realloc) {
    Opts o = {.enc = (uint32_t)enc};
    if (mem) { o.mem = GET(CMem, X_CMEM, mem - 1); o.mem->canon = 1; }
    if (realloc) {
        o.realloc = GET(CFunc, X_CFUNC, realloc - 1);
        if (strcmp(o.realloc->sig, "iiii>i") != 0) fail(h, "cabi_realloc must have type [i32 i32 i32 i32] -> [i32]");
    }
    return o;
}

/* Memory and realloc must be given when a value needs them. */
static void need_opts(Host *h, const Opts *o, int mem, int realloc) {
    if (mem && !o->mem) fail(h, "canonical option `memory` is required");
    if (realloc && !o->realloc) fail(h, "canonical option `realloc` is required");
}

static CFunc *canon_func(Host *h, Env *env, CFuncKind k, const char *sig) {
    CFunc *f = NEW(h, CFunc);
    f->kind = k;
    f->sig = sig;
    f->ci = env->inst;
    return f;
}

static Inst *elab(Host *h, Env *env, uint64_t pc, const Inst *args);

static Inst *instantiate(Host *h, const Comp *c, const Inst *args) {
    if (h->comp_insts.n >= MAX_COMPONENT_INSTANCES) fail(h, "too many component instances");
    if (++h->nesting > MAX_NESTING) fail(h, "component nesting too deep");
    CompInst *ci = NEW(h, CompInst);
    push(h, &h->comp_insts, ci);
    ci->id = h->comp_insts.n;
    ci->may_leave = 1;
    ci->ht_len = 8 + 2 * 32;
    ci->ht = calloc(ci->ht_len, sizeof *ci->ht);
    if (!ci->ht || cw_cm_handle_init(ci->ht, ci->ht_len, ci->id)) fail(h, "out of memory");
    Inst *i = elab(h, new_env(h, c->env, ci), c->pc, args);
    h->nesting--;
    return i;
}

/* Interprets the body of the component whose COMPONENT record is at `pc`. args == NULL: the root
 * component, whose imports come from the host. Returns its exports. */
static Inst *elab(Host *h, Env *env, uint64_t pc0, const Inst *args) {
    Inst *out = NEW(h, Inst);
    uint64_t end = ir(h, pc0 + 1), next;
    for (uint64_t pc = pc0 + (ir(h, pc0) >> 32); pc < end; pc = next) {
        uint64_t w = ir(h, pc);
        uint32_t op = (uint32_t)w;
        next = pc + (w >> 32);
        if (next <= pc) fail(h, "internal error: record");
        if (elab_type(h, env, op, pc, &next)) continue;
        switch (op) {
        case OP_CORE_MODULE:
            push(h, &env->sp[X_CMODULE], read_core(h, ir(h, pc + 1), ir(h, pc + 2)));
            break;
        case OP_CORE_INSTANTIATE: {
            uint32_t n = (uint32_t)ir(h, pc + 2);
            Str *names = NEWN(h, Str, n);
            CInst **as = NEWN(h, CInst *, n);
            for (uint32_t i = 0; i < n; i++) {
                names[i] = ir_str(h, ir(h, pc + 3 + 2u * i));
                as[i] = GET(CInst, X_CINSTANCE, ir(h, pc + 4 + 2u * i));
            }
            CoreMod *m = GET(CoreMod, X_CMODULE, ir(h, pc + 1));
            push(h, &env->sp[X_CINSTANCE], instantiate_core(h, m, n, names, as));
            break;
        }
        case OP_CORE_EXPORTS: {
            CInst *i = new_cinst(h);
            i->nexp = (uint32_t)ir(h, pc + 1);
            i->names = NEWN(h, Str, i->nexp);
            i->exps = NEWN(h, Item, i->nexp);
            for (uint32_t k = 0; k < i->nexp; k++) {
                uint64_t s = ir(h, pc + 3 + 2u * k);
                i->names[k] = ir_str(h, ir(h, pc + 2 + 2u * k));
                i->exps[k] = (Item){(int)(uint32_t)s, env_get(h, env, (int)(uint32_t)s, s >> 32)};
            }
            push(h, &env->sp[X_CINSTANCE], i);
            break;
        }
        case OP_COMPONENT: {
            Comp *c = NEW(h, Comp);
            c->pc = pc;
            c->env = env;
            push(h, &env->sp[X_COMPONENT], c);
            next = ir(h, pc + 1) + 1;
            break;
        }
        case OP_INSTANTIATE:
        case OP_EXPORTS: {
            uint64_t at = pc + (op == OP_INSTANTIATE ? 2 : 1);
            uint32_t n = (uint32_t)ir(h, at++);
            Inst *as = NEW(h, Inst);
            for (uint32_t i = 0; i < n; i++, at += 2) {
                uint64_t s = ir(h, at + 1);
                inst_add(h, as, ir_str(h, ir(h, at)), (Item){(int)(uint32_t)s, env_get(h, env, (int)(uint32_t)s, s >> 32)});
            }
            push(h, &env->sp[X_INSTANCE], op == OP_EXPORTS ? as : instantiate(h, GET(Comp, X_COMPONENT, ir(h, pc + 1)), as));
            break;
        }
        case OP_ALIAS_CORE: {
            CInst *i = GET(CInst, X_CINSTANCE, ir(h, pc + 2));
            Str name = ir_str(h, ir(h, pc + 3));
            Item *it = core_export(i, name);
            if (!it || it->space != (int)ir(h, pc + 1)) fail(h, "core instance has no matching export '%.*s'", S(name));
            env_put(h, env, *it);
            break;
        }
        case OP_TYPE_RESOURCE: {
            CompInst *ci = env->inst;
            CFunc *dtor = ir(h, pc + 1) ? GET(CFunc, X_CFUNC, ir(h, pc + 1) - 1) : NULL;
            if (dtor && strcmp(dtor->sig, "i>") != 0) fail(h, "a resource destructor must have type [i32] -> []");
            if (ci->res.n >= 65535) fail(h, "too many resource types");
            push(h, &ci->res, dtor);
            push(h, &env->sp[X_TYPE], new_type(h, T_RESOURCE, ci->id << 16 | ci->res.n));
            break;
        }
        case OP_LIFT: {
            Func *f = NEW(h, Func);
            CType *t = GET(CType, X_TYPE, ir(h, pc + 2));
            if (t->k != T_FUNC) fail(h, "canon lift: expected a function type");
            f->type = t->id;
            f->ci = env->inst;
            f->core = GET(CFunc, X_CFUNC, ir(h, pc + 1));
            f->o = canon_opts(h, env, ir(h, pc + 3), ir(h, pc + 4), ir(h, pc + 5));
            const char *sig = core_sig(h, f->type, 0);
            if (strcmp(sig, f->core->sig) != 0) fail(h, "canon lift: core function has type %s, expected %s", f->core->sig, sig);
            if (ir(h, pc + 6)) {
                f->post = GET(CFunc, X_CFUNC, ir(h, pc + 6) - 1);
                char want[8];
                snprintf(want, sizeof want, "%s>", strchr(sig, '>') + 1);
                if (strcmp(want, f->post->sig) != 0) fail(h, "post-return has type %s, expected %s", f->post->sig, want);
            }
            uint32_t P = func_params(h, f->type), R = func_result(h, f->type);
            int in_mem = (ty_flags(h, P) & NF_PTR) || ty_flat(h, P) > MAX_FLAT_PARAMS;
            need_opts(h, &f->o, in_mem || (ty_flags(h, R) & NF_PTR) || ty_flat(h, R) > 1, in_mem);
            push(h, &env->sp[X_FUNC], f);
            break;
        }
        case OP_LOWER: {
            Func *f = GET(Func, X_FUNC, ir(h, pc + 1));
            CFunc *c = canon_func(h, env, F_LOWER, core_sig(h, f->type, 1));
            c->f = f;
            c->o = canon_opts(h, env, ir(h, pc + 2), ir(h, pc + 3), ir(h, pc + 4));
            uint32_t P = func_params(h, f->type), R = func_result(h, f->type);
            int out_ptr = (ty_flags(h, R) & NF_PTR) != 0;
            need_opts(h, &c->o, out_ptr || ty_flat(h, R) > 1 || (ty_flags(h, P) & NF_PTR) || ty_flat(h, P) > MAX_FLAT_PARAMS, out_ptr);
            push(h, &env->sp[X_CFUNC], c);
            break;
        }
        case OP_RESOURCE_NEW:
        case OP_RESOURCE_DROP:
        case OP_RESOURCE_REP: {
            CFunc *c = canon_func(h, env, op == OP_RESOURCE_NEW ? F_RES_NEW : op == OP_RESOURCE_DROP ? F_RES_DROP : F_RES_REP,
                                  op == OP_RESOURCE_DROP ? "i>" : "i>i");
            c->rt = resource_id(h, env, ir(h, pc + 1));
            if (op != OP_RESOURCE_DROP && c->rt >> 16 != env->inst->id) fail(h, "resource.new / resource.rep need a resource type defined by the component itself");
            push(h, &env->sp[X_CFUNC], c);
            break;
        }
        case OP_START: {
            Func *f = GET(Func, X_FUNC, ir(h, pc + 1));
            if (ir(h, pc + 2) || ir(h, pc + 3) || ty_n(h, func_params(h, f->type)) || func_result(h, f->type))
                fail(h, "start functions with parameters or results are not supported");
            Action *a = NEW(h, Action);
            a->start = f;
            push(h, &h->actions, a);
            break;
        }
        case OP_IMPORT: {
            Str name = ir_str(h, ir(h, pc + 1));
            Item have;
            if (args) {
                Item *it = inst_find(args, name);
                if (!it) fail(h, "missing instantiation argument '%.*s'", S(name));
                have = *it;
            } else if (ir(h, pc + 2) == D_TYPE_EQ) have = (Item){X_TYPE, GET(CType, X_TYPE, ir(h, pc + 3))};
            else {
                Inst *i = find_host_iface(h, name);
                if (!i) fail(h, "unknown import '%.*s'", S(name));
                have = (Item){X_INSTANCE, i};
            }
            env_put(h, env, match(h, env, name, ir(h, pc + 2), ir(h, pc + 3), have));
            break;
        }
        case OP_EXPORT: {
            Str name = ir_str(h, ir(h, pc + 1));
            uint64_t s = ir(h, pc + 6);
            Item it = {(int)(uint32_t)s, env_get(h, env, (int)(uint32_t)s, s >> 32)};
            if (ir(h, pc + 2)) it = match(h, env, name, ir(h, pc + 2), ir(h, pc + 3), it);
            env_put(h, env, it);
            inst_add(h, out, name, it);
            break;
        }
        default: fail(h, "internal error: record %u", op);
        }
    }
    return out;
}

/* ---- merging core instances into one module ---- */
static void w8(CwBuf *b, uint8_t v) { cw_buf_put(b, &v, 1); }
static void wleb(CwBuf *b, uint64_t v) {
    uint8_t t[10];
    int n = 0;
    do { t[n] = (uint8_t)(v & 0x7f); v >>= 7; if (v) t[n] |= 0x80; n++; } while (v);
    cw_buf_put(b, t, (size_t)n);
}
static void wsleb(CwBuf *b, int64_t v) {
    for (;;) {
        uint8_t c = (uint8_t)(v & 0x7f);
        v >>= 7;
        int done = (v == 0 && !(c & 0x40)) || (v == -1 && (c & 0x40));
        w8(b, done ? c : (uint8_t)(c | 0x80));
        if (done) return;
    }
}
static void wsection(CwBuf *out, uint8_t id, uint32_t count, CwBuf *body) {
    if (count) {
        CwBuf n = {0};
        wleb(&n, count);
        w8(out, id);
        wleb(out, n.len + body->len);
        cw_buf_put(out, n.p, n.len);
        cw_buf_put(out, body->p, body->len);
        if (n.oom || body->oom) out->oom = 1;
        cw_buf_free(&n);
    }
    cw_buf_free(body);
}

typedef struct {
    Host *h;
    Group *g;
    Vec types;                /* const char* */
    CwBuf type_sec, declared; /* declared: functions named by ref.func in bodies */
    uint32_t ndeclared, nexprs;
} Merge;

static uint32_t merged_type(Merge *m, const char *sig) {
    for (uint32_t i = 0; i < m->types.n; i++) if (strcmp(m->types.v[i], sig) == 0) return i;
    const char *gt = strchr(sig, '>');
    w8(&m->type_sec, 0x60);
    wleb(&m->type_sec, (uint64_t)(gt - sig));
    for (const char *p = sig; p < gt; p++) w8(&m->type_sec, type_byte(*p));
    wleb(&m->type_sec, strlen(gt + 1));
    for (const char *p = gt + 1; *p; p++) w8(&m->type_sec, type_byte(*p));
    push(m->h, &m->types, (void *)(uintptr_t)sig);
    return m->types.n - 1;
}

static uint32_t map_func(Merge *m, const CInst *i, uint32_t x) {
    if (x >= i->m->nif + i->m->nfuncs) bad_core(m->h);
    const CFunc *f = i->fn[x];
    if (f->kind == F_DEFINED && f->inst->g == m->g) return f->gidx;
    if (f->mark != m->g) fail(m->h, "internal error: unlinked function");
    return f->mark_idx;
}
static uint32_t map_table(Merge *m, const CInst *i, uint32_t x) {
    if (x >= i->m->nit + i->m->ntables) bad_core(m->h);
    return i->tb[x]->gidx;
}
static uint32_t map_mem(Merge *m, const CInst *i, uint32_t x) {
    if (x >= i->m->nim + i->m->nmems) bad_core(m->h);
    return i->me[x]->gidx;
}
static uint32_t map_tag(Merge *m, const CInst *i, uint32_t x) {
    if (x >= i->m->nitag + i->m->ntags) bad_core(m->h);
    return i->tg[x]->gidx;
}
static const CGlobal *inst_global(Merge *m, const CInst *i, uint32_t x) {
    if (x >= i->m->nig + i->m->nglobals) bad_core(m->h);
    return i->gl[x];
}

/* Copies a constant expression without its `end`. In an initializer (`inl`) global.get is replaced
 * by the initializer of the (immutable) global, because merged globals are no longer imports.
 * `inl`: 0 in code, otherwise 1 + the number of globals followed. */
static void put_expr(Merge *m, const CInst *i, CwBuf *out, const uint8_t *p, const uint8_t *end, uint32_t inl) {
    if (++m->nexprs > (1u << 20) || inl > MAX_GLOBAL_CHAIN) fail(m->h, "constant expressions too complex");
    Cur c = {m->h, p, end};
    for (;;) {
        const uint8_t *at = c.p;
        uint8_t op = c_u8(&c);
        if (op == 0x0b) return;
        if (op == 0x23) {
            const CGlobal *g = inst_global(m, i, c_u32(&c));
            if (inl) put_expr(m, g->inst, out, g->def->init, g->def->init_end, inl + 1);
            else { w8(out, op); wleb(out, g->gidx); }
            continue;
        }
        if (op == 0xd2) { uint32_t x = map_func(m, i, c_u32(&c)); w8(out, op); wleb(out, x); continue; }
        if (op == 0x41 || op == 0x42) c_leb(&c);
        else if (op == 0x43) c_bytes(&c, 4);
        else if (op == 0x44) c_bytes(&c, 8);
        else if (op == 0xd0) c_u8(&c);
        else if (op == 0xfd) { c_leb(&c); c_bytes(&c, 16); }
        cw_buf_put(out, at, (size_t)(c.p - at));
    }
}

static void put_memarg(Merge *m, const CInst *i, Cur *c, CwBuf *out) {
    uint32_t fl = c_u32(c), mem = 0;
    if (fl & 0x40u) mem = c_u32(c);
    uint64_t off = c_leb(c);
    mem = map_mem(m, i, mem);
    wleb(out, (fl & 0x3fu) | (mem ? 0x40u : 0u));
    if (mem) wleb(out, mem);
    wleb(out, off);
}

/* Block type: empty, a value type, or a type index that moves to the merged type section. */
static void put_blocktype(Merge *m, const CInst *i, Cur *c, CwBuf *out) {
    if (c->p < c->end && (*c->p & 0xc0) == 0x40) { w8(out, *c->p++); return; }
    uint32_t t = c_u32(c);
    if (t >= i->m->ntypes) bad_core(m->h);
    wsleb(out, i->type_map[t]);
}

/* Re-encodes one function body with merged indices. */
static void put_body(Merge *m, const CInst *i, const uint8_t *p, uint32_t len, CwBuf *out) {
    Host *h = m->h;
    Cur c = {h, p, p + len};
    const uint8_t *at = c.p;
    for (uint32_t n = c_u32(&c); n; n--) { c_u32(&c); c_u8(&c); }
    cw_buf_put(out, at, (size_t)(c.p - at));
    while (c.p < c.end) {
        at = c.p;
        uint8_t op = *c.p++;
        if (op >= 0x45 && op <= 0xc4) { w8(out, op); continue; } /* numeric */
        if (op >= 0x28 && op <= 0x3e) { w8(out, op); put_memarg(m, i, &c, out); continue; }
        switch (op) {
        case 0x00: case 0x01: case 0x05: case 0x0b: case 0x0f: case 0x1a: case 0x1b: case 0xd1: break;
        case 0x0c: case 0x0d: case 0x20: case 0x21: case 0x22: case 0x41: case 0x42: c_leb(&c); break;
        case 0x43: c_bytes(&c, 4); break;
        case 0x44: c_bytes(&c, 8); break;
        case 0xd0: c_u8(&c); break;
        case 0x0e: for (uint32_t n = c_u32(&c); n; n--) c_leb(&c); c_leb(&c); break;
        case 0x1c: for (uint32_t n = c_u32(&c); n; n--) c_u8(&c); break;
        case 0x02: case 0x03: case 0x04: case 0x06: /* block loop if try */
            w8(out, op);
            put_blocktype(m, i, &c, out);
            continue;
        /* exception handling: tag indices move to the merged tag space */
        case 0x07: case 0x08: { uint32_t x = map_tag(m, i, c_u32(&c)); w8(out, op); wleb(out, x); continue; } /* catch throw */
        case 0x09: case 0x18: c_u32(&c); break;                     /* rethrow delegate (labels) */
        case 0x0a: case 0x19: break;                                 /* throw_ref catch_all */
        case 0x1f: {                                                 /* try_table */
            w8(out, op);
            put_blocktype(m, i, &c, out);
            uint32_t n = c_u32(&c);
            wleb(out, n);
            for (; n; n--) {
                uint8_t k = c_u8(&c);
                if (k > 3) bad_core(h);
                w8(out, k);
                if (k < 2) wleb(out, map_tag(m, i, c_u32(&c)));      /* catch, catch_ref */
                wleb(out, c_u32(&c));
            }
            continue;
        }
        case 0x10: case 0x12: case 0xd2: {
            uint32_t f = map_func(m, i, c_u32(&c));
            w8(out, op);
            wleb(out, f);
            if (op == 0xd2) { wleb(&m->declared, f); m->ndeclared++; }
            continue;
        }
        case 0x11: case 0x13: {
            uint32_t t = c_u32(&c), x = c_u32(&c);
            if (t >= i->m->ntypes) bad_core(h);
            w8(out, op);
            wleb(out, i->type_map[t]);
            wleb(out, map_table(m, i, x));
            continue;
        }
        case 0x23: case 0x24: { const CGlobal *g = inst_global(m, i, c_u32(&c)); w8(out, op); wleb(out, g->gidx); continue; }
        case 0x25: case 0x26: { uint32_t x = map_table(m, i, c_u32(&c)); w8(out, op); wleb(out, x); continue; }
        case 0x3f: case 0x40: { uint32_t x = map_mem(m, i, c_u32(&c)); w8(out, op); wleb(out, x); continue; }
        case 0xfc: {
            uint32_t s = c_u32(&c);
            w8(out, op);
            wleb(out, s);
            switch (s) {
            case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: break;
            case 19: case 20: case 21: case 22: break; /* wide arithmetic */
            case 8: { uint32_t d = c_u32(&c), x = c_u32(&c); wleb(out, i->data_base + d); wleb(out, map_mem(m, i, x)); break; }
            case 9: wleb(out, i->data_base + c_u32(&c)); break;
            case 10: { uint32_t a = c_u32(&c), b = c_u32(&c); wleb(out, map_mem(m, i, a)); wleb(out, map_mem(m, i, b)); break; }
            case 11: wleb(out, map_mem(m, i, c_u32(&c))); break;
            case 12: { uint32_t e = c_u32(&c), x = c_u32(&c); wleb(out, i->elem_base + e); wleb(out, map_table(m, i, x)); break; }
            case 13: wleb(out, i->elem_base + c_u32(&c)); break;
            case 14: { uint32_t a = c_u32(&c), b = c_u32(&c); wleb(out, map_table(m, i, a)); wleb(out, map_table(m, i, b)); break; }
            case 15: case 16: case 17: wleb(out, map_table(m, i, c_u32(&c))); break;
            default: fail(h, "unsupported core instruction 0xfc %u", s);
            }
            continue;
        }
        case 0xfd: {
            uint32_t s = c_u32(&c);
            w8(out, op);
            wleb(out, s);
            if (s <= 11 || s == 92 || s == 93) put_memarg(m, i, &c, out);
            else if (s == 12 || s == 13) cw_buf_put(out, c_bytes(&c, 16), 16);
            else if (s >= 21 && s <= 34) w8(out, c_u8(&c));
            else if (s >= 84 && s <= 91) { put_memarg(m, i, &c, out); w8(out, c_u8(&c)); }
            continue;
        }
        default: fail(h, "unsupported core instruction 0x%02x", op);
        }
        cw_buf_put(out, at, (size_t)(c.p - at));
    }
}

static void put_limits(CwBuf *b, const CoreLimits *l, int table) {
    if (table) w8(b, l->t);
    w8(b, l->flags);
    wleb(b, l->min);
    if (l->flags & 1) wleb(b, l->max);
}

static void merge_group(Host *h, Group *g) {
    Merge m = {.h = h, .g = g};
    CwBuf imp = {0}, fun = {0}, tab = {0}, mem = {0}, tag = {0}, glo = {0}, ele = {0}, cod = {0}, dat = {0};
    Vec imports = {0};
    uint32_t nfun = 0, ntab = 0, nmem = 0, ntag = 0, nglo = 0, nele = 0, ndat = 0, ncode = 0;
    /* host imports: canonical built-ins and functions of other groups */
    for (uint32_t k = 0; k < g->ninsts; k++) {
        CInst *i = g->insts[k];
        for (uint32_t x = 0; x < i->m->nif; x++) {
            CFunc *f = i->fn[x];
            if ((f->kind == F_DEFINED && f->inst->g == g) || f->mark == g) continue;
            f->mark = g;
            f->mark_idx = imports.n;
            push(h, &imports, f);
            w8(&imp, 0); /* module "" */
            w8(&imp, 0); /* name "" */
            w8(&imp, 0);
            wleb(&imp, merged_type(&m, f->sig));
        }
    }
    g->imports = (CFunc **)imports.v;
    g->nimports = imports.n;
    /* Index assignment. The instance with the most functions gets table 0, which the JIT calls
     * through natively; a memory used by canonical options gets memory 0. */
    CInst *big = g->insts[0];
    for (uint32_t k = 1; k < g->ninsts; k++) if (g->insts[k]->m->nfuncs > big->m->nfuncs) big = g->insts[k];
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t k = 0; k < g->ninsts; k++) {
            CInst *i = g->insts[k];
            if ((i == big) == (pass == 0))
                for (uint32_t x = 0; x < i->m->ntables; x++) {
                    CTable *t = i->tb[i->m->nit + x];
                    t->gidx = ntab++;
                    put_limits(&tab, &t->lim, 1);
                }
            for (uint32_t x = 0; x < i->m->nmems; x++) {
                CMem *t = i->me[i->m->nim + x];
                if ((t->canon != 0) != (pass == 0)) continue;
                if (t->canon && nmem) fail(h, "canonical options over several memories of linked core instances are not supported");
                t->gidx = nmem++;
                put_limits(&mem, &t->lim, 0);
            }
        }
    uint32_t next = g->nimports;
    for (uint32_t k = 0; k < g->ninsts; k++) {
        CInst *i = g->insts[k];
        i->type_map = NEWN(h, uint32_t, i->m->ntypes);
        for (uint32_t x = 0; x < i->m->ntypes; x++) i->type_map[x] = merged_type(&m, i->m->types[x]);
        for (uint32_t x = 0; x < i->m->nfuncs; x++) {
            i->fn[i->m->nif + x]->gidx = next++;
            wleb(&fun, i->type_map[i->m->funcs[x]]);
            nfun++;
        }
        for (uint32_t x = 0; x < i->m->nglobals; x++) i->gl[i->m->nig + x]->gidx = nglo++;
        for (uint32_t x = 0; x < i->m->ntags; x++) {
            i->tg[i->m->nitag + x]->gidx = ntag++;
            w8(&tag, 0);
            wleb(&tag, merged_type(&m, i->m->tags[x]));
        }
        i->elem_base = nele;
        nele += i->m->nelems;
        i->data_base = ndat;
        ndat += i->m->ndatas;
    }
    for (uint32_t k = 0; k < g->ninsts; k++) {
        CInst *i = g->insts[k];
        for (uint32_t x = 0; x < i->m->nglobals; x++) {
            const CoreGlobal *d = &i->m->globals[x];
            w8(&glo, d->t);
            w8(&glo, d->mut);
            put_expr(&m, i, &glo, d->init, d->init_end, 1);
            w8(&glo, 0x0b);
        }
        for (uint32_t x = 0; x < i->m->nelems; x++) {
            const CoreElem *e = &i->m->elems[x];
            int decl = (e->flags & 3) == 3, exprs = (e->flags & 4) != 0;
            w8(&ele, (uint8_t)((exprs ? 4 : 0) | (decl ? 3 : 1)));
            w8(&ele, exprs ? e->reftype : 0);
            wleb(&ele, e->n);
            Cur c = {h, e->items, e->end};
            for (uint32_t n = 0; n < e->n; n++) {
                if (exprs) {
                    const uint8_t *s = c.p, *t = c_expr(&c);
                    put_expr(&m, i, &ele, s, t, 1);
                    w8(&ele, 0x0b);
                } else wleb(&ele, map_func(&m, i, c_u32(&c)));
            }
        }
        for (uint32_t x = 0; x < i->m->ndatas; x++) {
            w8(&dat, 1);
            wleb(&dat, i->m->datas[x].n);
            cw_buf_put(&dat, i->m->datas[x].bytes, i->m->datas[x].n);
        }
        for (uint32_t x = 0; x < i->m->nfuncs; x++) {
            CwBuf b = {0};
            put_body(&m, i, i->m->bodies[x], i->m->body_len[x], &b);
            wleb(&cod, b.len);
            cw_buf_put(&cod, b.p, b.len);
            if (b.oom) cod.oom = 1;
            cw_buf_free(&b);
            ncode++;
        }
    }
    /* one instantiation function per instance: element segments, data segments, start */
    uint32_t init_type = merged_type(&m, ">");
    for (uint32_t k = 0; k < g->ninsts; k++) {
        CInst *i = g->insts[k];
        CwBuf b = {0};
        w8(&b, 0);
        for (uint32_t x = 0; x < i->m->nelems; x++) {
            const CoreElem *e = &i->m->elems[x];
            if (e->flags & 1) continue;
            put_expr(&m, i, &b, e->off, e->off_end, 0);
            w8(&b, 0x41); wsleb(&b, 0);
            w8(&b, 0x41); wsleb(&b, (int32_t)e->n);
            w8(&b, 0xfc); w8(&b, 12); wleb(&b, i->elem_base + x); wleb(&b, map_table(&m, i, e->table));
            w8(&b, 0xfc); w8(&b, 13); wleb(&b, i->elem_base + x);
        }
        for (uint32_t x = 0; x < i->m->ndatas; x++) {
            const CoreData *d = &i->m->datas[x];
            if (d->flags == 1) continue;
            put_expr(&m, i, &b, d->off, d->off_end, 0);
            w8(&b, 0x41); wsleb(&b, 0);
            w8(&b, 0x41); wsleb(&b, (int32_t)d->n);
            w8(&b, 0xfc); w8(&b, 8); wleb(&b, i->data_base + x); wleb(&b, map_mem(&m, i, d->mem));
            w8(&b, 0xfc); w8(&b, 9); wleb(&b, i->data_base + x);
        }
        if (i->m->start >= 0) { w8(&b, 0x10); wleb(&b, map_func(&m, i, (uint32_t)i->m->start)); }
        if (b.len > 1) {
            w8(&b, 0x0b);
            i->init = next++;
            wleb(&fun, init_type);
            nfun++;
            wleb(&cod, b.len);
            cw_buf_put(&cod, b.p, b.len);
            ncode++;
        }
        if (b.oom) cod.oom = 1;
        cw_buf_free(&b);
    }
    if (m.ndeclared) { /* functions whose only declaration was an export or import */
        w8(&ele, 3);
        w8(&ele, 0);
        wleb(&ele, m.ndeclared);
        cw_buf_put(&ele, m.declared.p, m.declared.len);
        nele++;
    }
    cw_buf_free(&m.declared);
    CwBuf *o = &g->wasm;
    cw_buf_put(o, "\0asm\1\0\0\0", 8);
    wsection(o, 1, m.types.n, &m.type_sec);
    wsection(o, 2, g->nimports, &imp);
    wsection(o, 3, nfun, &fun);
    wsection(o, 4, ntab, &tab);
    wsection(o, 5, nmem, &mem);
    wsection(o, 13, ntag, &tag);
    wsection(o, 6, nglo, &glo);
    wsection(o, 9, nele, &ele);
    if (ndat) { w8(o, 12); CwBuf n = {0}; wleb(&n, ndat); wleb(o, n.len); cw_buf_put(o, n.p, n.len); cw_buf_free(&n); }
    wsection(o, 10, ncode, &cod);
    wsection(o, 11, ndat, &dat);
    if (o->oom) fail(h, "out of memory");
}

static void build_groups(Host *h) {
    /* Function imports do not need a shared module, but calls inside one are much faster: merge
     * across them as long as the result keeps a single memory. */
    for (uint32_t k = 0; k < h->core_insts.n; k++) {
        CInst *i = h->core_insts.v[k];
        if (!i->m) continue;
        for (uint32_t x = 0; x < i->m->nif; x++) {
            CFunc *f = i->fn[x];
            if (f->kind != F_DEFINED) continue;
            CInst *a = uf_root(i), *b = uf_root(f->inst);
            if (a != b && a->nmem + b->nmem <= 1) uf_join(a, b);
        }
    }
    for (uint32_t k = 0; k < h->core_insts.n; k++) {
        CInst *i = h->core_insts.v[k];
        if (!i->m) continue;
        CInst *r = uf_root(i); /* the oldest instance of the set */
        if (!r->g) {
            r->g = NEW(h, Group);
            r->g->h = h;
            r->g->id = h->groups.n;
            r->g->insts = NEWN(h, CInst *, h->core_insts.n);
            push(h, &h->groups, r->g);
        }
        i->g = r->g;
        r->g->insts[r->g->ninsts++] = i;
    }
    for (uint32_t k = 0; k < h->groups.n; k++) merge_group(h, h->groups.v[k]);
}

static uint32_t host_call(void *ud, uint32_t idx, const uint64_t *args, uint32_t nargs, uint64_t *results, uint32_t nresults);

static void load_group(Host *h, Group *g) {
    uint64_t words = 1ull << 20;
    while (words < g->wasm.len * 8u) words <<= 1;
    uint32_t rc;
    for (;;) {
        if (cw_jit_init(&g->jit, words, h->cfg->mem_bytes)) fail(h, "failed to reserve memory");
        g->live = 1;
        cw_jit_set_host_fn(&g->jit, host_call, g);
        rc = cw_jit_load(&g->jit, g->wasm.p, g->wasm.len);
        if (rc != 22u || words >= (1ull << 27)) break;
        cw_jit_free(&g->jit);
        g->live = 0;
        words <<= 1;
    }
    if (rc) fail(h, "linked core module rejected by the engine (status %u)", rc);
    if (h->cfg->use_jit) {
        rc = cw_jit_compile(&g->jit, g->wasm.p, g->wasm.len);
        if (rc && rc != CW_JIT_DECLINED) fprintf(stderr, "clever-wasm: warning: JIT compilation failed (status %u); using the interpreter\n", rc);
    }
}

/* ---- running ---- */
static uint32_t trap(Host *h, const char *why) { h->why = why; return COMPONENT_TRAP_RC; }

/* Accessible bytes of a canonical memory (always memory 0 of its module). */
static uint8_t *mem_view(const CMem *m, uint64_t *size) {
    static uint8_t none[1];
    if (!m) { *size = 0; return none; }
    CwJit *j = &m->inst->g->jit;
    uint64_t pages = j->vm[VM_PAGES], bytes = pages <= 65536u ? pages * PAGE : 0;
    if (bytes > j->mem_len) bytes = j->mem_len;
    if (j->ctx->reserved[0] < bytes) bytes = j->ctx->reserved[0];
    *size = bytes;
    return j->mem;
}

/* Calls a function of a merged module, possibly from inside one of its own host calls. The engine
 * keeps one interpreter stack per module; when an interpreted frame is suspended in the host call
 * that led here, its stack and header state are set aside for the duration of the call. */
static uint32_t call_module(Host *h, Group *g, uint32_t f, const uint64_t *args, uint32_t n, uint64_t *res) {
    char here;
    uintptr_t sp = (uintptr_t)&here;
    if ((sp < h->stack_base ? h->stack_base - sp : sp - h->stack_base) > h->stack_limit) return 6u;
    CwJit *j = &g->jit;
    uint64_t *vm = j->vm, *save = NULL, r[8] = {0};
    size_t nv = 0, nc = 0;
    uint64_t mapped = j->ctx->reserved[0];
    if (vm[VM_HOST_FUNC]) {
        uint64_t base = vm[VM_HOST_BASE], csp = vm[VM_HOST_CSP], callee = vm[VM_HOST_FUNC] - 1;
        uint64_t np = callee < 32768u ? (vm[VM_FUNCS + 2 * callee + 1] >> 16) & 0xffffu : 0;
        if (base > VM_VSTACK_WORDS || np > VM_VSTACK_WORDS - base || csp > VM_CSTACK_FRAMES) return trap(h, "corrupt interpreter state");
        nv = (size_t)(base + np);
        nc = (size_t)csp * 2;
        if (!(save = malloc((12 + nv + nc + 1) * sizeof *save))) return trap(h, "out of memory");
        memcpy(save, vm + 12, 12 * sizeof *save);
        memcpy(save + 12, vm + VM_VSTACK, nv * sizeof *save);
        memcpy(save + 12 + nv, vm + VM_CSTACK, nc * sizeof *save);
        vm[VM_HOST_FUNC] = 0;
    }
#if defined(__x86_64__)
    /* The x86_64 host leaves an outer native activation's context to its caller (the ARM64 host
     * saves it itself). Memory size, its limit and the zero-page watermark (padding) stay current. */
    const CwJitCtx outer = *j->ctx;
#endif
    uint32_t nres = 0, rc = cw_jit_call(j, f, args, n, 0, r, &nres);
#if defined(__x86_64__)
    j->ctx->entry_sp = outer.entry_sp;
    memcpy(j->ctx->args, outer.args, sizeof outer.args);
    memcpy(j->ctx->xargs, outer.xargs, sizeof outer.xargs);
    memcpy(j->ctx->results, outer.results, sizeof outer.results);
    memcpy(j->ctx->reserved + 1, outer.reserved + 1, sizeof outer.reserved - sizeof outer.reserved[0]);
    j->ctx->depth = outer.depth;
    j->ctx->vfp = outer.vfp;
#endif
    memcpy(res, r, sizeof r);
    if (save) {
        memcpy(vm + 12, save, 12 * sizeof *save);
        memcpy(vm + VM_VSTACK, save + 12, nv * sizeof *save);
        memcpy(vm + VM_CSTACK, save + 12 + nv, nc * sizeof *save);
        free(save);
        /* the x86_64 host keeps the whole reservation writable while it interprets */
        if (!rc && j->ctx->reserved[0] < mapped) {
            if (mprotect(j->mem + j->ctx->reserved[0], mapped - j->ctx->reserved[0], PROT_READ | PROT_WRITE)) return 22u;
            j->ctx->reserved[0] = mapped;
        }
    }
    return rc;
}

static uint32_t run_cfunc(Host *h, CFunc *f, const uint64_t *args, uint32_t n, uint64_t *res);

/* Appends the value of type t to `out`, from flat values or (from_mem) from memory at src[0]. */
static uint32_t lift(Host *h, CompInst *ci, const Opts *o, uint32_t t, const uint64_t *src, uint32_t nsrc, int from_mem, CwBuf *out) {
    uint64_t jsmall[32], *hj = jsmall, hj_len = 32, ret[2] = {0, 0}, msize;
    uint8_t *mem = mem_view(o->mem, &msize);
    uint32_t rc;
    size_t want = 256;
    for (;;) {
        uint8_t *dst = cw_buf_room(out, want);
        if (!dst) { rc = trap(h, "out of memory"); break; }
        size_t room = out->cap - out->len;
        rc = cw_cm_lift(h->ty, h->ty_len, t, mem, msize, src, nsrc, from_mem != 0, o->enc, MAX_STREAM, dst, room, hj, hj_len, ret, 2);
        if (rc) break;
        if (ret[0] > room) { want = (size_t)ret[0]; continue; }
        if (ret[1] * 2 > hj_len) {
            if (hj != jsmall) free(hj);
            hj_len = ret[1] * 2;
            hj = malloc(hj_len * sizeof *hj);
            if (!hj) { hj = jsmall; rc = trap(h, "out of memory"); break; }
            continue;
        }
        if (ret[1]) rc = cw_cm_lift_handles(ci->ht, ci->ht_len, hj, hj_len, (uint32_t)ret[1], dst, ret[0]);
        if (!rc) out->len += (size_t)ret[0];
        break;
    }
    if (hj != jsmall) free(hj);
    return rc;
}

/* Calls the guest allocator and checks what it returns. */
static uint32_t guest_alloc(Host *h, CompInst *ci, const Opts *o, uint64_t size, uint32_t lg, uint64_t *ptr) {
    uint64_t a[4] = {0, 0, 1u << lg, size}, r[8], msize;
    if (!o->realloc) return trap(h, "canonical option `realloc` is missing");
    ci->may_leave = 0;
    uint32_t rc = run_cfunc(h, o->realloc, a, 4, r);
    if (rc) return rc;
    ci->may_leave = 1;
    *ptr = r[0] & UINT32_MAX;
    mem_view(o->mem, &msize);
    return cw_cm_alloc_ok(*ptr, size, lg, msize) ? 0 : 242u;
}

/* Lowers one value from `in` into flat[0..nflat] or (to_mem) memory at dst. */
static uint32_t lower(Host *h, CompInst *ci, const Opts *o, uint32_t t, const uint8_t *in, size_t len, int to_mem, uint64_t dst,
                      uint64_t *flat, uint32_t nflat) {
    static const uint8_t empty[1] = {0};
    uint64_t asmall[32], *al = asmall, al_len = 32, ret[3] = {0, 0, 0}, msize;
    uint8_t *mem = mem_view(o->mem, &msize);
    uint32_t rc = 0;
    if (!in) in = empty;
    if (ty_flags(h, t)) { /* pointers or handles: find out what is needed first */
        for (;;) {
            rc = cw_cm_lower(h->ty, h->ty_len, t, in, len, LOWER_PLAN, to_mem != 0, dst, o->enc, mem, msize, flat, nflat,
                             al, al_len, ci->ht, ci->ht_len, ret, 3);
            if (rc || ret[0] * 2 <= al_len) break;
            if (al != asmall) free(al);
            al_len = ret[0] * 2;
            if (!(al = malloc(al_len * sizeof *al))) { al = asmall; rc = trap(h, "out of memory"); break; }
        }
        for (uint64_t i = 0; !rc && i < ret[0]; i++)
            rc = guest_alloc(h, ci, o, al[2 * i] & UINT32_MAX, (uint32_t)(al[2 * i] >> 32), &al[2 * i + 1]);
        while (!rc && cw_cm_handle_room(ci->ht, ci->ht_len) < ret[1]) {
            uint64_t n = ci->ht_len * 2, *p = n > MAX_HANDLE_WORDS ? NULL : realloc(ci->ht, n * sizeof *p);
            if (!p) { rc = 241u; break; }
            memset(p + ci->ht_len, 0, (n - ci->ht_len) * sizeof *p);
            ci->ht = p;
            ci->ht_len = n;
        }
        mem = mem_view(o->mem, &msize);
    }
    if (!rc) rc = cw_cm_lower(h->ty, h->ty_len, t, in, len, LOWER_STORE, to_mem != 0, dst, o->enc, mem, msize, flat, nflat,
                              al, al_len, ci->ht, ci->ht_len, ret, 3);
    if (al != asmall) free(al);
    return rc;
}

/* Calls a component function with lifted parameters; appends the lifted result to `out`. */
static uint32_t call_func(Host *h, Func *f, const uint8_t *in, size_t in_len, CwBuf *out) {
    h->lifted_calls++;
    if (f->host) return wasi_p2_call(h->wasi, f->host, in, in_len, out);
    CompInst *ci = f->ci;
    if (ci->entered) return trap(h, "cannot enter component instance");
    ci->entered = 1;
    uint32_t P = func_params(h, f->type), R = func_result(h, f->type), rc, n = ty_flat(h, P);
    uint64_t flat[MAX_FLAT_PARAMS] = {0}, res[8] = {0};
    if (n > MAX_FLAT_PARAMS) {
        n = 1;
        rc = guest_alloc(h, ci, &f->o, ty_size(h, P), ty_lg(h, P), &flat[0]);
        if (!rc) rc = lower(h, ci, &f->o, P, in, in_len, 1, flat[0], res, 8);
    } else rc = lower(h, ci, &f->o, P, in, in_len, 0, 0, flat, MAX_FLAT_PARAMS);
    if (!rc) rc = run_cfunc(h, f->core, flat, n, res);
    if (!rc && ci->ht[3]) rc = trap(h, "borrowed handle still held when the call returned");
    if (!rc && R) rc = lift(h, ci, &f->o, R, res, 1, ty_flat(h, R) > 1, out);
    if (!rc && f->post) {
        uint64_t none[8];
        ci->may_leave = 0;
        rc = run_cfunc(h, f->post, res, (uint32_t)strlen(f->post->sig) - 1, none);
        if (!rc) ci->may_leave = 1;
    }
    if (!rc) ci->entered = 0;
    return rc;
}

/* canon lower: a core call from `c->ci` to a component function. */
static uint32_t call_lowered(Host *h, CFunc *c, const uint64_t *args, uint32_t nargs, uint64_t *res) {
    uint32_t P = func_params(h, c->f->type), R = func_result(h, c->f->type);
    int spill = ty_flat(h, P) > MAX_FLAT_PARAMS;
    uint32_t np = spill ? 1 : ty_flat(h, P);
    if (nargs < np + (ty_flat(h, R) > 1)) return trap(h, "malformed core call");
    CwBuf in = {0}, out = {0};
    uint32_t rc = lift(h, c->ci, &c->o, P, args, np, spill, &in);
    if (!rc) rc = call_func(h, c->f, in.p, in.len, &out);
    if (!rc && R) {
        if (ty_flat(h, R) > 1) { uint64_t none[1]; rc = lower(h, c->ci, &c->o, R, out.p, out.len, 1, args[np] & UINT32_MAX, none, 1); }
        else rc = lower(h, c->ci, &c->o, R, out.p, out.len, 0, 0, res, 1);
    }
    cw_buf_free(&in);
    cw_buf_free(&out);
    return rc;
}

static uint32_t drop_resource(Host *h, CompInst *from, uint32_t rt, uint32_t rep) {
    uint32_t owner = rt >> 16;
    if (!owner) { wasi_p2_drop(h->wasi, rep); return 0; }
    CompInst *ci = h->comp_insts.v[owner - 1];
    CFunc *dtor = ci->res.v[(rt & 0xffffu) - 1];
    if (!dtor) return 0;
    if (ci != from && ci->entered) return trap(h, "cannot enter component instance");
    int was = ci->entered;
    uint64_t a = rep, r[8];
    ci->entered = 1;
    uint32_t rc = run_cfunc(h, dtor, &a, 1, r);
    if (!rc) ci->entered = was;
    return rc;
}

static uint32_t run_cfunc(Host *h, CFunc *f, const uint64_t *args, uint32_t n, uint64_t *res) {
    if (f->kind == F_DEFINED) return call_module(h, f->inst->g, f->gidx, args, n, res);
    CompInst *ci = f->ci;
    if (n < 1 && f->kind != F_LOWER) return trap(h, "malformed core call");
    uint64_t r[2] = {0, 0};
    uint32_t rc, a = n ? (uint32_t)args[0] : 0;
    if (f->kind == F_RES_REP) {
        rc = cw_cm_handle_rep(ci->ht, ci->ht_len, a, f->rt, r, 2);
        res[0] = r[0];
        return rc;
    }
    if (!ci->may_leave) return trap(h, "cannot leave component instance");
    switch (f->kind) {
    case F_LOWER: return call_lowered(h, f, args, n, res);
    case F_RES_NEW:
        while (!(res[0] = cw_cm_handle_add(ci->ht, ci->ht_len, f->rt, a))) {
            uint64_t w = ci->ht_len * 2, *p = w > MAX_HANDLE_WORDS ? NULL : realloc(ci->ht, w * sizeof *p);
            if (!p) return 241u;
            memset(p + ci->ht_len, 0, (w - ci->ht_len) * sizeof *p);
            ci->ht = p;
            ci->ht_len = w;
        }
        return 0;
    default:
        rc = cw_cm_handle_drop(ci->ht, ci->ht_len, a, f->rt, r, 2);
        return !rc && r[1] ? drop_resource(h, ci, f->rt, (uint32_t)r[0]) : rc;
    }
}

/* CwHostFn of every merged module. */
static uint32_t host_call(void *ud, uint32_t idx, const uint64_t *args, uint32_t nargs, uint64_t *results, uint32_t nresults) {
    Group *g = ud;
    if (idx >= g->nimports) return trap(g->h, "malformed core call");
    uint64_t res[8] = {0};
    uint32_t rc = run_cfunc(g->h, g->imports[idx], args, nargs, res);
    if (!rc && nresults) memcpy(results, res, (nresults < 8 ? nresults : 8) * sizeof *res);
    return rc;
}

const char *cw_trap_name(uint32_t rc) {
    switch (rc) {
    case 1: return "wasm `unreachable` instruction executed";
    case 2: return "integer divide by zero";
    case 3: return "integer overflow";
    case 4: return "out of bounds memory access";
    case 5: return "all fuel consumed";
    case 6: return "call stack exhausted";
    case 7: return "value stack exhausted";
    case 8: return "undefined element: out of bounds table access";
    case 9: return "uninitialized element";
    case 10: return "indirect call type mismatch";
    case 11: return "out of bounds table access";
    case 12: return "uncaught exception";
    case 13: return "null exception reference";
    case 14: return "unaligned atomic";
    case 15: return "too many live exceptions";
    case 16: return "atomic wait on non-shared memory";
    case 17: return "atomic wait would never be notified";
    case 18: return "null reference";
    case 19: return "cast failure";
    case 20: return "export not found";
    case 21: return "argument count mismatch";
    case 22: return "workspace too small";
    case 23: return "memory buffer too small";
    case 24: return "unsupported runtime operation";
    case 25: return "output buffer too small";
    case 26: return "bad function index";
    case 27: return "out of bounds array access";
    case 28: return "garbage-collected heap exhausted";
    case 29: return "unhandled tag";
    case 30: return "continuation already consumed";
    default: return rc >= 100 && rc < 200 ? "invalid module" : "unknown error";
    }
}

static const char *trap_name(const Host *h, uint32_t rc) {
    switch (rc) {
    case 230: return "canonical ABI: value out of bounds of memory";
    case 231: return "canonical ABI: unaligned pointer";
    case 232: return "canonical ABI: invalid UTF-8 string";
    case 233: return "canonical ABI: unpaired UTF-16 surrogate";
    case 234: return "canonical ABI: invalid character";
    case 235: return "canonical ABI: invalid discriminant";
    case 236: return "canonical ABI: string or list too long";
    case 237: return "unknown handle index";
    case 238: return "handle index used with the wrong type";
    case 239: return "cannot remove owned resource while borrowed";
    case 240: return "cannot lift own resource from a borrow";
    case 241: return "handle table full";
    case 242: return "canonical ABI: realloc returned an invalid pointer";
    case 243: return "canonical ABI: malformed host value";
    case 244: return "canonical ABI: value too large";
    case WASI_P2_TRAP_RC: return wasi_p2_trap_reason(h->wasi);
    case COMPONENT_TRAP_RC: return h->why ? h->why : "component trap";
    default: return cw_trap_name(rc);
    }
}

/* ---- WAVE text: arguments and results of --invoke ---- */
typedef struct { Host *h; const char *p, *end; } Wave;

static void wave_ws(Wave *w) { while (w->p < w->end && (*w->p == ' ' || *w->p == '\t' || *w->p == '\n')) w->p++; }
static int wave_accept(Wave *w, char c) { wave_ws(w); if (w->p < w->end && *w->p == c) { w->p++; return 1; } return 0; }
static int wave_word(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == '%'; }
static Str wave_token(Wave *w) {
    wave_ws(w);
    if (w->p < w->end && *w->p == '%') w->p++;
    const char *s = w->p;
    while (w->p < w->end && wave_word(*w->p)) w->p++;
    return (Str){s, (uint32_t)(w->p - s)};
}

/* One character of a quoted literal as UTF-8 into out[4]; returns its length, 0 on error. */
static uint32_t wave_char(Wave *w, char *out) {
    if (w->p >= w->end) return 0;
    if (*w->p != '\\') {
        uint32_t n = (uint8_t)*w->p < 0x80 ? 1 : (uint8_t)*w->p < 0xe0 ? 2 : (uint8_t)*w->p < 0xf0 ? 3 : 4;
        if (n > (size_t)(w->end - w->p)) return 0;
        memcpy(out, w->p, n);
        w->p += n;
        return n;
    }
    if (++w->p >= w->end) return 0;
    char c = *w->p++;
    switch (c) {
    case 'n': *out = '\n'; return 1;
    case 't': *out = '\t'; return 1;
    case 'r': *out = '\r'; return 1;
    case '\\': case '"': case '\'': *out = c; return 1;
    case 'u': {
        uint32_t v = 0;
        if (w->p >= w->end || *w->p++ != '{') return 0;
        for (int k = 0; w->p < w->end && *w->p != '}'; w->p++, k++) {
            char d = *w->p;
            uint32_t x = d >= '0' && d <= '9' ? (uint32_t)(d - '0') : d >= 'a' && d <= 'f' ? (uint32_t)(d - 'a' + 10) : d >= 'A' && d <= 'F' ? (uint32_t)(d - 'A' + 10) : 99;
            if (x == 99 || k == 6) return 0;
            v = v * 16 + x;
        }
        if (w->p >= w->end || v > 0x10ffff || (v >= 0xd800 && v < 0xe000)) return 0;
        w->p++;
        if (v < 0x80) { out[0] = (char)v; return 1; }
        if (v < 0x800) { out[0] = (char)(0xc0 | v >> 6); out[1] = (char)(0x80 | (v & 63)); return 2; }
        if (v < 0x10000) { out[0] = (char)(0xe0 | v >> 12); out[1] = (char)(0x80 | (v >> 6 & 63)); out[2] = (char)(0x80 | (v & 63)); return 3; }
        out[0] = (char)(0xf0 | v >> 18); out[1] = (char)(0x80 | (v >> 12 & 63)); out[2] = (char)(0x80 | (v >> 6 & 63)); out[3] = (char)(0x80 | (v & 63));
        return 4;
    }
    default: return 0;
    }
}

static int wave_parse(Wave *w, uint32_t t, CwBuf *out);

static int find_label(const Host *h, uint32_t t, Str s, uint32_t *i) {
    uint32_t k = ty_kind(h, t);
    if (k == K_OPTION || k == K_RESULT) {
        const char *const names[2][2] = {{"none", "some"}, {"ok", "err"}};
        for (*i = 0; *i < 2; ++*i) if (eq(s, cstr(names[k == K_RESULT][*i]))) return 1;
        return 0;
    }
    for (*i = 0; *i < ty_n(h, t); ++*i) if (eq(ty_label(h, t, *i), s)) return 1;
    return 0;
}

static int wave_int(Str s, int is_signed, unsigned bits, uint64_t *v) {
    char buf[40], *end;
    if (s.n == 0 || s.n >= sizeof buf || (!is_signed && s.p[0] == '-')) return 0;
    memcpy(buf, s.p, s.n);
    buf[s.n] = 0;
    errno = 0;
    if (is_signed) {
        long long x = strtoll(buf, &end, 0);
        long long lim = bits == 64 ? INT64_MAX : (1ll << (bits - 1)) - 1;
        if (x > lim || x < -lim - 1) return 0;
        *v = (uint64_t)x;
    } else {
        *v = strtoull(buf, &end, 0);
        if (bits < 64 && *v >> bits) return 0;
    }
    return !*end && !errno;
}

static int wave_parse(Wave *w, uint32_t t, CwBuf *out) {
    Host *h = w->h;
    uint32_t k = ty_kind(h, t), n = ty_n(h, t), i;
    uint64_t v = 0;
    switch (k) {
    case K_BOOL: {
        Str s = wave_token(w);
        uint8_t b = eq(s, cstr("true"));
        if (!b && !eq(s, cstr("false"))) return 0;
        cw_buf_put(out, &b, 1);
        return 1;
    }
    case K_S8: case K_U8: case K_S16: case K_U16: case K_S32: case K_U32: case K_S64: case K_U64: {
        unsigned lg = (k - K_S8) / 2;
        if (!wave_int(wave_token(w), (k - K_S8) % 2 == 0, 8u << lg, &v)) return 0;
        cw_buf_put(out, &v, 1u << lg);
        return 1;
    }
    case K_F32: case K_F64: {
        Str s = wave_token(w);
        char buf[64], *end;
        if (!s.n || s.n >= sizeof buf) return 0;
        memcpy(buf, s.p, s.n);
        buf[s.n] = 0;
        if (k == K_F32) { float f = strtof(buf, &end); cw_buf_put(out, &f, 4); }
        else { double f = strtod(buf, &end); cw_buf_put(out, &f, 8); }
        return !*end;
    }
    case K_CHAR: {
        char b[4];
        if (!wave_accept(w, '\'')) return 0;
        uint32_t len = wave_char(w, b);
        if (!len || w->p >= w->end || *w->p++ != '\'') return 0;
        uint8_t c = (uint8_t)b[0];
        uint32_t x = len == 1 ? c : len == 2 ? c & 31u : len == 3 ? c & 15u : c & 7u;
        for (i = 1; i < len; i++) x = x << 6 | ((uint8_t)b[i] & 63u);
        cw_buf_put(out, &x, 4);
        return 1;
    }
    case K_STRING: {
        size_t at = out->len;
        uint32_t len = 0;
        cw_buf_put(out, &len, 4);
        if (!wave_accept(w, '"')) return 0;
        while (w->p < w->end && *w->p != '"') {
            char b[4];
            uint32_t m = wave_char(w, b);
            if (!m) return 0;
            cw_buf_put(out, b, m);
        }
        if (w->p >= w->end || out->oom) return 0;
        w->p++;
        len = (uint32_t)(out->len - at - 4);
        memcpy(out->p + at, &len, 4);
        return 1;
    }
    case K_LIST: {
        size_t at = out->len;
        uint32_t len = 0;
        cw_buf_put(out, &len, 4);
        if (!wave_accept(w, '[')) return 0;
        while (!wave_accept(w, ']')) {
            if (len && !wave_accept(w, ',')) return 0;
            if (wave_accept(w, ']')) break;
            if (!wave_parse(w, (uint32_t)ty_a(h, t), out)) return 0;
            len++;
        }
        if (out->oom) return 0;
        memcpy(out->p + at, &len, 4);
        return 1;
    }
    case K_TUPLE:
        if (!wave_accept(w, '(')) return 0;
        for (i = 0; i < n; i++) if ((i && !wave_accept(w, ',')) || !wave_parse(w, ty_kid(h, t, i), out)) return 0;
        wave_accept(w, ',');
        return wave_accept(w, ')');
    case K_RECORD: { /* fields in any order; an omitted option is `none` */
        CwBuf *f = calloc(n ? n : 1, sizeof *f);
        int ok = f && wave_accept(w, '{'), first = 1;
        while (ok && !wave_accept(w, '}')) {
            if (!first && !wave_accept(w, ',')) { ok = 0; break; }
            if (!first && wave_accept(w, '}')) break;
            first = 0;
            ok = find_label(h, t, wave_token(w), &i) && !f[i].len && wave_accept(w, ':') && wave_parse(w, ty_kid(h, t, i), &f[i]);
        }
        for (i = 0; f && i < n; i++) {
            if (!f[i].len && ty_kind(h, ty_kid(h, t, i)) == K_OPTION) cw_buf_put(out, &v, 4);
            else if (!f[i].len || f[i].oom) ok = 0;
            else cw_buf_put(out, f[i].p, f[i].len);
            cw_buf_free(&f[i]);
        }
        free(f);
        return ok;
    }
    case K_FLAGS: {
        uint32_t bits = 0;
        if (!wave_accept(w, '{')) return 0;
        while (!wave_accept(w, '}')) {
            if (!find_label(h, t, wave_token(w), &i)) return 0;
            bits |= 1u << i;
            wave_accept(w, ',');
        }
        cw_buf_put(out, &bits, 4);
        return 1;
    }
    case K_VARIANT: case K_ENUM: case K_OPTION: case K_RESULT:
        if (!find_label(h, t, wave_token(w), &i)) return 0;
        cw_buf_put(out, &i, 4);
        if (!ty_kid(h, t, i)) return 1;
        return wave_accept(w, '(') && wave_parse(w, ty_kid(h, t, i), out) && wave_accept(w, ')');
    default: return 0; /* handles cannot be written down */
    }
}

static void wave_escaped(const uint8_t *p, uint32_t n, char quote) {
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] == '\n') fputs("\\n", stdout);
        else if (p[i] == '\t') fputs("\\t", stdout);
        else if (p[i] == '\r') fputs("\\r", stdout);
        else if (p[i] < 0x20 || p[i] == 0x7f) printf("\\u{%x}", p[i]);
        else { if (p[i] == (uint8_t)quote || p[i] == '\\') putchar('\\'); putchar(p[i]); }
    }
}

static uint64_t rd(CwReader *r, size_t n) {
    uint64_t v = 0;
    if (n > (size_t)(r->end - r->p)) { r->bad = 1; r->p = r->end; return 0; }
    memcpy(&v, r->p, n);
    r->p += n;
    return v;
}

static void wave_float(double v, int digits) {
    if (isnan(v)) fputs("nan", stdout);
    else if (isinf(v)) fputs(v < 0 ? "-inf" : "inf", stdout);
    else {
        char b[40];
        int p = 1;
        do snprintf(b, sizeof b, "%.*g", p, v);
        while (p++ < digits && (digits == 9 ? (double)strtof(b, NULL) : strtod(b, NULL)) != v);
        fputs(b, stdout);
    }
}

static int wave_keyword(Str s) {
    static const char *const words[] = {"true", "false", "inf", "nan", "some", "none", "ok", "err"};
    for (size_t i = 0; i < sizeof words / sizeof *words; i++) if (eq(s, cstr(words[i]))) return 1;
    return 0;
}

static void wave_print(Host *h, uint32_t t, CwReader *r) {
    uint32_t k = ty_kind(h, t), n = ty_n(h, t), i;
    if (r->bad) return;
    switch (k) {
    case K_BOOL: fputs(rd(r, 1) ? "true" : "false", stdout); break;
    case K_S8: printf("%d", (int8_t)rd(r, 1)); break;
    case K_U8: printf("%u", (unsigned)rd(r, 1)); break;
    case K_S16: printf("%d", (int16_t)rd(r, 2)); break;
    case K_U16: printf("%u", (unsigned)rd(r, 2)); break;
    case K_S32: printf("%" PRId32, (int32_t)rd(r, 4)); break;
    case K_U32: printf("%" PRIu32, (uint32_t)rd(r, 4)); break;
    case K_S64: printf("%" PRId64, (int64_t)rd(r, 8)); break;
    case K_U64: printf("%" PRIu64, rd(r, 8)); break;
    case K_F32: { uint32_t b = (uint32_t)rd(r, 4); float f; memcpy(&f, &b, 4); wave_float(f, 9); break; }
    case K_F64: { uint64_t b = rd(r, 8); double f; memcpy(&f, &b, 8); wave_float(f, 17); break; }
    case K_CHAR: {
        uint32_t c = (uint32_t)rd(r, 4), len = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        uint8_t b[4];
        if (len == 1) b[0] = (uint8_t)c;
        else {
            for (i = len - 1; i; i--, c >>= 6) b[i] = (uint8_t)(0x80 | (c & 63));
            b[0] = (uint8_t)((len == 2 ? 0xc0 : len == 3 ? 0xe0 : 0xf0) | c);
        }
        putchar('\'');
        wave_escaped(b, len, '\'');
        putchar('\'');
        break;
    }
    case K_STRING: {
        uint32_t len = (uint32_t)rd(r, 4);
        if (len > (size_t)(r->end - r->p)) { r->bad = 1; return; }
        putchar('"');
        wave_escaped(r->p, len, '"');
        putchar('"');
        r->p += len;
        break;
    }
    case K_LIST: {
        uint32_t len = (uint32_t)rd(r, 4);
        putchar('[');
        for (i = 0; i < len && !r->bad; i++) { if (i) fputs(", ", stdout); wave_print(h, (uint32_t)ty_a(h, t), r); }
        putchar(']');
        break;
    }
    case K_TUPLE: case K_RECORD:
        putchar(k == K_TUPLE ? '(' : '{');
        for (i = 0; i < n; i++) {
            if (i) fputs(", ", stdout);
            if (k == K_RECORD) { Str l = ty_label(h, t, i); printf("%.*s: ", (int)l.n, l.p); }
            wave_print(h, ty_kid(h, t, i), r);
        }
        putchar(k == K_TUPLE ? ')' : '}');
        break;
    case K_FLAGS: {
        uint32_t bits = (uint32_t)rd(r, 4), any = 0;
        putchar('{');
        for (i = 0; i < n; i++) if (bits >> i & 1u) { Str l = ty_label(h, t, i); printf("%s%.*s", any++ ? ", " : "", (int)l.n, l.p); }
        putchar('}');
        break;
    }
    case K_VARIANT: case K_ENUM: case K_OPTION: case K_RESULT: {
        uint32_t c = (uint32_t)rd(r, 4);
        if (c >= n) { r->bad = 1; return; }
        if (k == K_OPTION) fputs(c ? "some" : "none", stdout);
        else if (k == K_RESULT) fputs(c ? "err" : "ok", stdout);
        else { Str l = ty_label(h, t, c); printf("%s%.*s", wave_keyword(l) ? "%" : "", (int)l.n, l.p); }
        if (ty_kid(h, t, c)) { putchar('('); wave_print(h, ty_kid(h, t, c), r); putchar(')'); }
        break;
    }
    default: printf("<resource %" PRIu64 ">", rd(r, 4));
    }
}

/* ---- entry ---- */
int cw_component_detect(const uint8_t *bytes, size_t len) {
    return len >= 8 && cw_cm_is_component(bytes, len) != 0;
}

/* "f" or "ns:pkg/iface@v#f"; the version may be left out. */
static Func *find_export(const Inst *root, const char *name) {
    const char *hash = strrchr(name, '#');
    if (!hash) {
        Item *i = inst_find(root, cstr(name));
        return i && i->space == X_FUNC ? i->p : NULL;
    }
    Str iface = {name, (uint32_t)(hash - name)};
    for (uint32_t k = 0; k < root->n; k++) {
        Str n = root->names[k];
        const char *at = memchr(n.p, '@', n.n);
        if (root->items[k].space != X_INSTANCE || !(eq(n, iface) || (at && eq((Str){n.p, (uint32_t)(at - n.p)}, iface)))) continue;
        Item *i = inst_find(root->items[k].p, cstr(hash + 1));
        if (i && i->space == X_FUNC) return i->p;
    }
    return NULL;
}

static Func *find_run(const Inst *root) {
    static const char name[] = "wasi:cli/run@0.2.";
    for (uint32_t k = 0; k < root->n; k++) {
        if (root->items[k].space != X_INSTANCE || root->names[k].n < sizeof name || memcmp(root->names[k].p, name, sizeof name - 1) != 0) continue;
        Item *i = inst_find(root->items[k].p, cstr("run"));
        if (i && i->space == X_FUNC) return i->p;
    }
    return NULL;
}

static void decode(Host *h) {
    uint64_t cap = h->len * 2 + 4096, nkinds = h->len / 2 + 64, ret[2] = {0, 0};
    for (;;) {
        uint64_t *kinds = malloc(nkinds * sizeof *kinds);
        free(h->ir);
        h->ir = malloc(cap * sizeof *h->ir);
        if (!kinds || !h->ir) { free(kinds); fail(h, "out of memory"); }
        uint32_t rc = cw_cm_decode(h->bytes, h->len, h->ir, cap, kinds, nkinds, ret, 2);
        free(kinds);
        if (rc == 0) break;
        if (rc == 217u && cap < h->len * 16) { cap *= 4; nkinds *= 4; continue; }
        if (rc == 218u) fail(h, "unsupported component feature at offset %" PRIu64 " (WASI 0.3 async, component values or fixed-size lists)", ret[1]);
        fail(h, "invalid component (status %u at offset %" PRIu64 ")", rc, ret[1]);
    }
    h->nir = ret[0];
}

static void run_stats(const Host *h) {
    uint32_t funcs = 0, imports = 0, native = 0;
    uint64_t words = 0;
    int jit = 0;
    for (uint32_t k = 0; k < h->groups.n; k++) {
        const Group *g = h->groups.v[k];
        uint32_t n = (uint32_t)g->jit.vm[2];
        funcs += n - g->nimports;
        imports += g->nimports;
        words += g->jit.vm_words;
        jit |= g->jit.image != NULL;
        for (uint32_t f = g->nimports; f < n; f++) native += cw_jit_native(&g->jit, f) ? 1u : 0u;
    }
    fprintf(stderr, "[clever-wasm] arch=%s mode=%s funcs=%u imports=%u native=%u vm_words=%" PRIu64 " component_instances=%u core_instances=%u modules=%u\n",
            CW_ARCH, jit ? "jit" : "interp", funcs, imports, native, words, h->comp_insts.n, h->core_insts.n, h->groups.n);
}

static int report(Host *h, uint32_t rc, const char *where) {
    uint32_t code = 0;
    fflush(stdout);
    if (wasi_p2_exited(h->wasi, &code)) return (int)(code & 0xffu);
    fprintf(stderr, "clever-wasm: error: wasm trap: %s (status %u) in '%s'\n", trap_name(h, rc), rc, where);
    return TRAP_EXIT_STATUS;
}

static int run(Host *h) {
    decode(h);
    h->ty_len = 1u << 14;
    h->ty = calloc(h->ty_len, sizeof *h->ty);
    if (!h->ty || cw_cm_type_init(h->ty, h->ty_len)) fail(h, "out of memory");
    load_host_wit(h);
    Comp root = {0, NULL};
    Inst *exports = instantiate(h, &root, NULL);
    build_groups(h);
    const CwComponentConfig *cfg = h->cfg;
    const char *name = cfg->invoke ? cfg->invoke : "wasi:cli/run";
    Func *f = cfg->invoke ? find_export(exports, cfg->invoke) : find_run(exports);
    if (!f) {
        if (cfg->invoke) fail(h, "export '%s' not found", cfg->invoke);
        fail(h, "the component does not export wasi:cli/run@0.2 (use --invoke to call another export)");
    }
    uint32_t P = func_params(h, f->type), R = func_result(h, f->type), np = ty_n(h, P);
    CwBuf in = {0}, out = {0};
    int status = 0;
    if (cfg->invoke) {
        if ((uint32_t)cfg->ninvoke_args != np) fail(h, "'%s' expects %u argument(s), got %d", name, np, cfg->ninvoke_args);
        for (uint32_t i = 0; i < np; i++) {
            const char *a = cfg->invoke_args[i];
            uint32_t t = ty_kid(h, P, i);
            Wave w = {h, a, a + strlen(a)};
            if (ty_kind(h, t) == K_STRING && a[0] != '"') { /* a bare word for a string parameter */
                uint32_t n = (uint32_t)strlen(a);
                cw_buf_put(&in, &n, 4);
                cw_buf_put(&in, a, n);
            } else if (!wave_parse(&w, t, &in) || (wave_ws(&w), w.p != w.end)) {
                Str l = ty_label(h, P, i);
                cw_buf_free(&in);
                fail(h, "bad argument '%s' for parameter '%.*s'", a, S(l));
            }
        }
    } else if (np || !R || ty_kind(h, R) != K_RESULT || ty_kid(h, R, 0) || ty_kid(h, R, 1)) fail(h, "wasi:cli/run has an unexpected type");
    for (uint32_t k = 0; k < h->groups.n; k++) load_group(h, h->groups.v[k]);
    if (cfg->stats) run_stats(h);

    uint32_t rc = 0;
    for (uint32_t k = 0; !rc && k < h->actions.n; k++) {
        Action *a = h->actions.v[k];
        uint64_t r[8];
        if (a->start) rc = call_func(h, a->start, NULL, 0, &out);
        else if (a->inst->init != UINT32_MAX) rc = call_module(h, a->inst->g, a->inst->init, NULL, 0, r);
    }
    if (rc) { status = report(h, rc, "instantiation"); goto done; }
    rc = call_func(h, f, in.p, in.len, &out);
    if (rc) { status = report(h, rc, name); goto done; }
    if (!cfg->invoke) status = out.len >= 4 && out.p[0] ? 1 : 0;
    else if (R) {
        CwReader r = {out.p, out.p + out.len, 0};
        wave_print(h, R, &r);
        putchar('\n');
        fflush(stdout);
    }
done:
    if (cfg->stats) fprintf(stderr, "[clever-wasm] host_calls=%" PRIu64 " component_calls=%" PRIu64 " live_resources=%u rc=%u\n",
                            wasi_p2_calls(h->wasi), h->lifted_calls, wasi_p2_live(h->wasi), rc);
    cw_buf_free(&in);
    cw_buf_free(&out);
    return status;
}

int cw_component_run(const CwComponentConfig *cfg, const uint8_t *bytes, size_t len) {
    Host *h = calloc(1, sizeof *h);
    if (!h) { fprintf(stderr, "clever-wasm: out of memory\n"); return 1; }
    h->cfg = cfg;
    h->bytes = bytes;
    h->len = len;
    int status = 1;
    struct rlimit rl;
    size_t stack = getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur < STACK_MAX ? (size_t)rl.rlim_cur : STACK_MAX;
    h->stack_base = (uintptr_t)&rl;
    h->stack_limit = stack > 2 * STACK_RESERVE ? stack - STACK_RESERVE : stack / 2;
    struct sigaction ign = {.sa_handler = SIG_IGN}, old;
    int piped = sigaction(SIGPIPE, NULL, &old) == 0 && old.sa_handler == SIG_DFL;
    if (piped) sigaction(SIGPIPE, &ign, NULL); /* a closed pipe is a stream-error, not a signal */
    h->wasi = wasi_p2_new(&cfg->wasi, h->err, sizeof h->err);
    if (!h->wasi) fprintf(stderr, "clever-wasm: %s\n", h->err);
    else if (setjmp(h->fail) == 0) status = run(h);
    else { fflush(stdout); fprintf(stderr, "clever-wasm: component error: %s\n", h->err); }
    for (uint32_t k = 0; k < h->groups.n; k++) {
        Group *g = h->groups.v[k];
        if (g->live) cw_jit_free(&g->jit);
        cw_buf_free(&g->wasm);
    }
    for (uint32_t k = 0; k < h->comp_insts.n; k++) free(((CompInst *)h->comp_insts.v[k])->ht);
    wasi_p2_free(h->wasi);
    free(h->ir);
    free(h->ty);
    for (Chunk *c = h->chunks, *n; c; c = n) { n = c->next; free(c); }
    free(h);
    if (piped) sigaction(SIGPIPE, &old, NULL);
    return status;
}
