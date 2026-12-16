/* Threads, futexes and Wasm atomics for clever-unkernel (see unkernel_smp.h). */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "unkernel_smp.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__aarch64__)
#include <sys/auxv.h>
#endif

/* ---- threads ---- */
uint32_t us_cores(uint32_t *performance) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    uint32_t cores = n > 0 ? (uint32_t)n : 1, perf = cores;
#if defined(__APPLE__)
    size_t size = sizeof perf;
    if (sysctlbyname("hw.perflevel0.physicalcpu", &perf, &size, NULL, 0)) perf = cores;
#endif
    if (performance) *performance = perf;
    return cores;
}

void us_thread_setup(const char *name) {
#if defined(__APPLE__)
    pthread_setname_np(name);
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

typedef struct {
    void (*fn)(void *, uint32_t);
    void *arg;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int go;          /* 0 wait, 1 run, -1 give up */
    uint32_t running;
} Gang;

typedef struct {
    Gang *gang;
    uint32_t index;
    pthread_t thread;
} Member;

static void *member_main(void *p) {
    Member *m = p;
    Gang *g = m->gang;
    us_thread_setup("sandbox");
    pthread_mutex_lock(&g->lock);
    while (!g->go) pthread_cond_wait(&g->changed, &g->lock);
    int go = g->go;
    pthread_mutex_unlock(&g->lock);
    if (go > 0) g->fn(g->arg, m->index);
    pthread_mutex_lock(&g->lock);
    g->running--;
    pthread_cond_broadcast(&g->changed);
    pthread_mutex_unlock(&g->lock);
    return NULL;
}

static struct timespec after_ns(int64_t ns) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += (time_t)(ns / 1000000000);
    t.tv_nsec += (long)(ns % 1000000000);
    if (t.tv_nsec >= 1000000000) { t.tv_nsec -= 1000000000; t.tv_sec++; }
    return t;
}

int us_parallel_peak(uint32_t n, void (*fn)(void *, uint32_t), void *arg, double (*sample)(void), double *peak) {
    Gang g = {.fn = fn, .arg = arg, .lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};
    Member *m = calloc(n, sizeof *m);
    uint32_t made = 0;
    if (!m) return -1;
    for (; made < n; made++) {
        m[made] = (Member){.gang = &g, .index = made};
        pthread_mutex_lock(&g.lock);
        g.running++;
        pthread_mutex_unlock(&g.lock);
        if (pthread_create(&m[made].thread, NULL, member_main, &m[made])) { g.running--; break; }
    }
    pthread_mutex_lock(&g.lock);
    g.go = made == n ? 1 : -1;
    pthread_cond_broadcast(&g.changed);
    while (sample && g.running) {
        struct timespec t = after_ns(5000000);
        pthread_cond_timedwait(&g.changed, &g.lock, &t);
        pthread_mutex_unlock(&g.lock);
        double v = sample();
        if (v > *peak) *peak = v;
        pthread_mutex_lock(&g.lock);
    }
    pthread_mutex_unlock(&g.lock);
    for (uint32_t i = 0; i < made; i++) pthread_join(m[i].thread, NULL);
    free(m);
    return made == n ? 0 : -1;
}

int us_parallel(uint32_t n, void (*fn)(void *, uint32_t), void *arg) { return us_parallel_peak(n, fn, arg, NULL, NULL); }

/* ---- futexes ----
 * A wait compares and queues under the bucket's lock and a notify takes the same lock, so a
 * store followed by a notify cannot fall between the two. notify returns an exact count,
 * which the operating systems' own futex calls on macOS do not. */
#define BUCKETS 256u
typedef struct Waiter {
    struct Waiter *next;
    const void *addr;
    UsBus *bus;
    int woken;
    pthread_cond_t cond;
} Waiter;

static struct Bucket {
    pthread_mutex_t lock;
    Waiter *head;
} buckets[BUCKETS];
static pthread_once_t buckets_once = PTHREAD_ONCE_INIT;

static void buckets_init(void) {
    for (uint32_t i = 0; i < BUCKETS; i++) pthread_mutex_init(&buckets[i].lock, NULL);
}

static struct Bucket *bucket(const void *addr) {
    pthread_once(&buckets_once, buckets_init);
    return &buckets[((uintptr_t)addr >> 2) * 2654435761u >> 24 & (BUCKETS - 1)];
}

static uint32_t futex_wait(UsBus *bus, const void *addr, int wide, uint64_t expected, int64_t timeout) {
    struct Bucket *b = bucket(addr);
    Waiter w = {.addr = addr, .bus = bus, .cond = PTHREAD_COND_INITIALIZER};
    struct timespec until = {0};
    if (timeout > 86400000000000) timeout = -1; /* longer than a day: no limit */
    if (timeout >= 0) until = after_ns(timeout);
    pthread_mutex_lock(&b->lock);
    uint64_t now = wide ? __atomic_load_n((const uint64_t *)addr, __ATOMIC_SEQ_CST)
                        : __atomic_load_n((const uint32_t *)addr, __ATOMIC_SEQ_CST);
    if (now != (wide ? expected : (uint32_t)expected)) {
        pthread_mutex_unlock(&b->lock);
        return 1;
    }
    w.next = b->head;
    b->head = &w;
    int rc = 0;
    while (!w.woken && !rc && !(bus && __atomic_load_n(&bus->stopping, __ATOMIC_SEQ_CST)))
        rc = timeout < 0 ? pthread_cond_wait(&w.cond, &b->lock) : pthread_cond_timedwait(&w.cond, &b->lock, &until);
    for (Waiter **at = &b->head; *at; at = &(*at)->next)
        if (*at == &w) { *at = w.next; break; }
    pthread_mutex_unlock(&b->lock);
    pthread_cond_destroy(&w.cond);
    return w.woken ? 0 : 2;
}

static uint32_t futex_notify(UsBus *bus, const void *addr, uint32_t count) {
    struct Bucket *b = bucket(addr);
    uint32_t woken = 0;
    pthread_mutex_lock(&b->lock);
    for (Waiter *w = b->head; w && woken < count; w = w->next) {
        if (w->addr != addr || w->woken) continue;
        w->woken = 1;
        woken++;
        pthread_cond_signal(&w->cond);
    }
    pthread_mutex_unlock(&b->lock);
    if (bus && addr == bus->cpu0_word && bus->wake_cpu0) bus->wake_cpu0(bus->arg);
    return woken;
}

void us_bus_stop(UsBus *bus) {
    __atomic_store_n(&bus->stopping, 1, __ATOMIC_SEQ_CST);
    pthread_once(&buckets_once, buckets_init);
    for (uint32_t i = 0; i < BUCKETS; i++) {
        pthread_mutex_lock(&buckets[i].lock);
        for (Waiter *w = buckets[i].head; w; w = w->next)
            if (w->bus == bus) pthread_cond_signal(&w->cond);
        pthread_mutex_unlock(&buckets[i].lock);
    }
}

/* ---- the atomic instructions ---- */
enum { A_NOTIFY = 0, A_WAIT32 = 1, A_WAIT64 = 2, A_FENCE = 3, A_LOAD = 0x10, A_STORE = 0x17, A_RMW = 0x1e, A_CMPXCHG = 0x48, A_END = 0x4f };
enum { R_ADD, R_SUB, R_AND, R_OR, R_XOR, R_XCHG };

/* Each family lists i32, i64, i32 8, i32 16, i64 8, i64 16, i64 32. */
static uint32_t op_bytes(uint32_t op) {
    static const uint8_t bytes[7] = {4, 8, 1, 2, 1, 2, 4};
    if (op == A_FENCE) return 1;
    if (op < A_LOAD) return op == A_WAIT64 ? 8 : 4;
    return bytes[(op - A_LOAD) % 7];
}
static int op_wide(uint32_t op) { return op >= A_LOAD && ((op - A_LOAD) % 7 == 1 || (op - A_LOAD) % 7 > 3); }
static int op_known(uint32_t op) { return op <= A_FENCE || (op >= A_LOAD && op < A_END); }

#define ATOMIC_CASES(T)                                                                                     \
    {                                                                                                       \
        T *p = (T *)(void *)(mem + ea), v = (T)args[2];                                                     \
        if (op < A_STORE) *result = __atomic_load_n(p, __ATOMIC_SEQ_CST);                                   \
        else if (op < A_RMW) __atomic_store_n(p, v, __ATOMIC_SEQ_CST);                                      \
        else if (op >= A_CMPXCHG) {                                                                         \
            T want = v;                                                                                     \
            if ((uint64_t)want != args[2]) want = __atomic_load_n(p, __ATOMIC_SEQ_CST);                     \
            else __atomic_compare_exchange_n(p, &want, (T)args[3], 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);  \
            *result = want;                                                                                 \
        } else                                                                                              \
            switch ((op - A_RMW) / 7) {                                                                     \
            case R_ADD: *result = __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); break;                        \
            case R_SUB: *result = __atomic_fetch_sub(p, v, __ATOMIC_SEQ_CST); break;                        \
            case R_AND: *result = __atomic_fetch_and(p, v, __ATOMIC_SEQ_CST); break;                        \
            case R_OR: *result = __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST); break;                          \
            case R_XOR: *result = __atomic_fetch_xor(p, v, __ATOMIC_SEQ_CST); break;                        \
            default: *result = __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);                                 \
            }                                                                                               \
        break;                                                                                              \
    }

uint32_t us_atomic_call(UsBus *bus, uint8_t *mem, uint64_t active, const uint64_t *args, uint64_t *result) {
    const uint32_t op = (uint32_t)args[0];
    const uint64_t ea = args[1];
    *result = 0;
    if (!op_known(op)) return 1;
    if (op == A_FENCE) { __atomic_thread_fence(__ATOMIC_SEQ_CST); return 0; }
    uint32_t n = op_bytes(op);
    if (ea > active || active - ea < n || ea % n) return 4; /* out of bounds; also for unaligned */
    if (op == A_NOTIFY) { *result = futex_notify(bus, mem + ea, (uint32_t)args[2]); return 0; }
    if (op <= A_WAIT64) { *result = futex_wait(bus, mem + ea, op == A_WAIT64, args[2], (int64_t)args[3]); return 0; }
    switch (n) {
    case 1: ATOMIC_CASES(uint8_t)
    case 2: ATOMIC_CASES(uint16_t)
    case 4: ATOMIC_CASES(uint32_t)
    default: ATOMIC_CASES(uint64_t)
    }
    return 0;
}

#if defined(__aarch64__)
uint32_t us_native_atomics(uint32_t *code, uint32_t at, const UsAtomics *atomics, const uint32_t *entries,
                           uint32_t trap_exit) {
#if defined(__linux__)
    if (!(getauxval(AT_HWCAP) & (1u << 8))) return 0; /* HWCAP_ATOMICS */
#endif
    const uint32_t start = at;
    for (uint32_t k = 0; k < atomics->count; k++) {
        uint32_t op = atomics->op[k], n = op_bytes(op), entry = at, unaligned = 0;
        if (op < A_FENCE) continue; /* waits and notifies stay host calls */
#define EMIT(w) (code[at++] = (w))
        if (op == A_FENCE) {
            EMIT(0xd5033bbf); /* dmb ish */
            EMIT(0xd65f03c0);
        } else {
            /* w0 address, then the operands, then the constant offset. x27 is the memory. An
             * address past the end faults in the guard region, as for a plain access. */
            uint32_t size = n == 8 ? 3 : n == 4 ? 2 : n - 1, kind = op < A_STORE ? 0 : op < A_CMPXCHG ? 1 : 2;
            uint32_t rmw = op >= A_RMW && op < A_CMPXCHG ? (op - A_RMW) / 7 : 99;
            EMIT(0x8b204370);                    /* add  x16, x27, w0, uxtw */
            EMIT(0x8b204210 | (kind + 1) << 16); /* add  x16, x16, wOff, uxtw */
            if (n > 1) {
                EMIT(0xf240021f | (size - 1) << 10); /* tst  x16, #n-1 */
                unaligned = at;
                EMIT(0);
            }
            if (op < A_STORE) EMIT(0x08dffc00 | size << 30 | 16u << 5);               /* ldar  x0, [x16] */
            else if (op < A_RMW) EMIT(0x089ffc00 | size << 30 | 16u << 5 | 1);        /* stlr  x1, [x16] */
            else if (rmw == R_XCHG) EMIT(0x38e08000 | size << 30 | 1u << 16 | 16u << 5); /* swpal x1, x0, [x16] */
            else if (rmw != 99) {
                static const uint32_t ops[] = {0, 0, 1, 3, 2}; /* ldadd, ldadd, ldclr, ldset, ldeor */
                if (rmw == R_SUB) EMIT(0xcb0103e1);            /* neg  x1, x1 */
                if (rmw == R_AND) EMIT(0xaa2103e1);            /* mvn  x1, x1 */
                EMIT(0x38e00000 | size << 30 | 1u << 16 | ops[rmw] << 12 | 16u << 5);
            } else {
                if (n < 4 || (n == 4 && op_wide(op))) {
                    /* An expected value wider than the cell never matches. */
                    EMIT(n == 1 ? 0xd3401c31 : n == 2 ? 0xd3403c31 : 0xd3407c31); /* ubfx x17, x1, #0, #bits */
                    EMIT(0xeb01023f);                                             /* cmp  x17, x1 */
                    EMIT(0x54000060);                                             /* b.eq over the load */
                    EMIT(0x08dffc00 | size << 30 | 16u << 5);
                    EMIT(0xd65f03c0);
                }
                EMIT(0x08e0fc00 | size << 30 | 1u << 16 | 16u << 5 | 2); /* casal x1, x2, [x16] */
                EMIT(0xaa0103e0);                                        /* mov  x0, x1 */
            }
            EMIT(0xd65f03c0);
            if (unaligned) {
                code[unaligned] = 0x54000001 | (at - unaligned) << 5; /* b.ne */
                EMIT(0x52800080);                                     /* mov  w0, #4 */
                code[at] = 0x14000000 | ((trap_exit - at) & 0x3ffffff);
                at++;
            }
        }
        code[entries[atomics->first + k]] = 0x14000000 | ((entry - entries[atomics->first + k]) & 0x3ffffff);
#undef EMIT
    }
    return at - start;
}
#endif

/* ---- reading and writing modules ---- */
typedef struct {
    const uint8_t *p, *end;
    int bad;
} In;

typedef struct {
    uint8_t *p;
    size_t n, cap;
    int bad;
} Out;

static uint64_t in_uleb(In *in) {
    uint64_t v = 0;
    for (unsigned s = 0; s < 64; s += 7) {
        if (in->p >= in->end) break;
        uint8_t b = *in->p++;
        v |= (uint64_t)(b & 127) << s;
        if (b < 128) return v;
    }
    in->bad = 1;
    return 0;
}

static int64_t in_sleb(In *in) {
    uint64_t v = 0;
    for (unsigned s = 0; s < 64; s += 7) {
        if (in->p >= in->end) break;
        uint8_t b = *in->p++;
        v |= (uint64_t)(b & 127) << s;
        if (b < 128) {
            if ((b & 64) && s + 7 < 64) v |= UINT64_MAX << (s + 7);
            return (int64_t)v;
        }
    }
    in->bad = 1;
    return 0;
}

static int64_t in_zig(In *in) {
    uint64_t v = in_uleb(in);
    return v & 1 ? -(int64_t)(v >> 1) - 1 : (int64_t)(v >> 1);
}

static const uint8_t *in_take(In *in, uint64_t n) {
    if (in->bad || n > (uint64_t)(in->end - in->p)) { in->bad = 1; return in->p; }
    in->p += n;
    return in->p - n;
}

static void out_bytes(Out *o, const void *p, size_t n) {
    if (o->bad) return;
    if (o->cap - o->n < n) {
        size_t cap = o->cap ? o->cap * 2 : 1 << 16;
        while (cap - o->n < n) cap *= 2;
        uint8_t *q = realloc(o->p, cap);
        if (!q) { o->bad = 1; return; }
        o->p = q;
        o->cap = cap;
    }
    if (n) memcpy(o->p + o->n, p, n);
    o->n += n;
}
static void out_byte(Out *o, uint32_t v) { uint8_t b = (uint8_t)v; out_bytes(o, &b, 1); }
static void out_uleb(Out *o, uint64_t v) {
    do {
        uint8_t b = v & 127;
        v >>= 7;
        out_byte(o, b | (v ? 128 : 0));
    } while (v);
}
static void out_sleb(Out *o, int64_t v) {
    for (;;) {
        uint8_t b = v & 127;
        v >>= 7;
        int last = (v == 0 && !(b & 64)) || (v == -1 && (b & 64));
        out_byte(o, b | (last ? 0 : 128));
        if (last) return;
    }
}

typedef enum { IMM_FUNC, IMM_GLOBAL, IMM_TYPE, IMM_BLOCK, IMM_CONST, IMM_OFFSET, IMM_ATOMIC } Imm;
/* `s` and `e` delimit the immediate; for IMM_ATOMIC the whole instruction, whose sub-opcode is
 * `sub` and whose constant offset is `v`. */
typedef void (*ImmFn)(void *ud, Imm kind, int64_t v, uint32_t sub, const uint8_t *s, const uint8_t *e);

/* Walk the instructions of one body and report each immediate that names something. */
static int walk_body(In *in, ImmFn fn, void *ud) {
    for (uint64_t n = in_uleb(in); n && !in->bad; n--) { in_uleb(in); in_take(in, 1); }
    while (in->p < in->end && !in->bad) {
        const uint8_t *start = in->p, *s = start + 1;
        uint32_t op = *in->p++;
        if (op <= 1 || op == 5 || op == 0x0b || op == 0x0f || op == 0x1a || op == 0x1b || (op >= 0x45 && op <= 0xc4) || op == 0xd1)
            continue;
        if (op >= 0x28 && op <= 0x3e) {
            if (in_uleb(in) & 64) return -1;
            s = in->p;
            uint64_t v = in_uleb(in);
            fn(ud, IMM_OFFSET, (int64_t)v, 0, s, in->p);
            continue;
        }
        switch (op) {
        case 0x02: case 0x03: case 0x04: {
            uint8_t b = s < in->end ? *s : 0;
            if (b == 0x40 || (b >= 0x6f && b <= 0x7f)) { in->p++; break; }
            int64_t v = in_sleb(in);
            fn(ud, IMM_BLOCK, v, 0, s, in->p);
            break;
        }
        case 0x0c: case 0x0d: case 0x20: case 0x21: case 0x22: case 0x25: case 0x26: case 0x3f: case 0x40:
            in_uleb(in);
            break;
        case 0x0e:
            for (uint64_t n = in_uleb(in) + 1; n && !in->bad; n--) in_uleb(in);
            break;
        case 0x10: case 0x12: case 0xd2: case 0x23: case 0x24: {
            uint64_t v = in_uleb(in);
            fn(ud, op == 0x23 || op == 0x24 ? IMM_GLOBAL : IMM_FUNC, (int64_t)v, 0, s, in->p);
            break;
        }
        case 0x11: case 0x13: {
            uint64_t v = in_uleb(in);
            fn(ud, IMM_TYPE, (int64_t)v, 0, s, in->p);
            in_uleb(in);
            break;
        }
        case 0x1c: in_take(in, in_uleb(in)); break;
        case 0x41: case 0x42: {
            int64_t v = in_sleb(in);
            fn(ud, IMM_CONST, v, 0, s, in->p);
            break;
        }
        case 0x43: in_take(in, 4); break;
        case 0x44: in_take(in, 8); break;
        case 0xd0: in_take(in, 1); break;
        case 0xfc: {
            uint64_t sub = in_uleb(in);
            if (sub <= 7) break;
            if (sub > 17) return -1;
            in_uleb(in);
            if (sub == 8 || sub == 10 || sub == 12 || sub == 14) in_uleb(in);
            break;
        }
        case 0xfe: {
            uint64_t sub = in_uleb(in), v = 0;
            if (!op_known((uint32_t)sub) || sub > 255) return -1;
            if (sub == A_FENCE) in_take(in, 1);
            else {
                if (in_uleb(in) & 64) return -1;
                s = in->p;
                v = in_uleb(in);
                fn(ud, IMM_OFFSET, (int64_t)v, 0, s, in->p);
            }
            fn(ud, IMM_ATOMIC, (int64_t)v, (uint32_t)sub, start, in->p);
            break;
        }
        default: return -1; /* the kernels use neither SIMD nor exceptions */
        }
    }
    return in->bad ? -1 : 0;
}

typedef struct {
    uint32_t id;
    const uint8_t *start, *payload, *end;
} Section;

static int next_section(In *in, Section *s) {
    if (in->p >= in->end) return 0;
    s->start = in->p;
    s->id = *in->p++;
    uint64_t n = in_uleb(in);
    s->payload = in_take(in, n);
    s->end = in->p;
    return in->bad ? -1 : 1;
}

static int is_named(const Section *s, const char *name, const uint8_t **data) {
    In in = {s->payload, s->end, 0};
    uint64_t n = in_uleb(&in);
    const uint8_t *p = in_take(&in, n);
    if (in.bad || n < strlen(name) || memcmp(p, name, strlen(name))) return 0;
    *data = in.p;
    return n == strlen(name) ? 2 : 1; /* the name, or a longer one that starts with it */
}

/* A body being rewritten: `last` is how far the original has been copied. */
typedef struct {
    Out body;
    const uint8_t *last;
    void *ud;
} Edit;

/* ---- unkernel.kernel.smp.kwpatch ("KWP1") ----
 * First renumber the functions, globals, types and data addresses in the base kernel's code to
 * the target's, then apply a byte difference. */
typedef struct {
    int64_t *funcs, *globals, *types, *data; /* data: start, end, delta */
    uint64_t nfuncs, nglobals, ntypes, ndata;
} Remap;

typedef struct {
    Edit e;
    const Remap *m;
} RemapEdit;

static int64_t map_index(const int64_t *t, uint64_t n, int64_t v) { return (uint64_t)v < n ? t[v] : v; }

static int64_t map_data(const Remap *m, int64_t v) {
    uint64_t lo = 0, hi = m->ndata;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        const int64_t *r = m->data + 3 * mid;
        if (v < r[0]) hi = mid;
        else if (v >= r[1]) lo = mid + 1;
        else return v + r[2];
    }
    return v;
}

static void remap_imm(void *ud, Imm kind, int64_t v, uint32_t sub, const uint8_t *s, const uint8_t *end) {
    RemapEdit *r = ud;
    int64_t to = v;
    (void)sub;
    switch (kind) {
    case IMM_FUNC: to = map_index(r->m->funcs, r->m->nfuncs, v); break;
    case IMM_GLOBAL: to = map_index(r->m->globals, r->m->nglobals, v); break;
    case IMM_TYPE: case IMM_BLOCK: to = map_index(r->m->types, r->m->ntypes, v); break;
    case IMM_OFFSET: to = map_data(r->m, v); break;
    case IMM_CONST: if (v > 0 && v <= 0xffffffff) to = map_data(r->m, v); break;
    default: return;
    }
    if (to == v) return;
    out_bytes(&r->e.body, r->e.last, (size_t)(s - r->e.last));
    if (kind == IMM_CONST || kind == IMM_BLOCK) out_sleb(&r->e.body, to);
    else out_uleb(&r->e.body, (uint64_t)to);
    r->e.last = end;
}

static int edit_code(const Section *code, Out *out, ImmFn fn, Edit *e) {
    In in = {code->payload, code->end, 0};
    uint64_t n = in_uleb(&in);
    Out sec = {0};
    out_uleb(&sec, n);
    for (; n && !in.bad; n--) {
        uint64_t size = in_uleb(&in);
        const uint8_t *p = in_take(&in, size);
        In body = {p, in.p, 0};
        e->body.n = 0;
        e->last = p;
        if (in.bad || walk_body(&body, fn, e->ud)) { in.bad = 1; break; }
        out_bytes(&e->body, e->last, (size_t)(body.end - e->last));
        out_uleb(&sec, e->body.n);
        out_bytes(&sec, e->body.p, e->body.n);
    }
    out_byte(out, 10);
    out_uleb(out, sec.n);
    out_bytes(out, sec.p, sec.n);
    int bad = in.bad || in.p != in.end || sec.bad || e->body.bad || out->bad;
    free(sec.p);
    return bad ? -1 : 0;
}

static int64_t *read_map(In *in, uint64_t *count) {
    uint64_t n = in_uleb(in);
    int64_t prev = -1, *m = n <= 1u << 20 ? malloc((n + 1) * sizeof *m) : NULL;
    if (!m) { in->bad = 1; return NULL; }
    for (uint64_t i = 0; i < n; i++) m[i] = prev = prev + 1 + in_zig(in);
    *count = n;
    return m;
}

static int apply_remap(const Out *base, const Remap *m, Out *out) {
    In in = {base->p, base->p + base->n, 0};
    Section s;
    int rc;
    out_bytes(out, in_take(&in, 8), 8);
    while ((rc = next_section(&in, &s)) > 0) {
        if (s.id != 10) { out_bytes(out, s.start, (size_t)(s.end - s.start)); continue; }
        RemapEdit r = {.m = m};
        r.e.ud = &r;
        int bad = edit_code(&s, out, remap_imm, &r.e);
        free(r.e.body.p);
        if (bad) return -1;
    }
    return rc || out->bad ? -1 : 0;
}

static int apply_diff(const Out *src, In *in, uint8_t *out, uint64_t size) {
    uint64_t n = in_uleb(in), adds = 0, copies = 0;
    if (in->bad || n > 1u << 24) return -1;
    int64_t *ctrl = malloc((n + 1) * 3 * sizeof *ctrl);
    if (!ctrl) return -1;
    for (uint64_t i = 0; i < n; i++) {
        ctrl[3 * i] = (int64_t)(in_uleb(in) & 0xffffffff);
        ctrl[3 * i + 1] = (int64_t)(in_uleb(in) & 0xffffffff);
        ctrl[3 * i + 2] = in_zig(in);
        adds += (uint64_t)ctrl[3 * i];
        copies += (uint64_t)ctrl[3 * i + 1];
    }
    int rc = -1;
    if (in->bad || copies > (uint64_t)(in->end - in->p)) goto out;
    const uint8_t *extra = in->end - copies, *literal = in->p;
    In diff = {in->p, extra, 0};
    uint64_t o = 0, d = 0, at = 0;
    int64_t from = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t add = (uint64_t)ctrl[3 * i], copy = (uint64_t)ctrl[3 * i + 1];
        if (from < 0 || add > size - o || copy > size - o - add || (uint64_t)from + add > src->n) goto out;
        memcpy(out + o, src->p + from, add);
        while (at < d + add) { /* runs of unchanged bytes, then of differences, across controls */
            if (diff.p == literal) {
                at += in_uleb(&diff);
                uint64_t len = in_uleb(&diff);
                if (diff.bad || at > adds || len > adds - at || len > (uint64_t)(diff.end - diff.p)) goto out;
                literal = diff.p + len;
            }
            while (at < d + add && diff.p < literal) {
                out[o + (at - d)] = (uint8_t)(out[o + (at - d)] + *diff.p++);
                at++;
            }
        }
        o += add;
        d += add;
        from += (int64_t)add;
        memcpy(out + o, extra, copy);
        o += copy;
        extra += copy;
        from += ctrl[3 * i + 2];
    }
    rc = o == size ? 0 : -1;
out:
    free(ctrl);
    return rc;
}

#define FAIL(...) do { snprintf(why, why_size, __VA_ARGS__); goto out; } while (0)

int us_smp_kernel(const uint8_t *bundle, size_t len, uint8_t **result, size_t *result_len,
                  void (*digest)(const void *, size_t, uint8_t[32]), char *why, size_t why_size) {
    In in = {bundle, bundle + len, 0};
    Section s;
    Out base = {0}, mapped = {0};
    Remap m = {0};
    const uint8_t *patch = NULL, *patch_end = NULL, *data;
    uint8_t *target = NULL, sum[32];
    int rc = -1, more;
    out_bytes(&base, in_take(&in, 8), 8);
    while ((more = next_section(&in, &s)) > 0) {
        if (!s.id && is_named(&s, "unkernel.kernel.smp.kwpatch", &data) == 2) { patch = data; patch_end = s.end; }
        else if (s.id || !is_named(&s, "unkernel.", &data)) out_bytes(&base, s.start, (size_t)(s.end - s.start));
    }
    if (more || base.bad) FAIL("damaged bundle");
    if (!patch) FAIL("the bundle does not carry one");
    In p = {patch, patch_end, 0};
    if (memcmp(in_take(&p, 4), "KWP1", 4) || p.bad) FAIL("unknown patch format");
    uint64_t flags = in_uleb(&p), base_len = in_uleb(&p), size = in_uleb(&p);
    const uint8_t *base_sum = in_take(&p, 32), *target_sum = in_take(&p, 32);
    if (p.bad || base_len != base.n || size > 1u << 28) FAIL("the patch is for another kernel");
    digest(base.p, base.n, sum);
    if (memcmp(sum, base_sum, 32)) FAIL("the patch is for another kernel");
    if (flags & 1) {
        m.funcs = read_map(&p, &m.nfuncs);
        m.globals = read_map(&p, &m.nglobals);
        m.types = read_map(&p, &m.ntypes);
        m.ndata = in_uleb(&p);
        if (p.bad || m.ndata > 1u << 20 || !(m.data = malloc((m.ndata + 1) * 3 * sizeof *m.data))) FAIL("damaged patch");
        int64_t at = 0;
        for (uint64_t i = 0; i < m.ndata; i++) {
            m.data[3 * i] = at += (int64_t)in_uleb(&p);
            m.data[3 * i + 1] = at += (int64_t)in_uleb(&p);
            m.data[3 * i + 2] = in_zig(&p);
        }
        if (p.bad || apply_remap(&base, &m, &mapped)) FAIL("damaged patch");
    }
    if (!(target = malloc(size + 1)) || apply_diff(flags & 1 ? &mapped : &base, &p, target, size)) FAIL("damaged patch");
    digest(target, size, sum);
    if (memcmp(sum, target_sum, 32)) FAIL("the patched kernel has the wrong digest");
    *result = target;
    *result_len = size;
    target = NULL;
    rc = 0;
out:
    free(m.funcs); free(m.globals); free(m.types); free(m.data);
    free(base.p); free(mapped.p); free(target);
    return rc;
}

/* ---- lowering ---- */
typedef struct {
    Edit e;
    UsAtomics *a;
    uint8_t slot[256]; /* opcode to function, plus one */
} LowerEdit;

static void lower_imm(void *ud, Imm kind, int64_t v, uint32_t sub, const uint8_t *s, const uint8_t *end) {
    LowerEdit *l = ud;
    if (kind != IMM_ATOMIC) return;
    if (!l->slot[sub]) {
        if (l->a->count == US_MAX_ATOMICS) { l->e.body.bad = 1; return; }
        l->a->op[l->a->count] = (uint8_t)sub;
        l->slot[sub] = (uint8_t)++l->a->count;
    }
    l->a->sites++;
    out_bytes(&l->e.body, l->e.last, (size_t)(s - l->e.last));
    if (sub != A_FENCE) {
        out_byte(&l->e.body, 0x41);
        out_sleb(&l->e.body, (int32_t)(uint32_t)v);
    }
    out_byte(&l->e.body, 0x10);
    out_uleb(&l->e.body, l->a->first + l->slot[sub] - 1u);
    l->e.last = end;
}

/* Parameters and result of the function for `op`; the last parameter is the constant offset. */
static void signature(uint32_t op, char params[6], char *result) {
    char t = op_wide(op) ? 0x7e : 0x7f;
    *result = 0x7f;
    if (op == A_FENCE) { params[0] = 0; *result = 0; return; }
    if (op == A_NOTIFY) strcpy(params, "\x7f\x7f\x7f");
    else if (op == A_WAIT32) strcpy(params, "\x7f\x7f\x7e\x7f");
    else if (op == A_WAIT64) strcpy(params, "\x7f\x7e\x7e\x7f");
    else {
        int operands = op < A_STORE ? 0 : op < A_CMPXCHG ? 1 : 2, n = 0;
        params[n++] = 0x7f;
        while (operands--) params[n++] = t;
        params[n++] = 0x7f;
        params[n] = 0;
        *result = op >= A_STORE && op < A_RMW ? 0 : t;
    }
}

static void widen(Out *o, char type, uint32_t local) {
    out_byte(o, 0x20);
    out_uleb(o, local);
    if (type == 0x7f) out_byte(o, 0xad); /* i64.extend_i32_u */
}

static void atomic_body(Out *o, uint32_t op, uint32_t import) {
    char params[6], result;
    signature(op, params, &result);
    uint32_t n = (uint32_t)strlen(params);
    Out b = {0};
    out_byte(&b, 0);
    out_byte(&b, 0x42);
    out_sleb(&b, op);
    if (n) {
        widen(&b, 0x7f, 0);
        widen(&b, 0x7f, n - 1);
        out_byte(&b, 0x7c); /* i64.add */
    } else
        out_bytes(&b, "\x42\x00", 2);
    for (uint32_t i = 1; i <= 2; i++) {
        if (i + 1 < n) widen(&b, params[i], i);
        else out_bytes(&b, "\x42\x00", 2);
    }
    out_byte(&b, 0x10);
    out_uleb(&b, import);
    if (!result) out_byte(&b, 0x1a);
    else if (result == 0x7f) out_byte(&b, 0xa7);
    out_byte(&b, 0x0b);
    out_uleb(o, b.n);
    out_bytes(o, b.p, b.n);
    o->bad |= b.bad;
    free(b.p);
}

int us_lower_atomics(uint8_t **module, size_t *len, UsAtomics *a, char *why, size_t why_size) {
    /* An import with the signature the functions need, of a device this host does not have. */
    static const char carrier[] = "wasm_driver_camera_frame";
    In in = {*module, *module + *len, 0};
    Section s, code = {0};
    Out out = {0}, body = {0}, bodies = {0}, sec = {0};
    LowerEdit l = {.a = a};
    uint32_t imports = 0, functions = 0, types = 0;
    int rc = -1, more;
    *a = (UsAtomics){.import = UINT32_MAX};
    l.e.ud = &l;
    in_take(&in, 8);
    while ((more = next_section(&in, &s)) > 0) {
        In p = {s.payload, s.end, 0};
        if (s.id == 1) types = (uint32_t)in_uleb(&p);
        if (s.id == 3) functions = (uint32_t)in_uleb(&p);
        if (s.id == 10) code = s;
        if (s.id != 2) continue;
        for (uint64_t n = in_uleb(&p); n && !p.bad; n--) {
            in_take(&p, in_uleb(&p));
            uint64_t k = in_uleb(&p);
            const uint8_t *name = in_take(&p, k), *kind = in_take(&p, 1);
            if (p.bad) break;
            if (*kind == 0) {
                if (k == sizeof carrier - 1 && !memcmp(name, carrier, k)) a->import = imports;
                imports++;
                in_uleb(&p);
            } else if (*kind == 2) {
                uint8_t *flags = *module + (p.p - *module);
                uint64_t f = in_uleb(&p);
                if (f & ~3ull) FAIL("a memory of an unknown kind");
                in_uleb(&p);
                if (f & 1) in_uleb(&p);
                *flags = (uint8_t)(f & 1); /* one machine's threads share it without the flag */
            } else
                FAIL("an unexpected import");
        }
        if (p.bad) FAIL("damaged import section");
    }
    if (more || !code.payload || a->import == UINT32_MAX) FAIL("not a kernel module");
    a->first = imports + functions;

    /* The calls are placed first: that finds which functions are needed. */
    if (edit_code(&code, &body, lower_imm, &l.e)) FAIL("unsupported instruction");
    for (uint32_t i = 0; i < a->count; i++) atomic_body(&bodies, a->op[i], a->import);

    in = (In){*module, *module + *len, 0};
    out_bytes(&out, in_take(&in, 8), 8);
    while (next_section(&in, &s) > 0) {
        In p = {s.payload, s.end, 0};
        if (!s.id) continue; /* names and tool notes */
        if ((s.id != 1 && s.id != 3 && s.id != 10) || !a->count) {
            out_bytes(&out, s.start, (size_t)(s.end - s.start));
            continue;
        }
        sec.n = 0;
        if (s.id == 10) { /* the rewritten section, with the new bodies at its end */
            In c = {body.p, body.p + body.n, 0};
            Section done;
            next_section(&c, &done);
            p = (In){done.payload, done.end, 0};
        }
        uint64_t n = in_uleb(&p);
        out_uleb(&sec, n + a->count);
        out_bytes(&sec, p.p, (size_t)(p.end - p.p));
        if (s.id == 10) out_bytes(&sec, bodies.p, bodies.n);
        for (uint32_t i = 0; i < a->count && s.id != 10; i++) {
            char params[6], result;
            if (s.id == 3) { out_uleb(&sec, types + i); continue; }
            signature(a->op[i], params, &result);
            out_byte(&sec, 0x60);
            out_uleb(&sec, strlen(params));
            out_bytes(&sec, params, strlen(params));
            out_uleb(&sec, result != 0);
            if (result) out_byte(&sec, (uint8_t)result);
        }
        out_byte(&out, s.id);
        out_uleb(&out, sec.n);
        out_bytes(&out, sec.p, sec.n);
    }
    if (out.bad || sec.bad) FAIL("out of memory");
    free(*module);
    *module = out.p;
    *len = out.n;
    out.p = NULL;
    rc = 0;
out:
    free(l.e.body.p);
    free(body.p);
    free(bodies.p);
    free(sec.p);
    free(out.p);
    return rc;
}
