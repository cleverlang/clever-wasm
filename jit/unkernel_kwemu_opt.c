/* The optimizing tier of the kwemu compiler, included by unkernel_kwemu_jit.c.
 *
 * The first tier (generate()) compiles a module in one pass, in well under a millisecond, and its
 * code runs at once. Helper threads then compile a copy of the same module here and replace it:
 *
 *   build      structured Wasm -> SSA, with folding and value numbering on the fly. Jumps to the
 *              head of kwemu's region loop go to the member itself; the epilogue is copied into
 *              every exit, where a register that did not change is not stored; the FP guards are
 *              replaced by the guest's own FP instruction (raise_fp())
 *   clean      redundant phis, dead code
 *   place      cold uses get their own copy of what they need, everything else moves to the
 *              cheapest block between its inputs and its uses
 *   select     shifted and extended operands, bit fields, compare chains, addressing modes
 *   allocate   spill until the pressure fits, then colour along the dominator tree
 *   write      hot blocks first
 *
 * The module is the only input: guest code and kernel data are never looked at. */

enum {
    O_FC = 0x100, O_FD = 0x200, O_FE = 0x400, /* prefixed Wasm opcodes: O_FD + sub */
    O_POISON = 0x500, O_CONST, O_VCONST, O_PARAM, O_PHI, O_CALL, O_RAW, O_HOST, O_NZCV, O_CCOF,
    O_FMOV, O_LOW64, O_LOW32, O_VIEW, O_STOREV, O_BACK /* a parameter, from its host address */,
    /* i32 opcodes; the i64 ones follow at + WIDE (arithmetic) and + CWIDE (comparisons) */
    EQZ = 0x45, EQ, NE, LT_S, LT_U, GT_S, GT_U, LE_S, LE_U, GE_S, GE_U, CWIDE = 11,
    CLZ = 0x67, CTZ, POPCNT, ADD, SUB, MUL, DIV_S, DIV_U, REM_S, REM_U, AND, OR, XOR, SHL, SHR_S, SHR_U, ROTL, ROTR,
    WIDE = 18, WRAP = 0xa7, SEXT = 0xac, ZEXT = 0xad,
    EXTRACT64 = O_FD + 0x1d, SPLAT64 = O_FD + 0x12, REPLACE64 = O_FD + 0x1e,

    MAX_NODES = 1 << 17, MAX_ARGS = 1 << 19, MAX_BB = 1 << 14, MAX_EDGES = 1 << 15, MAX_LABELS = 1 << 14,
    MAX_STATE = 1 << 22, HASH = 1 << 15, XSLOTS = 100, MAX_SLOTS = 1024, MAX_REGIONS = 64,
    STALE = 1u << 31 /* a register's memory is known, but a call may have written it since */
};

enum { NF_PIN = 1, NF_ROOT = 2, NF_LIVE = 4, NF_D = 8, NF_S = 16, NF_XLOAD = 32, NF_OFFSET = 64, NF_VAR = 128,
       NF_TIMED = 256 /* a step of a run that only takes time: see paced_run() */ };
enum { T_NONE, T_JUMP, T_BR, T_SWITCH, T_RET, T_TAIL, T_TRAP };

typedef struct {
    uint16_t op;
    uint8_t type, nin, form, absorb, f1;
    uint16_t flags;
    U in[4]; /* with NF_VAR: where the inputs are in args[], and how many */
    W imm, imm2, bits;
    U block, hnext, uses, count;
    int vreg;
    U local; /* 1 + the local whose value this is, as far as known */
} Node;

typedef struct {
    U from, to, state, next, value;
    uint8_t cold;
} Edge;

typedef struct {
    U term, cond, e[2], sw, nsw, nkase; /* cond: the condition, index or result */
    U preds, npred, first, last; /* edges in, in order; nodes [first, last) were made here */
    U idom, depth, phis, nphi;
    U order, norder, rpo, loop, start;
    uint8_t cold, tail, loopish, reach, cycles;
    float freq;
} BB;

typedef struct {
    U op, height, type, pend, last, bb, region;
    U otherwise, end, member; /* an if: its else edge + 1, its end; a member: where the loop ends */
} Label;

typedef struct {
    U local, nkase, kase[2 * MAX_CASES], before, state, loop_at;
} Region;

typedef struct {
    U user, slot, next;
} Use;

typedef struct {
    Compiler *c;
    Node *n;
    U nn, *args, nargs, nbb, nedge, nlabel, nstate, *state, nuse, nregion;
    BB *b;
    Edge *e;
    Label *l;
    Region *r;
    Use *use;
    U hash[HASH];
    U cur[MAX_LOCALS + XSLOTS + 1], width; /* locals, the known contents of x, the version of cpu */
    U block, version, lastpin, ctl[MAX_STACK], depth, stack[MAX_STACK], sp, cold, tail, dead;
    U noraise, raised, assume_cpu, calls, prologue, tail_at, chain_at, chain;
    uint16_t ncall[MAX_BODY + 2];
    U why; /* the line that gave up */
    /* allocation */
    U *order, norder, *rpo, nrpo, *node_of, nvreg, words;
    W *live, *work;
    uint8_t *reg, *spilled;
    float *cost;
    U *slot, *web, nslots;
    uint32_t *kills; /* by position in order[], then by block for the terminators */
    struct { U node; uint8_t reg, fresh; } *temps;
    U *temp_at, ntemps;
    uint32_t used[2];
    U save_area, *stubs, nstubs;
    struct { U at, bb; } *jumps;
    U njumps;
    U paced; /* the instruction behind a run that only takes time: see paced_run() */
    U leave_at, base_entry; /* where the shared return is, and the branch to the first tier's code */
    U tmp_first, tmp_n, block_start;
    U hx, hc; /* the host addresses of struct x and struct kw_cpu: always x29 and x30 */
    struct { U x, block; W k; } near[8];
    U nnear;
    struct { U at, code; } traps[4096];
    U ntraps, fast_at, hc_slot, hx_slot, extra;
    U *group, *member, *slot_of[2];
    float *len;
} Opt;

#define OCHECK(test)                                                                                    \
    do {                                                                                                \
        if (!(test)) {                                                                                  \
            o->why = __LINE__;                                                                          \
            longjmp(o->c->fail, 1);                                                                     \
        }                                                                                               \
    } while (0)

static U *inputs(Opt *o, U n, U *count) {
    Node *p = &o->n[n];
    if (p->flags & NF_VAR) {
        *count = p->in[1];
        return o->args + p->in[0];
    }
    *count = p->nin;
    return p->in;
}

/* ---- nodes: folding and value numbering ---- */

static U dominates(Opt *o, U a, U b) {
    while (o->b[b].depth > o->b[a].depth) b = o->b[b].idom;
    return a == b;
}

static U node(Opt *o, U op, U type, U flags) {
    OCHECK(o->nn < MAX_NODES - 1);
    U n = o->nn++;
    o->n[n] = (Node){.op = (uint16_t)op, .type = (uint8_t)type, .flags = (uint16_t)flags, .block = o->block,
                     .bits = type == I32 ? UINT32_MAX : UINT64_MAX, .vreg = -1};
    if (flags & NF_PIN) o->lastpin = n;
    return n;
}

/* A pure node: an equal one that dominates this place, or a new one. */
static U pure(Opt *o, Node k) {
    U h = k.op * 0x9e3779b1u;
    for (U i = 0; i < 4; i++) h = (h ^ k.in[i]) * 0x85ebca6bu, h ^= h >> 13;
    h = (h ^ (U)k.imm ^ (U)(k.imm >> 32) ^ (U)k.imm2 * 31 ^ (U)(k.imm2 >> 32)) * 0xc2b2ae35u;
    h = (h ^ h >> 16) % HASH;
    U tries = 0;
    for (U i = o->hash[h]; i && tries < 64; i = o->n[i].hnext, tries++) {
        Node *p = &o->n[i];
        if (p->op == k.op && p->type == k.type && p->imm == k.imm && (p->imm2 == k.imm2 || (k.op >= CLZ && k.op <= ROTR + WIDE)) && /* ENC() */
            (!memcmp(p->in, k.in, sizeof k.in) || (k.op == ADD + WIDE && p->in[0] == k.in[1] && p->in[1] == k.in[0])) &&
            dominates(o, p->block, o->block))
            return i;
    }
    OCHECK(o->nn < MAX_NODES - 1);
    U n = o->nn++;
    k.block = k.op == O_CONST || k.op == O_VCONST ? 1 : o->block;
    k.vreg = -1;
    k.hnext = o->hash[h];
    o->n[n] = k;
    o->hash[h] = n;
    return n;
}

static U cst(Opt *o, U type, W v) {
    if (type == I32) v = (U)v;
    return pure(o, (Node){.op = O_CONST, .type = (uint8_t)type, .imm = v, .bits = v});
}

static U vcst(Opt *o, W lo, W hi) {
    return pure(o, (Node){.op = O_VCONST, .type = V128, .imm = lo, .imm2 = hi, .flags = hi ? 0 : lo >> 32 ? NF_D : NF_D | NF_S});
}

static int is(Opt *o, U n, U op) {
    return o->n[n].op == op;
}

static int isk(Opt *o, U n) {
    return o->n[n].op == O_CONST;
}

static int isv(Opt *o, U n, W v) {
    return isk(o, n) && o->n[n].imm == v;
}

static W below(W v) { /* all bits up to the highest one of v */
    return v ? UINT64_MAX >> __builtin_clzll(v) : 0;
}

static int compares(U op) {
    return op >= EQZ && op <= 0x66;
}

static U plainop(Opt *o, U op, U type, U nin, U a, U b, U c, W imm, W bits) {
    return pure(o, (Node){.op = (uint16_t)op, .type = (uint8_t)type, .nin = (uint8_t)nin, .in = {a, b, c}, .imm = imm, .bits = bits});
}

static U bin(Opt *o, U k, U wide, U a, U b);
static U cmp(Opt *o, U k, U wide, U a, U b);
static U zext(Opt *o, U a);

static U wrap(Opt *o, U a) {
    Node *p = &o->n[a];
    if (p->op == O_CONST) return cst(o, I32, (U)p->imm);
    if (p->op == ZEXT || p->op == SEXT) return p->in[0];
    if (p->op == AND + WIDE && isk(o, p->in[1]) && (U)o->n[p->in[1]].imm == UINT32_MAX) return wrap(o, p->in[0]);
    if (p->op == 0xc4) return wrap(o, p->in[0]);
    if (!(U)p->bits) return cst(o, I32, 0);
    return plainop(o, WRAP, I32, 1, a, 0, 0, 0, p->bits & UINT32_MAX);
}

/* The low word of an i64, zero-extended, computed on words where that saves the extension. */
static U low32(Opt *o, U a) {
    Node p = o->n[a];
    if (!(p.bits >> 32)) return a;
    if ((p.op >= ADD + WIDE && p.op <= MUL + WIDE) || (p.op >= AND + WIDE && p.op <= XOR + WIDE))
        return zext(o, bin(o, p.op - WIDE, 0, wrap(o, p.in[0]), wrap(o, p.in[1])));
    if (p.op == SHL + WIDE && isk(o, p.in[1]) && o->n[p.in[1]].imm < 32)
        return zext(o, bin(o, SHL, 0, wrap(o, p.in[0]), cst(o, I32, o->n[p.in[1]].imm)));
    return zext(o, wrap(o, a));
}

static U zext(Opt *o, U a) {
    Node *p = &o->n[a];
    if (p->op == O_CONST) return cst(o, I64, p->imm);
    if (p->op == WRAP && !(o->n[p->in[0]].bits >> 32)) return p->in[0];
    if (p->op == WRAP) {
        Node q = o->n[p->in[0]];
        if ((q.op >= ADD + WIDE && q.op <= MUL + WIDE) || (q.op >= AND + WIDE && q.op <= XOR + WIDE)) return low32(o, p->in[0]);
    }
    return plainop(o, ZEXT, I64, 1, a, 0, 0, 0, p->bits);
}

/* y << 32 for an i32 y: how kwemu computes the flags of a 32-bit operation. */
static U high(Opt *o, U y) {
    if (isk(o, y)) return cst(o, I64, o->n[y].imm << 32);
    return plainop(o, SHL + WIDE, I64, 2, zext(o, y), cst(o, I64, 32), 0, 0, o->n[y].bits << 32);
}

static int ishigh(Opt *o, U a, U *y) {
    Node *p = &o->n[a];
    if (p->op == SHL + WIDE && isv(o, p->in[1], 32)) {
        *y = wrap(o, p->in[0]);
        return 1;
    }
    if (p->op == O_CONST && !(U)p->imm) {
        *y = cst(o, I32, p->imm >> 32);
        return 2;
    }
    return 0;
}

static U invert(U op) { /* the opposite integer comparison */
    static const uint8_t to[] = {0, NE, EQ, GE_S, GE_U, LE_S, LE_U, GT_S, GT_U, LT_S, LT_U};
    U wide = op >= EQZ + CWIDE;
    return to[op - EQZ - wide * CWIDE] + wide * CWIDE;
}

static int holds(U k, W a, W b, U wide) {
    int64_t s = wide ? (int64_t)a : (int32_t)a, t = wide ? (int64_t)b : (int32_t)b;
    switch (k) {
    case EQ: return a == b;
    case NE: return a != b;
    case LT_S: return s < t;
    case LT_U: return a < b;
    case GT_S: return s > t;
    case GT_U: return a > b;
    case LE_S: return s <= t;
    case LE_U: return a <= b;
    case GE_S: return s >= t;
    default: return a >= b;
    }
}

static U eqz(Opt *o, U wide, U a) {
    return cmp(o, EQ, wide, a, cst(o, wide ? I64 : I32, 0));
}

static int cheap(W v) { /* cmp and cmn have an immediate for it */
    return immediate(v) >= 0 || immediate(-v) >= 0;
}

/* kwemu compares a guest address with one constant after another: compare its distance to the first. */
static void nearby(Opt *o, U *a, U *b) {
    W v = o->n[*b].imm;
    if (cheap(v)) return;
    for (U i = 0; i < 8; i++) {
        W d = v - o->near[i].k;
        if (o->near[i].x != *a || !cheap(d) || !d || !dominates(o, o->near[i].block, o->block)) continue;
        *a = bin(o, SUB, 1, *a, cst(o, I64, o->near[i].k));
        *b = cst(o, I64, d);
        return;
    }
    o->near[o->nnear].x = *a;
    o->near[o->nnear].k = v;
    o->near[o->nnear].block = o->block;
    o->nnear = (o->nnear + 1) & 7;
}

static U cmp(Opt *o, U k, U wide, U a, U b) {
    static const uint8_t swap[] = {0, EQ, NE, GT_S, GT_U, LT_S, LT_U, GE_S, GE_U, LE_S, LE_U};
    U t = wide ? I64 : I32, x, y;
    for (;;) {
        Node *p = &o->n[a], *q = &o->n[b];
        if (p->op == O_CONST && q->op == O_CONST) return cst(o, I32, holds(k, p->imm, q->imm, wide));
        if (p->op == O_PARAM && p->imm == 1 && k == EQ && isv(o, b, 0)) return cst(o, I32, 0); /* see entry() */
        if (a == b) return cst(o, I32, k == EQ || k == NE ? k == EQ : k >= LE_S);
        if (p->op == O_CONST || (k <= NE && q->op != O_CONST && a > b)) {
            U z = a;
            a = b;
            b = z;
            k = swap[k - EQZ];
            continue;
        }
        if (wide) {
            int i = ishigh(o, a, &x), j = ishigh(o, b, &y);
            if (i && j && i + j < 4) return cmp(o, k, 0, x, y);
            if ((k <= NE || ((k - LT_S) & 1)) && p->op == ZEXT && (q->op == ZEXT || (q->op == O_CONST && !(q->imm >> 32))))
                return cmp(o, k, 0, wrap(o, a), wrap(o, b));
        }
        if (q->op == O_CONST && k <= NE) {
            W v = q->imm;
            if (v & ~p->bits) return cst(o, I32, k == NE);
            if (!v && compares(p->op)) { /* not, and not not */
                if (k == NE) return a;
                if (p->op < 0x5b) return plainop(o, invert(p->op), I32, 2, p->in[0], p->in[1], 0, 0, 1);
            }
            if (v == 1 && p->bits == 1) {
                k = k == EQ ? NE : EQ;
                b = cst(o, t, 0);
                continue;
            }
            U kind = p->op - (wide ? WIDE : 0);
            if (kind == ADD && isk(o, p->in[1]) && !(p->flags & NF_TIMED)) {
                b = cst(o, t, v - o->n[p->in[1]].imm);
                a = p->in[0];
                continue;
            }
            if (!v && (kind == SUB || kind == XOR)) {
                a = p->in[0];
                b = p->in[1];
                continue;
            }
        }
        if (q->op == O_CONST && k == LT_U && q->imm == 1) {
            k = EQ;
            b = cst(o, t, 0);
            continue;
        }
        break;
    }
    if (wide && k <= NE && isk(o, b)) nearby(o, &a, &b);
    return plainop(o, k + (wide ? CWIDE : 0), I32, 2, a, b, 0, 0, 1);
}

static W arithmetic(U k, U wide, W a, W b) {
    U n = wide ? 64 : 32, s = (U)b & (n - 1);
    W r = 0;
    switch (k) {
    case ADD: r = a + b; break;
    case SUB: r = a - b; break;
    case MUL: r = a * b; break;
    case AND: r = a & b; break;
    case OR: r = a | b; break;
    case XOR: r = a ^ b; break;
    case SHL: r = a << s; break;
    case SHR_U: r = a >> s; break;
    case SHR_S: r = wide ? (W)((int64_t)a >> s) : (U)((int32_t)a >> s); break;
    case ROTL: r = s ? a << s | a >> (n - s) : a; break;
    default: r = s ? a >> s | a << (n - s) : a; break;
    }
    return wide ? r : (U)r;
}

static U flags_of(Opt *o, U kind, U wide, U a, U b) {
    return pure(o, (Node){.op = O_NZCV, .type = I64, .nin = 2, .in = {a, b}, .imm = kind | wide << 4, .bits = 0xf0000000});
}

/* kwemu packs N, Z, C and V into a word with about fifteen operations. Find them again:
 * kind 0 is a - b, 1 a + b, 2 the N and Z of a, 3 a float comparison. Every candidate is built anew and must
 * come out as the very same nodes. */
static U flags(Opt *o, U a, U b) {
    Node *p = &o->n[a], *q = &o->n[b];
    U x, y;
#define SHIFTED(node, by) (is(o, node, SHL + WIDE) && isv(o, o->n[node].in[1], by))
    if (q->op == O_CONST && q->imm == 1u << 29 && p->op == O_NZCV && (p->imm & 15) == 2)
        return flags_of(o, 0, p->imm >> 4 & 1, p->in[0], cst(o, p->imm >> 4 & 1 ? I64 : I32, 0));
    for (U i = 0; i < 2; i++) { /* N | Z */
        U z = i ? a : b, n = i ? b : a;
        if (!SHIFTED(z, 30) || !is(o, o->n[z].in[0], ZEXT)) continue;
        Node e = o->n[o->n[o->n[z].in[0]].in[0]];
        U wide = e.op == EQ + CWIDE;
        if (!wide && e.op != EQ) continue;
        U r = isv(o, e.in[1], 0) ? e.in[0]
              : isk(o, e.in[1])  ? bin(o, ADD, wide, e.in[0], cst(o, wide ? I64 : I32, -o->n[e.in[1]].imm))
                                 : bin(o, SUB, wide, e.in[0], e.in[1]);
        for (U j = 0; j < 2; j++) {
            U want = bin(o, AND, 1, bin(o, SHR_U, 1, wide ? r : high(o, r), cst(o, I64, 32)), cst(o, I64, 1u << 31));
            if (want == n) return flags_of(o, 2, wide, r, r);
            if (isk(o, e.in[1]) || isv(o, e.in[1], 0)) break;
            r = bin(o, SUB, wide, e.in[1], e.in[0]);
        }
    }
    for (U i = 0; i < 2; i++) { /* (N | Z | C) | V */
        U v = i ? a : b, m = i ? b : a;
        if (!SHIFTED(v, 28) || !is(o, m, OR + WIDE)) continue;
        for (U j = 0; j < 2; j++) {
            U nz = o->n[m].in[j], cc = o->n[m].in[!j];
            if (!is(o, nz, O_NZCV) || (o->n[nz].imm & 15) != 2 || !SHIFTED(cc, 29) || !is(o, o->n[cc].in[0], ZEXT)) continue;
            U wide = o->n[nz].imm >> 4 & 1, r = o->n[nz].in[0];
            Node e = o->n[o->n[o->n[cc].in[0]].in[0]];
            U cw = wide ? CWIDE : 0;
#define FULL(n) (wide ? (n) : high(o, n))
#define TOP(n) bin(o, SHL, 1, bin(o, SHR_U, 1, n, cst(o, I64, 63)), cst(o, I64, 28))
            for (U s = 0; s < 2; s++) {
                U ge = s ? LE_U : GE_U, lt = s ? GT_U : LT_U, l = e.in[s], h = e.in[!s];
                if (e.op == ge + cw) { /* C: l >= h */
                    x = FULL(l);
                    y = FULL(h);
                    if (r != bin(o, SUB, wide, l, h)) continue;
                    U n = bin(o, XOR, 1, x, FULL(r)), w = isk(o, y) ? (o->n[y].imm >> 63 ? bin(o, XOR, 1, x, cst(o, I64, UINT64_MAX)) : x)
                                                                  : bin(o, XOR, 1, x, y);
                    if (v == TOP(bin(o, AND, 1, w, n)) || (isk(o, y) && v == TOP(bin(o, AND, 1, bin(o, XOR, 1, x, y), n))))
                        return flags_of(o, 0, wide, l, h);
                } else if (e.op == lt + cw && l == r && is(o, r, ADD + (wide ? WIDE : 0))) { /* C: r < h */
                    U other = o->n[r].in[0] == h ? o->n[r].in[1] : o->n[r].in[0];
                    if (o->n[r].in[0] != h && o->n[r].in[1] != h) continue;
                    x = FULL(h);
                    y = FULL(other);
                    U n = bin(o, XOR, 1, x, FULL(r)),
                      w = isk(o, y) ? (o->n[y].imm >> 63 ? bin(o, XOR, 1, FULL(r), cst(o, I64, UINT64_MAX)) : FULL(r))
                                    : bin(o, XOR, 1, y, FULL(r));
                    if (v == TOP(bin(o, AND, 1, n, w)) || (isk(o, y) && v == TOP(bin(o, AND, 1, n, bin(o, XOR, 1, y, FULL(r))))))
                        return flags_of(o, 1, wide, h, other);
                }
            }
        }
    }
    return 0;
}

/* Condition cc (an A64 code) of an NZCV word. */
static U condition_of(Opt *o, U nz, U cc) {
    Node p = o->n[nz];
    if (p.op == O_NZCV) {
        U kind = p.imm & 15, wide = p.imm >> 4 & 1, a = p.in[0], b = p.in[1], zero = cst(o, wide ? I64 : I32, 0);
        static const uint8_t sub[] = {EQ, NE, GE_U, LT_U, 0, 0, 0, 0, GT_U, LE_U, GE_S, LT_S, GT_S, LE_S};
        static const uint8_t logic[] = {EQ, NE, 0, 0, LT_S, GE_S, 0, 0, 0, 0, GE_S, LT_S, GT_S, LE_S};
        if (kind == 0 && sub[cc]) return cmp(o, sub[cc], wide, a, b);
        if (kind == 0 && (cc == 4 || cc == 5)) return cmp(o, cc == 4 ? LT_S : GE_S, wide, bin(o, SUB, wide, a, b), zero);
        if (kind == 1 && cc < 2) return cmp(o, cc ? NE : EQ, wide, bin(o, ADD, wide, a, b), zero);
        if (kind == 2 && logic[cc]) return cmp(o, logic[cc], wide, a, zero);
        static const uint8_t ordered[] = {0x5b, 0x5c, 0x60, 0x5d, 0x5d, 0x60, 0, 0, 0x5e, 0x5f, 0x60, 0x5d, 0x5e, 0x5f}; /* never a NaN */
        if (kind == 3 && ordered[cc])
            return pure(o, (Node){.op = (uint16_t)(ordered[cc] + (wide ? 6 : 0)), .type = I32, .nin = 2, .in = {a, b}, .bits = 1});
    }
    return pure(o, (Node){.op = O_CCOF, .type = I32, .nin = 1, .in = {nz}, .imm = cc, .bits = 1});
}

static U bin(Opt *o, U k, U wide, U a, U b) {
    U t = wide ? I64 : I32, size = wide ? 64 : 32, x, y;
    W all = wide ? UINT64_MAX : UINT32_MAX;
    int commutes = k == ADD || k == MUL || (k >= AND && k <= XOR);
    if (isk(o, a) && isk(o, b) && (k < DIV_S || k > REM_U)) return cst(o, t, arithmetic(k, wide, o->n[a].imm, o->n[b].imm));
    if (commutes && (isk(o, a) || (!isk(o, b) && a > b))) {
        U z = a;
        a = b;
        b = z;
    }
    Node p = o->n[a], q = o->n[b];
    W v = q.op == O_CONST ? q.imm : 0, bits = all;
    int kb = q.op == O_CONST;
    U w = wide ? WIDE : 0;
    if (k >= SHL && kb) {
        v &= size - 1;
        if (!v) return a;
        b = cst(o, t, v);
    }
    if (k == SUB && kb) {
        k = ADD;
        v = wide ? -v : (U)-v;
        b = cst(o, t, v);
        q = o->n[b];
    }
    if (wide && (k == ADD || k == SUB || (k >= AND && k <= XOR))) {
        int i = ishigh(o, a, &x), j = ishigh(o, b, &y);
        if (i && j && i + j < 4 && !(k == AND && j == 2)) return high(o, bin(o, k, 0, x, y));
    }
    switch (k) {
    case ADD:
        if (kb && !v) return a;
        if (kb && p.op == ADD + w && isk(o, p.in[1]) && !o->paced && !(p.flags & NF_TIMED)) return bin(o, ADD, wide, p.in[0], cst(o, t, o->n[p.in[1]].imm + v));
        if (!((p.bits + q.bits) & ~all) && p.bits + q.bits >= p.bits) bits = below(p.bits + q.bits);
        break;
    case SUB:
        if (a == b) return cst(o, t, 0);
        break;
    case MUL:
        if (kb && !v) return b;
        if (kb && !(v & (v - 1))) return bin(o, SHL, wide, a, cst(o, t, __builtin_ctzll(v)));
        break;
    case AND:
        if (a == b) return a;
        if (!(p.bits & q.bits)) return cst(o, t, 0);
        if (kb) {
            if (!(p.bits & ~v)) return a;
            if (wide && v == UINT32_MAX) return low32(o, a);
            if (p.op == AND + w && isk(o, p.in[1])) return bin(o, AND, wide, p.in[0], cst(o, t, v & o->n[p.in[1]].imm));
            U low = __builtin_ctzll(v);
            if (p.op == SHR_U + w && low && isk(o, p.in[1]) && !((v >> low) & ((v >> low) + 1)) && o->n[p.in[1]].imm + low < size)
                return bin(o, SHL, wide,
                           bin(o, AND, wide, bin(o, SHR_U, wide, p.in[0], cst(o, t, o->n[p.in[1]].imm + low)), cst(o, t, v >> low)),
                           cst(o, t, low));
            /* a condition looked up in a mask by NZCV >> 28 */
            if (!wide && v == 1 && p.op == WRAP && is(o, p.in[0], SHR_U + WIDE)) {
                Node s = o->n[p.in[0]];
                if (isk(o, s.in[0]) && is(o, s.in[1], SHR_U + WIDE) && isv(o, o->n[s.in[1]].in[1], 28)) {
                    U m = (U)o->n[s.in[0]].imm, nz = o->n[s.in[1]].in[0];
                    for (U cc = 0; cc < 14 && !(o->n[nz].bits & ~0xf0000000ull); cc++) {
                        U want = 0;
                        for (U f = 0; f < 16; f++) {
                            U N = f >> 3, Z = f >> 2 & 1, C = f >> 1 & 1, V = f & 1, yes = 0;
                            switch (cc >> 1) {
                            case 0: yes = Z; break;
                            case 1: yes = C; break;
                            case 2: yes = N; break;
                            case 3: yes = V; break;
                            case 4: yes = C && !Z; break;
                            case 5: yes = N == V; break;
                            default: yes = N == V && !Z;
                            }
                            want |= (yes ^ (cc & 1)) << f;
                        }
                        if (want == m) return condition_of(o, nz, cc);
                    }
                }
            }
        }
        bits = p.bits & q.bits;
        break;
    case OR:
    case XOR:
        if (kb && !v) return a;
        if (a == b) return k == OR ? a : cst(o, t, 0);
        if (k == OR && kb && v == all) return b;
        if (k == OR && wide && (x = flags(o, a, b))) return x;
        if (kb && k == XOR && p.op == XOR + w && isk(o, p.in[1])) return bin(o, XOR, wide, p.in[0], cst(o, t, v ^ o->n[p.in[1]].imm));
        if (kb && k == XOR && v == 1 && compares(p.op) && p.op < 0x5b)
            return plainop(o, invert(p.op), I32, 2, p.in[0], p.in[1], 0, 0, 1);
        bits = p.bits | q.bits;
        break;
    case SHL:
        if (!kb) break;
        if (wide && v == 32) return high(o, wrap(o, a));
        if (p.op == SHL + w && isk(o, p.in[1]))
            return o->n[p.in[1]].imm + v >= size ? cst(o, t, 0) : bin(o, SHL, wide, p.in[0], cst(o, t, o->n[p.in[1]].imm + v));
        bits = p.bits << v & all;
        break;
    case SHR_U:
    case SHR_S:
        if (!kb) {
            if (k == SHR_U) bits = below(p.bits);
            break;
        }
        if (wide && v >= 32 && ishigh(o, a, &x) == 1) {
            x = bin(o, k, 0, x, cst(o, I32, v - 32));
            return k == SHR_U ? zext(o, x) : plainop(o, SEXT, I64, 1, x, 0, 0, 0, UINT64_MAX);
        }
        if (k == SHR_S && !(p.bits >> (size - 1))) k = SHR_U;
        if (k == SHR_S) break;
        if (!(p.bits >> v)) return cst(o, t, 0);
        if (wide && p.op == ZEXT && v < 32) return zext(o, bin(o, SHR_U, 0, p.in[0], cst(o, I32, v)));
        if (p.op == SHR_U + w && isk(o, p.in[1])) {
            W sum = o->n[p.in[1]].imm + v;
            return sum >= size ? cst(o, t, 0) : bin(o, SHR_U, wide, p.in[0], cst(o, t, sum));
        }
        bits = p.bits >> v;
        break;
    case ROTL:
        if (kb) return bin(o, ROTR, wide, a, cst(o, t, size - v));
        break;
    default:
        break;
    }
    if (k >= DIV_S && k <= REM_U) { /* may trap: stays where it is */
        U n = node(o, k + w, t, NF_PIN | (kb && v && v != all ? 0 : NF_ROOT));
        o->n[n].nin = 2;
        o->n[n].in[0] = a;
        o->n[n].in[1] = b;
        return n;
    }
    a = plainop(o, k + w, t, 2, a, b, 0, 0, bits);
    if (o->paced && k == ADD && kb) o->n[a].flags |= NF_TIMED;
    return a;
}

static U extend(Opt *o, U op, U a) {
    static const uint8_t from[] = {8, 16, 8, 16, 32};
    U n = op == SEXT ? 32 : from[op - 0xc0], t = op == 0xc0 || op == 0xc1 ? I32 : I64;
    if (isk(o, a)) return cst(o, t, (W)((int64_t)(o->n[a].imm << (64 - n)) >> (64 - n)));
    if (!(o->n[a].bits >> (n - 1))) return op == SEXT ? zext(o, a) : a;
    if (op == 0xc4) return extend(o, SEXT, wrap(o, a));
    return plainop(o, op, t, 1, a, 0, 0, 0, t == I32 ? UINT32_MAX : UINT64_MAX);
}

static U choose(Opt *o, U a, U b, U c) {
    U t = a == 1 ? o->n[b].type : o->n[a].type;
    for (;;) {
        Node *p = &o->n[c];
        if (p->op == O_CONST) return p->imm ? a : b;
        if (a == b) return a;
        if (p->op == EQ && isv(o, p->in[1], 0)) {
            U z = a;
            a = b;
            b = z;
            c = p->in[0];
        } else if (p->op == NE && isv(o, p->in[1], 0))
            c = p->in[0];
        else
            break;
    }
    /* FCMP: N if less, Z and C if equal, C if greater */
    if (t == I64 && (o->n[c].op == 0x5d || o->n[c].op == 0x63) && isv(o, a, 1u << 31) && is(o, b, 27) && isv(o, o->n[b].in[0], 3u << 29) &&
        isv(o, o->n[b].in[1], 1u << 29) && is(o, o->n[b].in[2], o->n[c].op - 2) && !memcmp(o->n[o->n[b].in[2]].in, o->n[c].in, sizeof(U[2])))
        return flags_of(o, 3, o->n[c].op == 0x63, o->n[c].in[0], o->n[c].in[1]);
    if (o->n[c].bits == 1 && (t == I32 || t == I64)) {
        if (isv(o, a, 1) && isv(o, b, 0)) return t == I64 ? zext(o, c) : c;
        if (isv(o, a, 0) && isv(o, b, 1)) return t == I64 ? zext(o, eqz(o, 0, c)) : eqz(o, 0, c);
    }
    return plainop(o, 27, t, 3, a, b, c, 0, t == I32 || t == I64 ? o->n[a].bits | o->n[b].bits : UINT64_MAX);
}

/* ---- vectors and floats: scalars live in lane 0 ---- */

/* The vector whose low lane is this i64 or i32, if it came from one. */
static U lane0(Opt *o, U a) {
    Node *p = &o->n[a];
    if (p->op == WRAP) p = &o->n[p->in[0]];
    return p->op == EXTRACT64 && !p->imm ? p->in[0] : 0;
}

static U one(Opt *o, U op, U type, U a, U flags) {
    return pure(o, (Node){.op = (uint16_t)op, .type = (uint8_t)type, .nin = 1, .in = {a}, .flags = (uint8_t)flags,
                          .bits = type == I32 ? UINT32_MAX : UINT64_MAX});
}

static U low_lane(Opt *o, U v, U single) {
    Node *p = &o->n[v];
    if (p->flags & (single ? NF_S : NF_D)) return v;
    if (p->op == O_LOW64 && single) v = p->in[0];
    return one(o, single ? O_LOW32 : O_LOW64, V128, v, single ? NF_D | NF_S : NF_D);
}

/* A D register written from an i64: the rest of the vector is zero. */
static U from_gpr(Opt *o, U a) {
    U v;
    Node p = o->n[a];
    if (p.op == O_CONST) return vcst(o, p.imm, 0);
    if ((v = lane0(o, a)) && p.type == I64) return low_lane(o, v, 0);
    if (p.op == ZEXT && (v = lane0(o, p.in[0]))) return low_lane(o, v, 1);
    if (p.op == 0xbd) return low_lane(o, p.in[0], 0);
    if (p.op == ZEXT && is(o, p.in[0], 0xbc)) return low_lane(o, o->n[p.in[0]].in[0], 1);
    if (o->lastpin == a && (p.op == 0x29 || p.op == 0x35)) { /* load into the register at once */
        U n = node(o, p.op == 0x29 ? O_FD + 0x5d : O_FD + 0x5c, V128, NF_PIN | (p.flags & NF_XLOAD) | NF_D | (p.op == 0x29 ? 0 : NF_S));
        o->n[n].nin = 1;
        o->n[n].in[0] = p.in[0];
        o->n[n].imm = p.imm;
        return n;
    }
    return one(o, O_FMOV, V128, a, p.bits >> 32 ? NF_D : NF_D | NF_S);
}

static U extract64(Opt *o, U v, U lane) {
    Node p = o->n[v];
    if (p.op == O_VCONST) return cst(o, I64, lane ? p.imm2 : p.imm);
    if (lane && p.flags & NF_D) return cst(o, I64, 0);
    if (!lane) {
        if (p.op == O_FMOV || p.op == SPLAT64) return p.in[0];
        if (p.op == O_LOW64 && o->n[p.in[0]].type == V128) return extract64(o, p.in[0], 0);
        if (p.op == O_LOW32 && o->n[p.in[0]].type == V128) return low32(o, extract64(o, p.in[0], 0));
    }
    return pure(o, (Node){.op = EXTRACT64, .type = I64, .nin = 1, .in = {v}, .imm = lane,
                          .bits = p.flags & NF_S ? UINT32_MAX : UINT64_MAX});
}

/* ---- build: Wasm -> SSA ---- */

/* The registers of struct x that the module keeps in locals, as extra state: which node its
 * memory holds. 8-byte cells, pc, NZCV, FPCR, FPSR, then the vectors (whole, or the low half). */
enum { X_PC = 32, X_NZCV, X_FPCR, X_FPSR, X_V, X_D = X_V + 32, FPSR_OFF = 272, FPCR_OFF = 268 };

static int xslot(U off, U size) {
    if (off < 256 && size == 8 && !(off & 7)) return (int)off / 8;
    if (off == 256 && size == 8) return X_PC;
    if (size == 4 && off >= 264 && off <= 272 && !(off & 3)) return X_NZCV + (int)(off - 264) / 4;
    if (off >= 288 && off < 800 && !(off & 15) && (size == 16 || size == 8)) return (size == 16 ? X_V : X_D) + (int)(off - 288) / 16;
    return -1;
}

static void xwrote(Opt *o, U off, U size, U value) {
    U *x = o->cur + o->c->nlocal;
    int i = xslot(off, size);
    if (i < 0 || i >= X_V) { /* a vector, or something unusual: drop what overlaps */
        for (U r = 0; r < 32; r++)
            if (off < 288 + 16 * r + 16 && off + size > 288 + 16 * r) x[X_V + r] = x[X_D + r] = 0;
        if (off < 288)
            for (U r = 0; r < X_V; r++) x[r] = 0;
    }
    if (i >= 0) x[i] = value;
}

static U pop1(Opt *o) {
    OCHECK(o->sp);
    return o->stack[--o->sp];
}

static void push1(Opt *o, U n) {
    OCHECK(o->sp < MAX_STACK);
    o->stack[o->sp++] = n;
}

static U new_block(Opt *o) {
    OCHECK(o->nbb < MAX_BB);
    U b = o->nbb++;
    o->b[b] = (BB){.first = o->nn, .last = o->nn, .cold = (uint8_t)o->cold, .tail = (uint8_t)o->tail};
    return b;
}

static void close_block(Opt *o, U term) {
    BB *b = &o->b[o->block];
    b->last = o->nn;
    b->term = term;
}

static U save_state(Opt *o) {
    OCHECK(o->nstate + o->width <= MAX_STATE);
    U at = o->nstate;
    memcpy(o->state + at, o->cur, o->width * sizeof(U));
    o->nstate += o->width;
    return at;
}

static U new_edge(Opt *o, U state, U cold) {
    OCHECK(o->nedge < MAX_EDGES);
    U e = o->nedge++;
    o->e[e] = (Edge){.from = o->block, .state = state, .cold = (uint8_t)(cold || o->b[o->block].cold)};
    return e;
}

static void attach(Opt *o, U e, U bb) {
    BB *b = &o->b[bb];
    Edge *p = &o->e[e];
    p->to = bb;
    p->next = 0;
    if (!b->preds)
        b->preds = e;
    else {
        U at = b->preds;
        while (o->e[at].next) at = o->e[at].next;
        o->e[at].next = e;
    }
    b->npred++;
}

static void append(Opt *o, U *head, U *last, U e) {
    if (!*head)
        *head = e;
    else
        o->e[*last].next = e;
    o->e[e].next = 0;
    *last = e;
}

/* Go on in a new block behind one edge, with the current state. */
static void follow(Opt *o, U e, U cold) {
    U from = o->e[e].from, was = o->cold;
    o->cold = cold || o->e[e].cold;
    U b = new_block(o);
    o->cold = was;
    o->b[b].idom = from;
    o->b[b].depth = o->b[from].depth + 1;
    attach(o, e, b);
    o->block = b;
    o->lastpin = 0;
    o->dead = 0;
}

static U phi_node(Opt *o, U type) {
    U n = node(o, O_PHI, type, NF_VAR);
    return n;
}

/* A value that arrives as a, b, ... over the edges from `head`: the same one, or a phi. */
static U join_value(Opt *o, U head, U count, U index, U is_value, U soft) {
    U first = 0, same = 1, stale = 0;
    for (U e = head; e; e = o->e[e].next) {
        U v = is_value ? o->e[e].value : o->state[o->e[e].state + index];
        if (soft) stale |= v & STALE, v &= ~STALE;
        if (!first) first = v;
        same &= v == first;
        if (!soft && v == 1) return 1; /* poison */
        if (!v) return 0;
    }
    if (same) return first | stale;
    if (soft) return 0;
    OCHECK(o->nargs + count <= MAX_ARGS);
    U n = phi_node(o, o->n[first].type), at = o->nargs;
    if (!is_value && index < o->c->nlocal) o->n[n].local = index + 1;
    W bits = 0;
    for (U e = head; e; e = o->e[e].next) {
        U v = is_value ? o->e[e].value : o->state[o->e[e].state + index];
        o->args[o->nargs++] = v;
        bits |= o->n[v].bits;
    }
    o->n[n].in[0] = at;
    o->n[n].in[1] = count;
    o->n[n].bits = bits;
    return n;
}

/* Start the block where these edges meet. With `changed`, more edges follow later (a loop):
 * every local in that set becomes a phi whose inputs are collected at the end. */
static U join(Opt *o, U head, U type, const W *changed, U before, U src) {
    U count = 0, cold = head != 0, idom = 0;
    for (U e = head; e; e = o->e[e].next) {
        count++;
        cold &= o->e[e].cold;
        U f = o->e[e].from;
        if (!idom)
            idom = f;
        else
            while (idom != f) {
                if (o->b[idom].depth < o->b[f].depth) f = o->b[f].idom;
                else idom = o->b[idom].idom;
            }
    }
    if (before) idom = before;
    OCHECK(idom);
    U was = o->cold;
    o->cold = cold;
    U b = new_block(o);
    o->cold = was;
    o->b[b].idom = idom;
    o->b[b].depth = o->b[idom].depth + 1;
    o->block = b;
    o->lastpin = 0;
    o->dead = 0;
    U nl = o->c->nlocal;
    if (changed) {
        memmove(o->cur, o->state + src, o->width * sizeof(U));
        o->b[b].loopish = 1;
        o->b[b].phis = o->nn;
        for (U i = 0; i < nl; i++)
            if (changed[i / 64] >> (i % 64) & 1) {
                U n = phi_node(o, o->c->local[i].type);
                o->n[n].imm = i;
                o->n[n].local = i + 1;
                o->cur[i] = n;
            }
        o->b[b].nphi = o->nn - o->b[b].phis;
        for (U i = 0; i < XSLOTS; i++) {
            U at = nl + i;
            if (changed[at / 64] >> (at % 64) & 1) o->cur[at] = 0;
            else if (count) o->cur[at] = join_value(o, head, count, at, 0, 1);
        }
        U at = o->width - 1;
        if (changed[at / 64] >> (at % 64) & 1) o->cur[at] = ++o->version;
        else if (count) {
            U v = join_value(o, head, count, at, 0, 1);
            o->cur[at] = v ? v : ++o->version;
        }
        if (count) /* locals that the loop leaves alone are the same on every way in */
            for (U i = 0; i < nl; i++)
                if (!(changed[i / 64] >> (i % 64) & 1)) {
                    U v = join_value(o, head, count, i, 0, 0);
                    OCHECK(v == o->cur[i]);
                }
    } else {
        for (U i = 0; i < nl; i++) o->cur[i] = join_value(o, head, count, i, 0, 0);
        for (U i = nl; i < o->width - 1; i++) o->cur[i] = join_value(o, head, count, i, 0, 1);
        U v = join_value(o, head, count, o->width - 1, 0, 1);
        o->cur[o->width - 1] = v ? v : ++o->version;
    }
    U value = type == VOID ? 0 : join_value(o, head, count, 0, 1, 0);
    U e = head;
    o->b[b].preds = head;
    for (; e; e = o->e[e].next) o->e[e].to = b, o->b[b].npred++;
    return value;
}

static U label(Opt *o, U op, U type) {
    OCHECK(o->nlabel < MAX_LABELS && o->depth < MAX_STACK);
    U l = o->nlabel++;
    o->l[l] = (Label){.op = op, .type = type, .height = o->sp};
    o->ctl[o->depth++] = l;
    return l;
}

/* What a loop changes: locals, cells of x, and (a call) the cpu. */
static void changes(Opt *o, U from, U to, W *set) {
    Compiler *c = o->c;
    for (U i = from; i < to; i++) {
        Ins in = c->ins[i];
        if (in.op == 33 || in.op == 34) set[in.a / 64] |= 1ull << (in.a % 64);
        U off = in.op == 253 ? (U)in.imm : in.a;
        if (((in.op >= 0x28 && in.op <= 0x3e) || (in.op == 253 && (in.a <= 11 || in.a == 0x5c || in.a == 0x5d))) && off < 1024)
            for (U size = 4; size <= 16; size *= 2) {
                U a = off & ~15u;
                for (U o2 = a; o2 < a + 32; o2 += size) {
                    int s = xslot(o2, size);
                    if (s >= 0) set[(c->nlocal + s) / 64] |= 1ull << ((c->nlocal + s) % 64);
                }
            }
        if (in.op == 17) set[(o->width - 1) / 64] |= 1ull << ((o->width - 1) % 64);
    }
}

static void go(Opt *o, U l, U e);

/* An edge to the region loop: straight to the member, if l_next is known. */
static void to_region(Opt *o, U r, U e) {
    Region *g = &o->r[r];
    U v = o->state[o->e[e].state + g->local];
    OCHECK(isk(o, v));
    W k = o->n[v].imm;
    go(o, g->kase[k < g->nkase ? k : g->nkase - 1], e);
}

static void go(Opt *o, U l, U e) {
    Label *p = &o->l[l];
    if (p->region)
        to_region(o, p->region, e);
    else if (p->bb) {
        OCHECK(o->b[p->bb].loopish);
        attach(o, e, p->bb);
    } else
        append(o, &p->pend, &p->last, e);
}

static void leave(Opt *o, U term) {
    close_block(o, term);
    o->dead = 1;
}

static void finish_return(Opt *o, U v) {
    o->b[o->block].cond = v;
    leave(o, T_RET);
}

/* Whether an address is struct x itself, or somewhere in struct kw_cpu: compiled code and the
 * guest's stores never overlap those (kwemu.md), so their loads can be shared. */
static int from_cpu(Opt *o, U a) {
    for (U i = 0; i < 8; i++) {
        Node *p = &o->n[a];
        if (p->op == O_PARAM) return p->imm == 1;
        if (p->op == WRAP) a = p->in[0];
        else if (p->op == ADD + WIDE)
            a = is(o, p->in[0], O_PARAM) || is(o, p->in[0], ADD + WIDE) ? p->in[0] : p->in[1];
        else
            return 0;
    }
    return 0;
}

static int from_x(Opt *o, U a) {
    return is(o, a, WRAP) && is(o, o->n[a].in[0], O_PARAM) && o->n[o->n[a].in[0]].imm == 0;
}

static U memory_op(Opt *o, U op, U type, U a, U off, U flags, W bits) {
    U n = node(o, op, type, NF_PIN | flags);
    o->n[n].nin = 1;
    o->n[n].in[0] = a;
    o->n[n].imm = off;
    o->n[n].bits = bits;
    return n;
}

static U load(Opt *o, U op, U type, U a, U off, U size, W bits) {
    if (from_x(o, a)) {
        if (o->raised && off == FPCR_OFF && size == 4) return cst(o, type, 0); /* checked at the entry */
        if (o->raised && off == FPCR_OFF && size == 8 && type == I64) return bin(o, SHL, 1, load(o, 0x35, I64, a, FPSR_OFF, 4, UINT32_MAX), cst(o, I64, 32));
        int s = xslot(off, size);
        U *x = o->cur + o->c->nlocal;
        if (s >= 0 && x[s] && !(x[s] & STALE)) {
            U v = x[s];
            if (o->n[v].type == type) return bits >> 32 || type == I32 ? v : low32(o, v);
            if (s == X_NZCV || s == X_FPCR || s == X_FPSR) {
                if (type == I32) return wrap(o, v);
                return zext(o, v);
            }
        }
        U n = memory_op(o, op, type, a, off, s >= 0 && o->prologue ? NF_XLOAD : 0, bits);
        if (s >= 0) x[s] = n;
        return n;
    }
    if (from_cpu(o, a)) {
        U was = o->nn, n = pure(o, (Node){.op = (uint16_t)op, .type = (uint8_t)type, .nin = 1, .in = {a}, .imm = off,
                                          .imm2 = o->cur[o->width - 1], .flags = NF_PIN, .bits = bits});
        if (n == was) o->lastpin = n;
        return n;
    }
    return memory_op(o, op, type, a, off, 0, bits);
}

/* Bits of a stored value above the stored width do not matter. */
static U stored(Opt *o, U v, U bytes) {
    for (;;) {
        Node *p = &o->n[v];
        W mask = bytes == 4 ? UINT32_MAX : bytes == 2 ? 65535 : 255;
        if (bytes == 8) return v;
        if (p->op == ZEXT || p->op == WRAP || p->op == SEXT) v = p->in[0];
        else if ((p->op == AND || p->op == AND + WIDE) && isk(o, p->in[1]) && !(~o->n[p->in[1]].imm & mask)) v = p->in[0];
        else return v;
    }
}

static void store(Opt *o, U op, U a, U v, U off, U size) {
    int x = from_x(o, a);
    if (x) {
        int s = xslot(off, size);
        if (s >= 0 && (o->cur[o->c->nlocal + s] & ~STALE) == v) return;
        if (s == X_FPSR && o->raised) o->noraise = 1;
        xwrote(o, off, size, v);
    } else if (from_cpu(o, a))
        o->cur[o->width - 1] = ++o->version;
    U n = node(o, op, VOID, NF_PIN | NF_ROOT);
    o->n[n].nin = 2;
    o->n[n].in[0] = a;
    o->n[n].in[1] = size < 8 ? stored(o, v, size) : v;
    o->n[n].imm = off;
}

/* ---- raising the FP guards ----
 *
 * For an FP instruction of the guest, kwemu emits the Wasm operation, a test that its result is
 * the one Arm defines and raises no new flag, and behind it a call that has the interpreter run
 * the instruction word. With the default FPCR (checked at the entry, else the first tier's code
 * runs) the word itself does all of that on this CPU: result, NaNs and cumulative flags. The flags
 * collect in the host's FPSR, cleared at the entry, and go to the guest's at every exit. */
enum { RAW_N = 1, RAW_M = 2, RAW_A = 4, RAW_D = 8, RAW_NG = 16, RAW_DG = 32, RAW_S = 64, RAW_DD = 128, RAW_M15 = 256 };

static U raw_kind(U w) {
    U type = w >> 22 & 3, zero = type == 0 ? RAW_S | RAW_DD : RAW_DD;
    if ((w & 0x5f207c00) == 0x1e204000) { /* one source */
        U op = w >> 15 & 63;
        if (type > 1 || op > 15 || op == 13) return 0;
        if (op == 4 || op == 5 || op == 7) zero = op == 5 ? RAW_DD : RAW_S | RAW_DD;
        return RAW_N | zero;
    }
    if (type <= 1 && (w & 0xff200c00) == 0x1e200800) return (w >> 12 & 15) > 8 ? 0 : RAW_N | RAW_M | zero;
    if (type <= 1 && (w & 0xff000000) == 0x1f000000) return RAW_N | RAW_M | RAW_A | zero;
    if (type <= 1 && ((w & 0x7f20fc00) == 0x1e200000 || (w & 0x7f200000) == 0x1e000000)) {
        U op = w >> 16 & 7;
        if (op > 5) return 0;
        return op == 2 || op == 3 ? RAW_NG | zero : RAW_N | RAW_DG;
    }
    U scalar = (w & 0xdf000000) == 0x5e000000 || (w & 0xdf000000) == 0x5f000000, u = w >> 29 & 1, q = w >> 30 & 1;
    U size = type, sz = size & 1, up;
    if (scalar) up = (size == 3 || (size & 1)) ? RAW_DD : RAW_DD | RAW_S;
    else up = q ? 0 : RAW_DD;
    if ((w & 0x9f200400) == 0x0e200400 || (w & 0xdf200400) == 0x5e200400) { /* three the same */
        U op = w >> 11 & 31;
        if (op >= 0x18) {
            if (op == 0x1d && !u) return 0;
            if (!scalar && sz && !q) return 0;
            return RAW_N | RAW_M | (op == 0x19 && !u ? RAW_D : 0) | (scalar ? (sz ? RAW_DD : RAW_DD | RAW_S) : up);
        }
        if (op == 1 || op == 5 || op == 9 || op == 11 || op == 0x16) return RAW_N | RAW_M | (scalar ? RAW_DD : up);
        return 0;
    }
    if ((w & 0x9f3e0c00) == 0x0e200800 || (w & 0xdf3e0c00) == 0x5e200800) {
        U op = w >> 12 & 31, high = q && !scalar && (op == 0x12 || op == 0x14 || op == 0x16);
        if (op == 7 || op == 0x12 || op == 0x14 || op == 0x16 || op == 0x17 || (op >= 0x18 && op <= 0x1d) || op == 0x1f)
            return RAW_N | (high ? RAW_D : 0) | (op == 0x17 ? 0 : scalar ? RAW_DD : op == 0x12 || op == 0x14 || op == 0x16 ? (q ? 0 : RAW_DD) : up);
        return 0;
    }
    if ((w & 0xff3e0c00) == 0x7e300800) { /* faddp and its like, scalar */
        U op = w >> 12 & 31;
        return op == 12 || op == 13 || op == 15 ? RAW_N | (sz ? RAW_DD : RAW_DD | RAW_S) : 0;
    }
    if ((w & 0xbf3e0c00) == 0x2e300800) { /* fmaxv and its like */
        U op = w >> 12 & 31;
        return op == 12 || op == 15 ? RAW_N | RAW_DD | RAW_S : 0;
    }
    if ((w & 0x9f000400) == 0x0f000000 || (w & 0xdf000400) == 0x5f000000) { /* by element */
        U op = w >> 12 & 15;
        if ((op == 1 || op == 5 || op == 9) && size >= 2 && !(u && op != 9))
            return RAW_N | RAW_M | (op != 9 ? RAW_D : 0) | (scalar ? (sz ? RAW_DD : RAW_DD | RAW_S) : up);
        if ((op == 12 || op == 13) && !u && (size == 1 || size == 2))
            return RAW_N | RAW_M | (size == 1 ? RAW_M15 : 0) | (scalar ? RAW_DD : up);
        return 0;
    }
    if (((w & 0x9f800400) == 0x0f000400 || (w & 0xdf800400) == 0x5f000400) && (w >> 19 & 15)) { /* shift by immediate */
        U op = w >> 11 & 31, high = q && !scalar && op >= 0x10 && op <= 0x13;
        if (op == 0x1c || op == 0x1f || op == 0x0e || op == 0x0c) return RAW_N | (scalar ? RAW_DD : up);
        if ((op == 0x10 || op == 0x11) && !u) return 0;
        if (op >= 0x10 && op <= 0x13) return RAW_N | (high ? RAW_D : RAW_DD);
    }
    return 0;
}

static int at_x(const Ins *in) { /* local.get 0; i32.wrap_i64 */
    return in[0].op == 32 && in[0].a == 0 && in[1].op == 167;
}

/* Whether the `if` at ins[i] guards guest FP instructions. Returns its end; with `build`, makes
 * the instructions and gives the registers' locals their results. */
static U raise_fp(Opt *o, U i, U build) {
    Compiler *c = o->c;
    const Ins *in = c->ins;
    U end = (U)in[i].imm, n = o->ncall[end] - o->ncall[i], value[64] = {0}, set[64];
    if (in[i].a != VOID || !n || n > 16) return 0;
    U p = i;
    while (in[p].op != 17) p++;
    while (p > i && in[p].op != 5) { /* back to the arm's start: no control flow on the way */
        if (in[p].op <= 15 && in[p].op != 17) return 0;
        p--;
    }
    if (p == i) return 0;
    U arm = ++p, seen = 0, nset = 0;
    for (; in[p].op != 11;) {
        const Ins *q = in + p;
        if (at_x(q) && q[2].op == 32) { /* x.reg = local */
            U half = q[3].op == 253 && q[3].a == 0x1d && !q[3].imm, s = p + 3 + half;
            U wide = in[s].op == 253 && in[s].a == 11, off = wide ? (U)in[s].imm : in[s].a;
            int r = wide || in[s].op == 0x37 ? xslot(off, wide ? 16 : 8) : -1;
            if (r < 0 || (wide && half) || (r >= X_PC && r < X_V) || seen == n) return 0;
            if (r >= X_V && !wide && !half) return 0;
            U reg = r >= X_D ? r - X_D + 32 : r >= X_V ? r - X_V + 32 : (U)r;
            if (c->local[q[2].a].type != (reg >= 32 ? V128 : I64)) return 0;
            if (build) value[reg] = o->cur[q[2].a];
            else value[reg] = 1;
            p = s + 1;
        } else if (at_x(q) && ((q[2].op == 0x29 && q[3].op == 33) || (q[2].op == 253 && q[2].a == 0 && q[3].op == 33))) {
            U wide = q[2].op == 253, off = wide ? (U)q[2].imm : q[2].a; /* local = x.reg */
            int r = xslot(off, wide ? 16 : 8);
            if (r < 0 || (r >= X_PC && r < X_V) || r >= X_D || !seen) return 0;
            U reg = r >= X_V ? r - X_V + 32 : (U)r;
            if (!value[reg] || nset >= 60) return 0;
            set[nset++] = q[3].a;
            set[nset++] = value[reg];
            p += 4;
        } else if (q[0].op == 32 && q[0].a == 0 && q[1].op == 32 && q[1].a == 1 && q[2].op == 66 && q[3].op == 66 && q[4].op == 65 &&
                   q[5].op == 17 && q[6].op == 26) {
            U w = (U)q[2].imm, k = q[2].imm >> 32 ? 0 : raw_kind(w), d = (w & 31) + (k & RAW_DG ? 0 : 32);
            U rn = (w >> 5 & 31) + (k & RAW_NG ? 0 : 32), rm = (w >> 16 & 31) + 32, ra = (w >> 10 & 31) + 32;
            if (!k || ((k & (RAW_NG | RAW_DG)) && (rn == 31 || d == 31))) return 0;
            if (k & RAW_M15) rm = 32 + (w >> 16 & 15);
            if (((k & (RAW_N | RAW_NG)) && !value[rn]) || ((k & RAW_M) && !value[rm]) || ((k & RAW_A) && !value[ra]) ||
                ((k & RAW_D) && !value[d]))
                return 0;
            seen++;
            p += 7;
            if (!build) {
                value[d] = 1;
                continue;
            }
            U r = node(o, O_RAW, k & RAW_DG ? I64 : V128, NF_PIN | NF_ROOT | (k & RAW_DD ? NF_D : 0) | (k & RAW_S ? NF_S : 0));
            Node *x = &o->n[r];
            x->imm = w;
            x->imm2 = k;
            U single = !(w & 0x00400000), scalar = (w & 0x5e000000) == 0x1e000000;
            U from[3] = {value[rn], k & RAW_M ? value[rm] : 0, k & RAW_A ? value[ra] : k & RAW_D ? value[d] : 0};
            for (U j = 0; j < 3; j++) { /* a scalar operation reads the low lane only */
                while (scalar && from[j] && (o->n[from[j]].op == O_LOW64 || (single && o->n[from[j]].op == O_LOW32)) &&
                       o->n[o->n[from[j]].in[0]].type == V128)
                    from[j] = o->n[from[j]].in[0];
                x->in[j] = from[j];
            }
            x->nin = k & (RAW_A | RAW_D) ? 3 : k & RAW_M ? 2 : 1;
            if (k & RAW_DG && !(w >> 31)) x->bits = UINT32_MAX;
            value[d] = r;
        } else
            return 0;
    }
    if (seen != n || !nset) return 0;
    /* The arms around it write only locals, struct x's FPSR and nothing else. */
    for (U j = i; j < arm; j++) {
        U op = in[j].op;
        if (op == 2 || op == 3 || (op >= 12 && op <= 19)) return 0;
        if (op >= 0x36 && op <= 0x3e && !(op == 0x36 && in[j].a == FPSR_OFF)) return 0;
        if (op == 254 || (op == 253 && (in[j].a == 11 || (in[j].a >= 0x58 && in[j].a <= 0x5b)))) return 0;
    }
    for (U j = p; j < end; j++)
        if (in[j].op != 11) return 0;
    if (build) {
        for (U j = i; j < end; j++) /* what else the arms set is scratch, and must not be used again */
            if (in[j].op == 33 || in[j].op == 34) o->cur[in[j].a] = 1;
        for (U j = 0; j < nset; j += 2) o->cur[set[j]] = set[j + 1];
    }
    return end;
}

/* Whether the `if` at ins[i] is the shared guard of a run of FP instructions (emitFpRun(),
 * emitRangeRun()): its first arm does them all without further tests, its other arm one by one,
 * each with its guard, with the same results. If all those can be raised, that arm is taken. */
static int shared_guard(Opt *o, U i) {
    const Ins *in = o->c->ins;
    U end = (U)in[i].imm, other = in[i].imm >> 32, found = 0;
    if (in[i].a != VOID || !other || other >= end || o->ncall[other] != o->ncall[i] || o->ncall[end] - o->ncall[i] < 2) return 0;
    for (U j = i + 1; j < other; j++) { /* locals and arithmetic */
        U op = in[j].op, sub = in[j].a;
        if (op == 5 && j + 1 == other) continue;
        if ((op >= 32 && op <= 34) || op == 27 || (op >= 65 && op <= 191) || (op == 253 && sub >= 12 && sub < 0x54) || (op == 253 && sub > 0x5d)) continue;
        return 0;
    }
    for (U j = other; j < end;) {
        U op = in[j].op, sub = in[j].a, to;
        if (op == 4) {
            if ((to = raise_fp(o, j, 0))) {
                j = to + 1;
                found = 1;
                continue;
            }
            if (sub == VOID || o->ncall[(U)in[j].imm] != o->ncall[j]) return 0;
        } else if (op == 2 || op == 3 || (op >= 12 && op <= 19) || (op >= 0x36 && op <= 0x3e) || op == 254 ||
                   (op == 253 && (sub == 11 || (sub >= 0x58 && sub <= 0x5b))))
            return 0;
        j++;
    }
    return (int)found;
}

static void call(Opt *o) {
    U args[5];
    for (U i = 5; i--;) args[i] = pop1(o);
    if (isk(o, args[2]) && (o->n[args[2]].imm & ~31ull) == 0xd51b4400) o->noraise = 1; /* MSR FPCR */
    U n = node(o, O_CALL, I64, NF_PIN | NF_ROOT | NF_VAR);
    OCHECK(o->nargs + 5 <= MAX_ARGS);
    o->n[n].in[0] = o->nargs;
    o->n[n].in[1] = 5;
    for (U i = 0; i < 5; i++) o->args[o->nargs++] = args[i];
    o->calls = 1;
    push1(o, n);
    o->cur[o->width - 1] = ++o->version;
    for (U i = 0; i < XSLOTS; i++)
        if (o->cur[o->c->nlocal + i]) o->cur[o->c->nlocal + i] |= STALE;
}

static void vector(Opt *o, Ins in) {
    U k = in.a, off = (U)in.imm, op = O_FD + k;
    if (k <= 10 || k == 0x5c || k == 0x5d) {
        U a = pop1(o);
        if (k == 0)
            push1(o, load(o, op, V128, a, off, 16, UINT64_MAX));
        else
            push1(o, memory_op(o, op, V128, a, off, k == 0x5d ? NF_D : k == 0x5c ? NF_D | NF_S : 0, UINT64_MAX));
        return;
    }
    if (k == 11) {
        U v = pop1(o), a = pop1(o);
        store(o, op, a, v, off, 16);
        return;
    }
    if (k >= 0x54 && k <= 0x5b) {
        U v = pop1(o), a = pop1(o);
        U n = node(o, op, k >= 0x58 ? VOID : V128, NF_PIN | (k >= 0x58 ? NF_ROOT : 0));
        OCHECK(!from_x(o, a) && !from_cpu(o, a));
        o->n[n].nin = 2;
        o->n[n].in[0] = a;
        o->n[n].in[1] = v;
        o->n[n].imm = in.imm;
        if (k < 0x58) push1(o, n);
        return;
    }
    if (k == 12) {
        W v[2];
        memcpy(v, (const void *)(uintptr_t)in.imm, 16);
        push1(o, vcst(o, v[0], v[1]));
        return;
    }
    if (k >= 15 && k <= 20) {
        U a = pop1(o);
        push1(o, one(o, op, V128, a, 0));
        return;
    }
    if (k >= 21 && k <= 34) {
        static const uint8_t replace[] = {0, 0, 1, 0, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1};
        static const uint8_t types[] = {I32, I32, 0, I32, I32, 0, I32, 0, I64, 0, F32, 0, F64, 0};
        if (replace[k - 21]) {
            U x = pop1(o), v = pop1(o);
            if (op == REPLACE64 && in.imm == 1 && isv(o, x, 0)) {
                push1(o, is(o, v, SPLAT64) ? from_gpr(o, o->n[v].in[0]) : low_lane(o, v, 0));
                return;
            }
            push1(o, pure(o, (Node){.op = (uint16_t)op, .type = V128, .nin = 2, .in = {v, x}, .imm = in.imm, .bits = UINT64_MAX}));
            return;
        }
        U v = pop1(o);
        if (op == EXTRACT64)
            push1(o, extract64(o, v, (U)in.imm));
        else if (k == 0x1b && in.imm < 2 && !in.imm)
            push1(o, wrap(o, extract64(o, v, 0)));
        else if ((k == 0x1f || k == 0x21) && !in.imm)
            push1(o, one(o, O_VIEW, types[k - 21], v, 0));
        else
            push1(o, pure(o, (Node){.op = (uint16_t)op, .type = types[k - 21], .nin = 1, .in = {v}, .imm = in.imm,
                                    .bits = k == 22 ? 255 : k == 25 ? 65535 : k == 21 || k == 24 || k == 27 ? UINT32_MAX : UINT64_MAX}));
        return;
    }
    if (k == 0x53 || k == 0x63 || k == 0x83 || k == 0xa3 || k == 0xc3) {
        push1(o, pure(o, (Node){.op = (uint16_t)op, .type = I32, .nin = 1, .in = {pop1(o)}, .bits = 1}));
        return;
    }
    if (k == 13) {
        U b = pop1(o), a = pop1(o);
        W v[2];
        memcpy(v, (const void *)(uintptr_t)in.imm, 16);
        push1(o, pure(o, (Node){.op = (uint16_t)op, .type = V128, .nin = 2, .in = {a, b}, .imm = v[0], .imm2 = v[1], .bits = UINT64_MAX}));
        return;
    }
    U shift = (k >= 0x6b && k <= 0x6d) || (k >= 0x8b && k <= 0x8d) || (k >= 0xab && k <= 0xad) || (k >= 0xcb && k <= 0xcd);
    if (shift) {
        U by = pop1(o), a = pop1(o);
        push1(o, pure(o, (Node){.op = (uint16_t)op, .type = V128, .nin = 2, .in = {a, by}, .bits = UINT64_MAX}));
        return;
    }
    if (k == 0x52 || k > 255) {
        U z = pop1(o), b = pop1(o), a = pop1(o);
        push1(o, pure(o, (Node){.op = (uint16_t)op, .type = V128, .nin = 3, .in = {a, b, z}, .bits = UINT64_MAX}));
        return;
    }
    U form = vec_ops[k].form, b = form == VF_UNARY || k >= 0xfc ? 0 : pop1(o), a = pop1(o);
    push1(o, pure(o, (Node){.op = (uint16_t)op, .type = V128, .nin = b ? 2 : 1, .in = {a, b}, .bits = UINT64_MAX}));
}

static void step(Opt *o, Ins in) {
    static const uint8_t sizes[] = {4, 8, 4, 8, 1, 1, 2, 2, 1, 1, 2, 2, 4, 4, 4, 8, 4, 8, 1, 2, 1, 2, 4};
    static const uint8_t types[] = {I32, I64, F32, F64, I32, I32, I32, I32, I64, I64, I64, I64, I64, I64};
    U op = in.op;
    if (op == 1) return;
    if (op == 26) {
        pop1(o);
    } else if (op == 27 || op == 28) {
        U c = pop1(o), b = pop1(o), a = pop1(o);
        OCHECK(o->n[a].type != V128);
        push1(o, choose(o, a, b, c));
    } else if (op == 32) {
        push1(o, o->cur[in.a]);
    } else if (op == 33) {
        o->cur[in.a] = pop1(o);
    } else if (op == 34) {
        OCHECK(o->sp);
        o->cur[in.a] = o->stack[o->sp - 1];
    } else if (op >= 0x28 && op <= 0x35) {
        U size = sizes[op - 0x28], a = pop1(o), sign = op == 0x2c || op == 0x2e || op == 0x30 || op == 0x32 || op == 0x34;
        W bits = size == 8 || (sign && types[op - 0x28] == I64) ? UINT64_MAX : size == 4 || sign ? UINT32_MAX : size == 2 ? 65535 : 255;
        push1(o, load(o, op, types[op - 0x28], a, in.a, size, bits));
    } else if (op >= 0x36 && op <= 0x3e) {
        U v = pop1(o), a = pop1(o);
        store(o, op, a, v, in.a, sizes[op - 0x28]);
    } else if (op == 65)
        push1(o, cst(o, I32, in.imm));
    else if (op == 66)
        push1(o, cst(o, I64, in.imm));
    else if (op == 67 || op == 68)
        push1(o, pure(o, (Node){.op = O_VIEW, .type = op == 67 ? F32 : F64, .nin = 1, .in = {vcst(o, in.imm, 0)}, .bits = UINT64_MAX}));
    else if (op == 69 || op == 80)
        push1(o, eqz(o, op == 80, pop1(o)));
    else if (op >= EQ && op < 0x5b) {
        U wide = op > 80, b = pop1(o), a = pop1(o);
        push1(o, cmp(o, op - (wide ? CWIDE : 0), wide, a, b));
    } else if (op >= 0x5b && op <= 0x66) {
        U b = pop1(o), a = pop1(o);
        push1(o, pure(o, (Node){.op = (uint16_t)op, .type = I32, .nin = 2, .in = {a, b}, .bits = 1}));
    } else if (op >= CLZ && op <= ROTR + WIDE) {
        U wide = op >= CLZ + WIDE, k = op - (wide ? WIDE : 0), t = wide ? I64 : I32;
        if (k <= POPCNT) {
            U a = pop1(o);
            push1(o, plainop(o, op, t, 1, a, 0, 0, 0, 127));
        } else {
            U b = pop1(o), a = pop1(o);
            push1(o, bin(o, k, wide, a, b));
        }
    } else if (op >= 139 && op <= 166) {
        U wide = op >= 153, k = (op - 139) % 14, b = k >= 7 ? pop1(o) : 0, a = pop1(o);
        push1(o, pure(o, (Node){.op = (uint16_t)op, .type = wide ? F64 : F32, .nin = b ? 2 : 1, .in = {a, b}, .bits = UINT64_MAX}));
    } else if (op == WRAP)
        push1(o, wrap(o, pop1(o)));
    else if (op == ZEXT)
        push1(o, zext(o, pop1(o)));
    else if (op == SEXT || (op >= 0xc0 && op <= 0xc4))
        push1(o, extend(o, op, pop1(o)));
    else if (op == 190 || op == 191) { /* float from bits: a view of the lane they came from */
        U a = pop1(o), v = lane0(o, a);
        push1(o, v ? one(o, O_VIEW, op == 190 ? F32 : F64, v, 0)
                   : isk(o, a) ? one(o, O_VIEW, op == 190 ? F32 : F64, vcst(o, o->n[a].imm, 0), 0)
                               : one(o, op, op == 190 ? F32 : F64, a, 0));
    } else if (op == 188 || op == 189) {
        U a = pop1(o);
        Node p = o->n[a];
        if (p.op == O_VIEW && o->n[p.in[0]].type == V128)
            push1(o, op == 188 ? wrap(o, extract64(o, p.in[0], 0)) : extract64(o, p.in[0], 0));
        else
            push1(o, one(o, op, op == 188 ? I32 : I64, a, 0));
    } else if (op >= 168 && op <= 187) {
        static const uint8_t to[] = {I32, I32, I32, I32, 0, 0, I64, I64, I64, I64, F32, F32, F32, F32, F32, F64, F64, F64, F64, F64};
        U a = pop1(o), t = to[op - 168];
        if (t == I32 || t == I64) { /* may trap */
            U n = node(o, op, t, NF_PIN | NF_ROOT);
            o->n[n].nin = 1;
            o->n[n].in[0] = a;
            push1(o, n);
        } else
            push1(o, one(o, op, t, a, 0));
    } else if (op == 252) {
        if (in.a >= 21) {
            U b = pop1(o), a = pop1(o);
            push1(o, bin(o, MUL, 1, a, b));
            push1(o, pure(o, (Node){.op = (uint16_t)(O_FC + in.a), .type = I64, .nin = 2, .in = {a < b ? a : b, a < b ? b : a}, .bits = UINT64_MAX}));
        } else
            push1(o, one(o, O_FC + in.a, in.a >= 4 ? I64 : I32, pop1(o), 0));
    } else if (op == 253)
        vector(o, in);
    else if (op == 254) {
        U n, kind = (in.a - 0x10) / 7, form = (in.a - 0x10) % 7, args[3] = {0}, k = 0;
        if (in.a != 3) {
            k = !kind ? 1 : kind == 8 ? 3 : 2;
            for (U i = k; i--;) args[i] = pop1(o);
            OCHECK(!from_x(o, args[0]) && !from_cpu(o, args[0]));
        }
        U t = in.a == 3 || kind == 1 ? VOID : form == 0 || form == 2 || form == 3 ? I32 : I64;
        n = node(o, O_FE + in.a, t, NF_PIN | NF_ROOT);
        o->n[n].nin = (uint8_t)k;
        memcpy(o->n[n].in, args, sizeof args);
        o->n[n].imm = in.imm;
        if (t != VOID) push1(o, n);
    } else
        OCHECK(0);
}

static U br_edge(Opt *o, U d, U cold) {
    U e = new_edge(o, save_state(o), cold), l = o->ctl[o->depth - 1 - d];
    if (o->l[l].type != VOID && o->l[l].op != 3) o->e[e].value = o->stack[o->sp - 1];
    go(o, l, e);
    return e;
}

/* A loop whose head is a br_table over blocks: kwemu's region. */
static U region(Opt *o, U i) {
    Compiler *c = o->c;
    U j = i + 1, nb = 0;
    while (c->ins[j].op == 2 && c->ins[j].a == VOID) j++, nb++;
    if (!nb || c->ins[j].op != 32) return 0;
    U l = c->ins[j++].a;
    if (c->ins[j].op == 167) j++;
    if (c->ins[j].op != 14 || c->ins[j].a + 1 > 2 * MAX_CASES) return 0;
    for (U k = 0; k <= c->ins[j].a; k++)
        if (c->labels[c->ins[j].imm + k] >= nb) return 0;
    OCHECK(o->nregion < MAX_REGIONS);
    Region *g = &o->r[o->nregion];
    *g = (Region){.local = l, .nkase = c->ins[j].a + 1, .before = o->block, .loop_at = i};
    for (U k = 0; k < g->nkase; k++) g->kase[k] = c->labels[c->ins[j].imm + k]; /* depths, for now */
    return o->nregion++;
}

/* Whether a jump back to member k may still follow ins[at]. */
static int jumped_back(Opt *o, U r, U l, U at, U end) {
    Compiler *c = o->c;
    Region *g = &o->r[r];
    for (U i = at; i < end; i++)
        if ((c->ins[i].op == 33 || c->ins[i].op == 34) && c->ins[i].a == g->local) {
            if (c->ins[i - 1].op != 66 && c->ins[i - 1].op != 65) return 1;
            W k = c->ins[i - 1].imm;
            if (g->kase[k < g->nkase ? k : g->nkase - 1] == l) return 1;
        }
    return 0;
}

/* kwemu enters a region at any of its members. */
static void dispatch(Opt *o, Region *g, U index) {
    BB *b = &o->b[o->block];
    Node *p = &o->n[index];
    W ones = (p->op == OR || p->op == OR + WIDE) && isk(o, p->in[1]) ? o->n[p->in[1]].imm : 0; /* bits known to be set */
    U at = o->nargs, n = 0, kase[2 * MAX_CASES], labels[2 * MAX_CASES];
    OCHECK(at + 2 * g->nkase <= MAX_ARGS);
    for (U k = g->nkase; k--;) { /* the default first */
        if (k < g->nkase - 1 && (k & ones) != ones) {
            kase[k] = 0; /* never: like the default */
            continue;
        }
        U i = 0;
        while (i < n && labels[i] != g->kase[k]) i++;
        if (i == n) {
            labels[n++] = g->kase[k];
            U e = new_edge(o, g->state, 0);
            o->args[at + i] = e;
        }
        kase[k] = i;
    }
    o->nargs += n + g->nkase;
    for (U k = 0; k < g->nkase; k++) o->args[at + n + k] = kase[k];
    b->cond = index;
    b->sw = at;
    b->nsw = n;
    b->nkase = g->nkase;
    leave(o, T_SWITCH);
    for (U i = 0; i < n; i++) go(o, labels[i], o->args[at + i]);
}

/* A condition, of which only zero or not matters: alternatives become a chain of comparisons. */
static U truth(Opt *o, U n) {
    Node p = o->n[n];
    if (p.op == OR && is(o, p.in[1], o->n[p.in[0]].op) && (o->n[p.in[0]].op == 0x5c || o->n[p.in[0]].op == 0x62)) {
        Node a = o->n[p.in[0]], b = o->n[p.in[1]]; /* either is a NaN: they compare as unordered */
        if (a.in[0] == a.in[1] && b.in[0] == b.in[1] && !a.imm && !b.imm)
            return pure(o, (Node){.op = a.op, .type = I32, .nin = 2, .in = {a.in[0], b.in[0]}, .imm = 1, .bits = 1});
    }
    if (p.op == OR) return bin(o, OR, 0, truth(o, p.in[0]), truth(o, p.in[1]));
    return p.bits == 1 || p.op == O_CONST ? n : cmp(o, NE, 0, n, cst(o, I32, 0));
}

/* Where a run of 16 or more equal steps `x = x + constant` from ins[i] on ends, or 0. Compilers
 * make one addition of that. Where it occurs, the time it takes is its purpose: programs find the
 * clock rate of the CPU with it, a cycle per step. So the steps stay, one addition each. */
static U paced_run(Opt *o, U i) {
    const Ins *in = o->c->ins + i;
    if (i + 6 >= o->c->ni || in[0].op != 32 || in[1].op != 66 || (in[2].op != ADD + WIDE && in[2].op != SUB + WIDE)) return 0;
    U mask = in[3].op == 66 && in[4].op == AND + WIDE, step = mask ? 6 : 4, n = 1;
    if (in[step - 1].op != 33 || in[step - 1].a != in[0].a) return 0;
    for (; i + (n + 1) * step < o->c->ni; n++)
        for (U j = 0; j < step; j++)
            if (in[n * step + j].op != in[j].op || in[n * step + j].a != in[j].a || in[n * step + j].imm != in[j].imm) goto end;
end:
    return n >= 16 ? i + n * step : 0;
}

static void translate(Opt *o, U i) {
    Compiler *c = o->c;
    W set[(MAX_LOCALS + XSLOTS + 64) / 64];
    o->paced = 0;
    for (;; i++) {
        OCHECK(i < c->ni);
        Ins in = c->ins[i];
        U op = in.op;
        if (i >= o->paced) o->paced = paced_run(o, i);
        if (op == 2 || op == 3) o->prologue = 0;
        if (op == 2) {
            label(o, 2, in.a);
        } else if (op == 3) {
            U end = (U)in.imm, r = region(o, i);
            OCHECK(in.a == VOID || !r);
            if (r) {
                U l = label(o, 3, VOID);
                o->l[l].region = r;
                Region *g = &o->r[r];
                U j = i + 1, nb = 0;
                for (; c->ins[j].op == 2; j++, nb++) label(o, 2, VOID);
                for (U k = 0; k < g->nkase; k++) {
                    g->kase[k] = o->ctl[o->depth - 1 - g->kase[k]];
                    o->l[g->kase[k]].member = end;
                }
                U e = new_edge(o, save_state(o), 0);
                g->state = o->e[e].state;
                if (isk(o, o->cur[g->local])) {
                    o->b[o->block].e[0] = e;
                    leave(o, T_JUMP);
                    to_region(o, r, e);
                } else
                    dispatch(o, g, o->cur[g->local]);
                while (c->ins[j].op != 14) j++;
                i = j;
            } else {
                memset(set, 0, sizeof set);
                changes(o, i, end, set);
                U e = new_edge(o, save_state(o), 0), l = label(o, 3, in.a);
                o->b[o->block].e[0] = e;
                close_block(o, T_JUMP);
                join(o, e, VOID, set, 0, o->e[e].state);
                o->l[l].bb = o->block;
            }
        } else if (op == 4) {
            U end = raise_fp(o, i, 0);
            if (end && o->raised) {
                pop1(o);
                i = raise_fp(o, i, 1);
                OCHECK(i == end);
                continue;
            }
            if (o->raised && shared_guard(o, i)) pop1(o), push1(o, cst(o, I32, 0));
            U cond = truth(o, pop1(o)), otherwise = in.imm >> 32 ? (U)(in.imm >> 32) : 0;
            end = (U)in.imm;
            U l = label(o, 4, in.a);
            o->l[l].end = end;
            if (isk(o, cond)) { /* one arm only */
                if (o->tail == 2 && i == o->chain_at && o->n[cond].imm) {
                    /* kwemu looks for the next region: code that all the ways out share */
                    U e = new_edge(o, save_state(o), 0);
                    o->b[o->block].e[0] = e;
                    close_block(o, T_JUMP);
                    o->e[e].next = o->chain;
                    o->chain = e;
                    return;
                }
                o->l[l].op = 2;
                if (!o->n[cond].imm) i = otherwise ? otherwise : end - 1;
                continue;
            }
            U c1 = o->ncall[otherwise ? otherwise : end] != o->ncall[i], c2 = otherwise && o->ncall[end] != o->ncall[otherwise];
            U state = save_state(o), yes = new_edge(o, state, c1 && !c2), no = new_edge(o, state, c2 && !c1);
            o->b[o->block].e[0] = yes;
            o->b[o->block].e[1] = no;
            o->b[o->block].cond = cond;
            close_block(o, T_BR);
            if (otherwise) o->l[l].otherwise = no + 1;
            else go(o, l, no);
            follow(o, yes, 0);
        } else if (op == 5) {
            U l = o->ctl[o->depth - 1];
            if (o->l[l].op == 2) { /* its condition was constant, the other arm never runs */
                i = o->l[l].end - 1;
                continue;
            }
            U e = new_edge(o, save_state(o), 0);
            if (o->l[l].type != VOID) o->e[e].value = pop1(o);
            o->b[o->block].e[0] = e;
            close_block(o, T_JUMP);
            go(o, l, e);
            o->sp = o->l[l].height;
            U no = o->l[l].otherwise - 1;
            o->l[l].otherwise = 0;
            memcpy(o->cur, o->state + o->e[no].state, o->width * sizeof(U));
            follow(o, no, 0);
        } else if (op == 11) {
            U l = o->ctl[--o->depth];
            Label *p = &o->l[l];
            if (!o->depth) {
                finish_return(o, pop1(o));
                return;
            }
            if (p->op == 3) {
                o->sp = p->height + (p->type != VOID);
                continue;
            }
            if (p->pend || p->member) {
                U e = new_edge(o, save_state(o), 0);
                if (p->type != VOID) o->e[e].value = pop1(o);
                o->b[o->block].e[0] = e;
                close_block(o, T_JUMP);
                o->dead = 1;
                go(o, l, e);
            } else
                continue; /* nothing jumps here */
            goto resolve;
        } else if (op == 12) {
            o->b[o->block].e[0] = br_edge(o, in.a, 0);
            leave(o, T_JUMP);
        } else if (op == 13) {
            U cond = truth(o, pop1(o));
            if (isk(o, cond)) {
                if (!o->n[cond].imm) continue;
                o->b[o->block].e[0] = br_edge(o, in.a, 0);
                leave(o, T_JUMP);
            } else {
                U b = o->block, yes = br_edge(o, in.a, 0), no = new_edge(o, 0, 0);
                o->b[b].cond = cond;
                o->b[b].e[0] = yes;
                o->b[b].e[1] = no;
                close_block(o, T_BR);
                follow(o, no, 0);
            }
        } else if (op == 15) {
            finish_return(o, pop1(o));
        } else if (op == 19) {
            U index = pop1(o), at = o->nargs;
            OCHECK(at + 5 <= MAX_ARGS && o->sp >= 4);
            o->nargs += 5;
            for (U k = 4; k--;) o->args[at + k] = pop1(o);
            o->args[at + 4] = index;
            o->b[o->block].sw = at;
            leave(o, T_TAIL);
        } else if (op == 0) {
            leave(o, T_TRAP);
        } else if (op == 17) {
            call(o);
        } else {
            OCHECK(op != 14);
            step(o, in);
        }
        if (!o->dead) continue;
        /* Skip what cannot be reached, to where somebody jumps. */
        for (U depth = 0;;) {
            i++;
            OCHECK(i < c->ni);
            op = c->ins[i].op;
            if (op >= 2 && op <= 4) depth++;
            if (op == 5 && !depth) {
                U l = o->ctl[o->depth - 1], no = o->l[l].otherwise;
                if (!no) continue; /* the arm that never runs */
                no--;
                o->l[l].otherwise = 0;
                o->sp = o->l[l].height;
                memcpy(o->cur, o->state + o->e[no].state, o->width * sizeof(U));
                follow(o, no, 0);
                break;
            }
            if (op != 11) continue;
            if (depth) {
                depth--;
                continue;
            }
            U l = o->ctl[--o->depth];
            if (!o->depth) return;
            if (o->l[l].op == 3 || (!o->l[l].pend && !o->l[l].member)) continue;
        resolve:
            l = o->ctl[o->depth];
            Label *p = &o->l[l];
            o->sp = p->height;
            if (i == o->tail_at && !o->tail) {
                /* The epilogue: one copy for every way out. */
                U e = p->pend;
                while (e) {
                    U next = o->e[e].next, code = o->state[o->e[e].state + 5];
                    W k = isk(o, code) ? o->n[code].imm : 0;
                    memcpy(o->cur, o->state + o->e[e].state, o->width * sizeof(U));
                    o->sp = p->height;
                    o->depth = 1;
                    o->tail = 1;
                    follow(o, e, k < 64 || k == 66);
                    o->tail = 2;
                    translate(o, i + 1);
                    o->tail = 0;
                    e = next;
                }
                if (o->chain) {
                    o->sp = p->height;
                    o->depth = 1;
                    o->tail = 1;
                    join(o, o->chain, VOID, NULL, 0, 0);
                    o->tail = 3;
                    i = o->chain_at;
                    U l4 = label(o, 4, c->ins[i].a);
                    o->l[l4].op = 2;
                    o->l[l4].end = (U)c->ins[i].imm;
                    translate(o, i + 1);
                    o->tail = 0;
                }
                o->dead = 1;
                return;
            }
            U loopish = 0, r = 0;
            if (p->member) {
                for (U d = o->depth; d-- && !r;) r = o->l[o->ctl[d]].region;
                OCHECK(r);
                loopish = (U)jumped_back(o, r, l, i, p->member);
                if (!loopish && !p->pend) continue;
            }
            if (loopish) {
                memset(set, 0, sizeof set);
                changes(o, o->r[r].loop_at, p->member, set);
            }
            U value = join(o, p->pend, p->type, loopish ? set : NULL, loopish ? o->r[r].before : 0, loopish ? o->r[r].state : 0);
            p->bb = o->block;
            if (p->type != VOID) push1(o, value);
            break;
        }
    }
}

/* ---- clean ---- */

#define EACH_EDGE(i, head) for (U i = (head); i; i = o->e[i].next)

static U nsucc(const BB *b) {
    return b->term == T_SWITCH ? b->nsw : b->term == T_BR ? 2 : b->term == T_JUMP;
}

static U *succ(Opt *o, BB *b) { /* the edges out; a switch has its cases behind them, as indices */
    return b->term == T_SWITCH ? o->args + b->sw : b->e;
}

/* Inputs of the terminator. */
static U *ends(Opt *o, U b, U *count) {
    BB *p = &o->b[b];
    *count = p->term == T_BR || p->term == T_RET || p->term == T_SWITCH ? 1 : p->term == T_TAIL ? 5 : 0;
    return p->term == T_TAIL ? o->args + p->sw : &p->cond;
}

static void gather(Opt *o) {
    /* The inputs of loop phis: one from every edge, the late ones included. */
    for (U b = 1; b < o->nbb; b++) {
        BB *p = &o->b[b];
        if (!p->loopish) continue;
        for (U i = p->phis; i < p->phis + p->nphi; i++) {
            OCHECK(o->nargs + p->npred <= MAX_ARGS);
            U at = o->nargs;
            EACH_EDGE(e, p->preds) o->args[o->nargs++] = o->state[o->e[e].state + o->n[i].imm];
            o->n[i].in[0] = at;
            o->n[i].in[1] = p->npred;
            o->n[i].imm = 0;
        }
    }
    U top = 0;
    o->work[top++] = 1;
    o->b[1].reach = 1;
    while (top) {
        BB *p = &o->b[o->work[--top]];
        for (U i = 0; i < nsucc(p); i++) {
            U to = o->e[succ(o, p)[i]].to;
            OCHECK(to);
            if (!o->b[to].reach) o->b[to].reach = 1, o->work[top++] = to;
        }
    }
    for (U b = 1; b < o->nbb; b++) { /* forget edges out of unreachable blocks */
        BB *p = &o->b[b];
        if (!p->reach) continue;
        U gone = 0;
        EACH_EDGE(e, p->preds) gone += !o->b[o->e[e].from].reach;
        if (!gone) continue;
        for (U i = p->first; i < p->last && o->n[i].op == O_PHI; i++) {
            U k = 0, j = 0, *a = o->args + o->n[i].in[0];
            EACH_EDGE(e, p->preds) {
                if (o->b[o->e[e].from].reach) a[k++] = a[j];
                j++;
            }
            o->n[i].in[1] = k;
        }
        U *link = &p->preds;
        while (*link) {
            if (o->b[o->e[*link].from].reach) link = &o->e[*link].next;
            else *link = o->e[*link].next;
        }
        p->npred -= gone;
    }
}

static int is_clean(const Node *p) { /* an i32 in a register whose upper half is zero */
    return p->op == O_CONST || p->op == O_CCOF || compares(p->op) || (p->op >= 0x28 && p->op <= 0x35) ||
           (p->op >= CLZ && p->op <= ROTR) || p->op == 27 || p->op == 0xbc || p->op == 0xc0 || p->op == 0xc1 ||
           (p->op >= 168 && p->op <= 171) || p->op >= O_FE || (p->op >= O_FC && p->op < O_PHI);
}

/* Wasm operations that set the host's cumulative FPSR flags. A scalar comparison is not one of them:
 * it sets IOC for a signalling NaN only, and kwemu emits it, outside the FP guards, for FCMP and
 * FCCMP alone, which go back to the interpreter for a NaN, and that sets IOC before anything else
 * happens. It must not run when the guest's does not, though: see earliest(). */
static int makes_flags(U op) {
    if ((op >= 141 && op <= 151) || (op >= 155 && op <= 165) || (op >= 168 && op <= 171) ||
        (op >= 174 && op <= 187)) return 1;
    if (op >= O_FC && op < O_FC + 8) return 1;
    if (op < O_FD || op >= O_FE) return 0;
    op -= O_FD;
    return (op >= 0x41 && op <= 0x4c) || op == 0x5e || op == 0x5f || op == 0x65 || op == 0x66 || (op >= 0x67 && op <= 0x6a) ||
           op == 0x6f || op == 0x70 || op == 0x72 || op == 0x73 || op == 0x74 || op == 0x75 || op == 0x7a || op == 0x82 ||
           op == 0x85 || op == 0x86 || op == 0x8f || op == 0x90 || op == 0x92 || op == 0x93 || op == 0x94 ||
           (op >= 0xe3 && op <= 0xeb) || (op >= 0xef && op <= 0xf7) || (op >= 0xf8 && op <= 0xfb) || op >= 0xfc;
}

static int reads_flags(Opt *o, const Node *p) { /* the guest's FPSR, where raised instructions have not put theirs yet */
    U a = p->in[0];
    if (is(o, a, WRAP)) a = o->n[a].in[0];
    return (p->op == 0x28 || p->op == 0x29 || p->op == 0x35) && is(o, a, O_PARAM) && !o->n[a].imm && p->imm < FPSR_OFF + 4 &&
           p->imm + (p->op == 0x29 ? 8 : 4) > FPSR_OFF;
}

static U resolve_node(Opt *o, U *rep, U n) {
    for (;;) {
        Node *p = &o->n[n];
        if (p->op == O_PHI && rep[n] && rep[n] != n) n = rep[n];
        else if (p->op == WRAP || (p->op == O_VIEW && o->n[p->in[0]].op != O_POISON)) n = p->in[0];
        else if (p->op == ZEXT) {
            U a = p->in[0];
            while (o->n[a].op == O_PHI && rep[a] && rep[a] != a) a = rep[a];
            if (o->n[a].type == I32 ? !is_clean(&o->n[a]) : o->n[a].bits >> 32 != 0) return n; /* an i64 stands for its WRAP */
            n = a;
        } else
            return n;
    }
}

static U same_value(Opt *o, U *rep, U n) { /* the representative of a phi's input, 0 for not known yet */
    while (o->n[n].op == O_PHI) {
        if (!rep[n] || rep[n] == n) return rep[n];
        n = rep[n];
    }
    return n;
}

static void mark(Opt *o, U n, U *top) {
    if (o->n[n].flags & NF_LIVE) return;
    if (o->n[n].op == O_POISON) { /* scratch of a raised instruction was used after all */
        o->noraise = 1;
        return;
    }
    OCHECK(n);
    o->n[n].flags |= NF_LIVE;
    o->work[(*top)++] = n;
}

static void mark_all(Opt *o) {
    U top = 0;
    for (U i = 2; i < o->nn; i++) o->n[i].flags &= (uint8_t)~NF_LIVE;
    for (U b = 1; b < o->nbb; b++) {
        BB *p = &o->b[b];
        if (!p->reach) continue;
        U k, *a = ends(o, b, &k);
        for (U j = 0; j < k; j++) mark(o, a[j], &top);
    }
    for (U i = 2; i < o->nn; i++)
        if ((o->n[i].flags & NF_ROOT) && o->b[o->n[i].block].reach) mark(o, i, &top);
    while (top) {
        U n = (U)o->work[--top], k, *a = inputs(o, n, &k);
        OCHECK(o->b[o->n[n].block].reach);
        for (U j = 0; j < k; j++) mark(o, a[j], &top);
    }
}

/* Where an arm of a branch leads if it does nothing: into the edge it returns. */
static U idle_arm(Opt *o, U e, const uint8_t *busy) {
    BB *p = &o->b[o->e[e].to];
    return p->npred == 1 && p->term == T_JUMP && !busy[o->e[e].to] ? p->e[0] : e;
}

/* What is left of a guard that was raised: a branch with nothing in its arms, to one place, where
 * it makes no difference which way it went. Its condition looks at flags, so it has to go. */
static U unbranch(Opt *o) {
    uint8_t *busy = o->reg;
    U changed = 0;
    memset(busy, 0, o->nbb);
    for (U i = 2; i < o->nn; i++)
        if (o->n[i].flags & NF_LIVE) busy[o->n[i].block] = 1;
    for (U b = 1; b < o->nbb; b++) {
        BB *p = &o->b[b];
        if (!p->reach || p->term != T_BR) continue;
        U x = idle_arm(o, p->e[0], busy), y = idle_arm(o, p->e[1], busy), to = o->e[x].to, at = 0, ix = 0, iy = 0, same = x != y;
        BB *q = &o->b[to];
        if (o->e[y].to != to || q->loopish) continue;
        EACH_EDGE(e, q->preds) {
            if (e == x) ix = at;
            if (e == y) iy = at;
            at++;
        }
        for (U i = q->first; i < q->last && o->n[i].op == O_PHI; i++)
            if ((o->n[i].flags & NF_LIVE) && o->args[o->n[i].in[0] + ix] != o->args[o->n[i].in[0] + iy]) same = 0;
        if (!same) continue;
        for (U i = q->first; i < q->last && o->n[i].op == O_PHI; i++) {
            U *a = o->args + o->n[i].in[0];
            for (U j = iy; j + 1 < o->n[i].in[1]; j++) a[j] = a[j + 1];
            o->n[i].in[1]--;
        }
        U *link = &q->preds;
        while (*link != y) link = &o->e[*link].next;
        *link = o->e[y].next;
        q->npred--;
        if (y != p->e[1]) o->b[o->e[p->e[1]].to].reach = 0;
        p->term = T_JUMP;
        changed = 1;
    }
    return changed;
}

static U clean(Opt *o) {
    /* Phis that only ever merge one value, found optimistically: all are assumed to be copies
     * until two different values meet. */
    U *rep = o->web, changed = 1;
    memset(rep, 0, o->nn * sizeof(U));
    for (U round = 0; changed; round++) {
        OCHECK(round < 200);
        changed = 0;
        for (U b = 1; b < o->nbb; b++) {
            BB *p = &o->b[b];
            if (!p->reach) continue;
            for (U i = p->first; i < p->last && o->n[i].op == O_PHI; i++) {
                if (rep[i] == i) continue;
                U v = 0, *a = o->args + o->n[i].in[0];
                for (U j = 0; j < o->n[i].in[1] && v != i; j++) {
                    U w = same_value(o, rep, a[j]);
                    if (!w || w == v || w == i) continue;
                    v = v ? i : w;
                }
                if (v != rep[i]) {
                    if (rep[i]) v = i; /* only ever up */
                    rep[i] = v;
                    changed = 1;
                }
            }
        }
    }
    for (U i = 2; i < o->nn; i++) {
        U k, *a = inputs(o, i, &k);
        if (o->b[o->n[i].block].reach)
            for (U j = 0; j < k; j++) a[j] = resolve_node(o, rep, a[j]);
    }
    for (U b = 1; b < o->nbb; b++) {
        U k, *a = ends(o, b, &k);
        if (o->b[b].reach)
            for (U j = 0; j < k; j++) a[j] = resolve_node(o, rep, a[j]);
    }
    U stored = o->noraise;
    do {
        o->noraise = stored;
        mark_all(o);
    } while (o->raised && unbranch(o));
    if (o->raised)
        for (U i = 2; i < o->nn; i++)
            if ((o->n[i].flags & NF_LIVE) && (makes_flags(o->n[i].op) || reads_flags(o, &o->n[i]))) o->noraise = 1;
    return o->raised && o->noraise; /* again, without raising */
}

/* Between a block with two ways out and one with several ways in and phis: a block for the moves. */
static void split_edges(Opt *o) {
    U n = o->nbb;
    for (U b = 1; b < n; b++) {
        BB *p = &o->b[b];
        if (!p->reach || (p->term != T_BR && p->term != T_SWITCH)) continue;
        for (U i = 0; i < nsucc(p); i++) {
            U e = succ(o, p)[i], to = o->e[e].to, phis = 0;
            BB *t = &o->b[to];
            if (t->npred < 2) continue;
            for (U j = t->first; j < t->last && o->n[j].op == O_PHI; j++) phis |= o->n[j].flags & NF_LIVE;
            if (!phis) continue;
            o->cold = o->e[e].cold || t->cold || p->cold;
            o->tail = 0;
            U m = new_block(o);
            o->block = b;
            U f = new_edge(o, 0, 0);
            p = &o->b[b];
            o->e[f].to = m;
            succ(o, p)[i] = f;
            o->b[m] = (BB){.term = T_JUMP, .e = {e}, .preds = f, .npred = 1, .first = o->nn, .last = o->nn,
                           .cold = (uint8_t)o->cold, .reach = 1, .tail = o->b[b].tail};
            o->e[e].from = m;
        }
    }
    o->cold = 0;
}

/* Order, dominators, loops, and how often a block runs, from the final graph. */
static void shape(Opt *o) {
    U *post = o->web, np = 0, top = 0;
    memset(post, 0, o->nbb * sizeof(U));
    for (U b = 0; b < o->nbb; b++) o->b[b].rpo = 0;
    o->work[top++] = 1;
    o->b[1].rpo = 1;
    while (top) {
        U b = (U)(o->work[top - 1] & UINT32_MAX), i = (U)(o->work[top - 1] >> 32);
        BB *p = &o->b[b];
        if (i < nsucc(p)) {
            o->work[top - 1] += 1ull << 32;
            /* The likelier way out is visited last, and so comes right behind. */
            U swap = p->term == T_BR && o->b[o->e[p->e[1]].to].cold < o->b[o->e[p->e[0]].to].cold ? 0 : p->term == T_BR;
            if (p->term == T_BR && !o->b[o->e[p->e[0]].to].cold == !o->b[o->e[p->e[1]].to].cold) swap = 0;
            U to = o->e[succ(o, p)[i ^ swap]].to;
            if (!o->b[to].rpo) o->b[to].rpo = 1, o->work[top++] = to;
        } else {
            post[np++] = b;
            top--;
        }
    }
    o->nrpo = np;
    for (U i = 0; i < np; i++) {
        o->rpo[i] = post[np - 1 - i];
        o->b[o->rpo[i]].rpo = i;
        o->b[o->rpo[i]].idom = 0;
        o->b[o->rpo[i]].loop = 0;
        o->b[o->rpo[i]].cycles = 0;
    }
    o->b[1].idom = 1;
    for (U changed = 1; changed;) {
        changed = 0;
        for (U i = 1; i < np; i++) {
            BB *p = &o->b[o->rpo[i]];
            U d = 0;
            EACH_EDGE(e, p->preds) {
                U f = o->e[e].from;
                if (!o->b[f].idom) continue;
                if (!d) {
                    d = f;
                    continue;
                }
                while (d != f) {
                    while (o->b[f].rpo > o->b[d].rpo) f = o->b[f].idom;
                    while (o->b[d].rpo > o->b[f].rpo) d = o->b[d].idom;
                }
            }
            OCHECK(d);
            if (p->idom != d) p->idom = d, changed = 1;
        }
    }
    o->b[1].depth = 0;
    for (U i = 1; i < np; i++) o->b[o->rpo[i]].depth = o->b[o->b[o->rpo[i]].idom].depth + 1;
    for (U i = 0; i < np; i++) { /* natural loops, outer ones first */
        U h = o->rpo[i], n = 0;
        top = 0;
        EACH_EDGE(e, o->b[h].preds) {
            U f = o->e[e].from;
            if (!dominates(o, h, f)) continue;
            n++;
            if (o->b[f].loop != h || f == h) {
                if (f != h) o->b[f].loop = h, o->b[f].cycles++, o->work[top++] = f;
            }
        }
        if (!n) continue;
        o->b[h].loop = h;
        o->b[h].cycles++;
        while (top) {
            U b = (U)o->work[--top];
            EACH_EDGE(e, o->b[b].preds) {
                U f = o->e[e].from;
                if (o->b[f].loop == h) continue;
                o->b[f].loop = h;
                o->b[f].cycles++;
                o->work[top++] = f;
            }
        }
    }
    for (U i = 0; i < np; i++) {
        BB *p = &o->b[o->rpo[i]];
        float f = 1;
        if (i && o->b[p->idom].cold) p->cold = 1;
        for (U k = 0; k < p->cycles && k < 6; k++) f *= 8;
        p->freq = p->cold ? f * 1e-4f : p->tail ? f * 0.25f : f;
    }
}

/* ---- uses ---- */

enum { ENDS = 1u << 31 }; /* a user that is the terminator of block user - ENDS */

static void use(Opt *o, U n, U user, U slot) {
    OCHECK(o->nuse < MAX_ARGS);
    U u = o->nuse++;
    o->use[u] = (Use){user, slot, o->n[n].uses};
    o->n[n].uses = u;
    o->n[n].count++;
}

static U use_block(Opt *o, const Use *u) {
    if (u->user & ENDS) return u->user - ENDS;
    Node *p = &o->n[u->user];
    if (p->op != O_PHI) return p->block;
    U e = o->b[p->block].preds;
    for (U i = 0; i < u->slot; i++) e = o->e[e].next;
    return o->e[e].from;
}

static U common(Opt *o, U a, U b) {
    while (a != b) {
        while (o->b[a].depth > o->b[b].depth) a = o->b[a].idom;
        while (o->b[b].depth > o->b[a].depth) b = o->b[b].idom;
        if (a != b) a = o->b[a].idom, b = o->b[b].idom;
    }
    return a;
}

static void count_uses(Opt *o) {
    o->nuse = 1;
    for (U i = 0; i < o->nn; i++) o->n[i].uses = o->n[i].count = 0;
    for (U i = 2; i < o->nn; i++) {
        if (!(o->n[i].flags & NF_LIVE)) continue;
        U k, *a = inputs(o, i, &k);
        for (U j = 0; j < k; j++) use(o, a[j], i, j);
    }
    for (U i = 0; i < o->nrpo; i++) {
        U b = o->rpo[i], k, *a = ends(o, b, &k);
        for (U j = 0; j < k; j++) use(o, a[j], ENDS + b, j);
    }
}

static U memory_bytes(U op, U *is_store) {
    static const uint8_t sizes[] = {4, 8, 4, 8, 1, 1, 2, 2, 1, 1, 2, 2, 4, 4, 4, 8, 4, 8, 1, 2, 1, 2, 4};
    *is_store = (op >= 0x36 && op <= 0x3e) || op == O_FD + 11 || op == O_STOREV;
    if (op >= 0x28 && op <= 0x3e) return sizes[op - 0x28];
    if (op == O_FD || op == O_FD + 11) return 16;
    if (op > O_FD && op < O_FD + 7) return 8;
    if (op == O_FD + 0x5c) return 4;
    if (op == O_FD + 0x5d) return 8;
    return 0;
}

/* A register loaded by the prologue may be loaded later instead, or not at all on some paths:
 * its memory does not change before the epilogue, unless a slow path stores to it. */
static void free_loads(Opt *o) {
    uint8_t stored[800] = {0};
    for (U i = 2; i < o->nn; i++) {
        Node *p = &o->n[i];
        U st, size = memory_bytes(p->op, &st), a = p->in[0];
        if (!size || is(o, a, O_CONST)) continue;
        if (is(o, a, WRAP)) a = o->n[a].in[0];
        if (!is(o, a, O_PARAM) || o->n[a].imm || !o->b[p->block].reach || o->b[p->block].tail) continue;
        if (st ? !(p->flags & NF_LIVE) : p->flags & NF_XLOAD) continue; /* what is loaded again, a call may have written */
        for (U j = 0; j < size; j++)
            if (p->imm + j < 800) stored[p->imm + j] = 1;
    }
    for (U i = 2; i < o->nn; i++) {
        Node *p = &o->n[i];
        if (!(p->flags & NF_LIVE) || !(p->flags & NF_XLOAD)) continue;
        U st, size = memory_bytes(p->op, &st);
        for (U j = 0; j < size; j++)
            if (stored[p->imm + j]) p->flags &= ~NF_XLOAD;
        if (p->flags & NF_XLOAD) p->flags &= ~NF_PIN;
    }
}

static U before_stores(Opt *o, U n, U b) {
    if (o->n[n].flags & NF_XLOAD)
        while (o->b[b].tail >= 2) b = o->b[b].idom;
    return b;
}

/* What only rare paths use (the flags of an exit, mostly) is computed there, once in each. */
static void copy_cold(Opt *o) {
    for (U n = o->nn; --n >= 2;) {
        Node *p = &o->n[n];
        if (!(p->flags & NF_LIVE) || (p->flags & NF_PIN) || p->op == O_PHI || p->op == O_PARAM || p->count < 2 || n == o->hx || n == o->hc) continue;
        U at = 0, places = 0, last = 0;
        float most = 0;
        for (U u = p->uses; u; u = o->use[u].next) {
            U b = before_stores(o, n, use_block(o, &o->use[u]));
            if (b != last) places++, last = b;
            at = at ? common(o, at, b) : b;
            if (o->b[b].freq > most) most = o->b[b].freq;
        }
        if (places < 2 || places > 200 || most > 0.5f * o->b[at].freq) continue;
        U list = p->uses, k, first = 1;
        p->uses = p->count = 0;
        while (list) {
            U b = before_stores(o, n, use_block(o, &o->use[list])), copy = n, rest = 0;
            if (!first) {
                OCHECK(o->nn < MAX_NODES - 1);
                copy = o->nn++;
                o->n[copy] = o->n[n];
                o->n[copy].uses = o->n[copy].count = 0;
                o->n[copy].hnext = 0;
            }
            for (U u = list, next; u; u = next) {
                next = o->use[u].next;
                Use *q = &o->use[u];
                if (before_stores(o, n, use_block(o, q)) != b) {
                    q->next = rest;
                    rest = u;
                    continue;
                }
                U *a = q->user & ENDS ? ends(o, q->user - ENDS, &k) : inputs(o, q->user, &k);
                a[q->slot] = copy;
                q->next = o->n[copy].uses;
                o->n[copy].uses = u;
                o->n[copy].count++;
            }
            o->n[copy].block = b;
            if (!first) {
                U *a = inputs(o, copy, &k);
                for (U j = 0; j < k; j++) use(o, a[j], copy, j);
            }
            first = 0;
            list = rest;
        }
    }
}

/* ---- select ---- */

enum { F_RR, F_IMM, F_NEG, F_SHIFT, F_EXT, F_MUL, F_BITS, F_NOT, F_EXTR, F_TST, F_CHAIN, F_LANE, F_INDEX, F_BASE };

#define ENC(n) (o->n[n].imm2) /* the encoded part of a selected node's second operand */

static int shifter(Opt *o, U n, U wide, U logical) { /* a shift by a constant that another instruction can do */
    Node *p = &o->n[n];
    U k = p->op - (wide ? WIDE : 0);
    if (k != SHL && k != SHR_S && k != SHR_U && !(logical && k == ROTR)) return -1;
    if (!isk(o, p->in[1]) || p->absorb != 2) return -1;
    U by = (U)o->n[p->in[1]].imm;
    if (p->count > 1 && !(k == SHL && by <= 4)) return -1;
    return (int)((k == SHL ? 0 : k == SHR_U ? 1 : k == SHR_S ? 2 : 3) << 22 | by << 10);
}

static int extender(Opt *o, U n) { /* an extension of a word, perhaps shifted, that add and cmp can do */
    Node *p = &o->n[n];
    if (p->op == ZEXT || p->op == SEXT) return p->count > 1 ? -1 : p->op == ZEXT ? 2 << 13 : 6 << 13;
    if (p->op == SHL + WIDE && p->absorb == 3 && isk(o, p->in[1]) && o->n[p->in[1]].imm <= 4) {
        U x = o->n[p->in[0]].op;
        if (x == ZEXT || x == SEXT) return (x == ZEXT ? 2 << 13 : 6 << 13) | (int)o->n[p->in[1]].imm << 10;
    }
    return -1;
}

static void exchange(Node *p) {
    U z = p->in[0];
    p->in[0] = p->in[1];
    p->in[1] = z;
}

static int is_test(Opt *o, U n) { /* leaves its result in the flags */
    Node *p = &o->n[n];
    return compares(p->op) || p->op == O_CCOF || p->form == F_CHAIN || p->op == O_FD + 0x53 || p->op == O_FD + 0x63 ||
           p->op == O_FD + 0x83 || p->op == O_FD + 0xa3 || p->op == O_FD + 0xc3;
}

/* The second operand of add, sub, cmp or a logical operation. */
static void operand(Opt *o, U n, U wide, U logical, U swaps) {
    Node *p = &o->n[n];
    W v = o->n[p->in[1]].imm;
    if (isk(o, p->in[1])) {
        int i = logical ? encode_logical_imm(v, wide ? 64 : 32) : immediate(v);
        U form = F_IMM;
        if (i < 0 && !logical) {
            i = immediate(wide ? -v : (U)-v);
            form = F_NEG;
        }
        if (i >= 0) {
            p->form = (uint8_t)form;
            p->absorb = 2;
            ENC(n) = (U)i;
        }
        return;
    }
    for (U i = 0; i <= swaps; i++) {
        int s = shifter(o, p->in[1], wide, logical), x = s < 0 && wide && !logical ? extender(o, p->in[1]) : -1;
        if (s >= 0 || x >= 0) {
            p->form = s >= 0 ? F_SHIFT : F_EXT;
            p->absorb = 2;
            ENC(n) = (U)(s >= 0 ? s : x);
            return;
        }
        if (swaps) exchange(p);
    }
}

static U host(Opt *o, U a, U high, U *room) { /* the host address of guest-kernel address a, plus high */
    Node p = o->n[a];
    U n;
    if (p.op == ADD + WIDE && from_cpu(o, a)) {
        U in = from_cpu(o, p.in[0]) ? 0 : 1, rest = p.in[!in];
        if (o->n[rest].bits < *room) {
            *room -= (U)o->n[rest].bits;
            o->assume_cpu = 1;
            n = bin(o, ADD, 1, host(o, p.in[in], high, room), rest);
            o->n[n].flags |= NF_LIVE;
            return n;
        }
    }
    n = one(o, O_HOST, I64, a, 0);
    o->n[n].flags |= NF_LIVE;
    if (high) {
        U k = cst(o, I64, high);
        o->n[k].flags |= NF_LIVE;
        n = bin(o, ADD, 1, n, k);
        o->n[n].flags |= NF_LIVE;
    }
    return n;
}

static void select_from(Opt *o, U n);

static void addressing(Opt *o, U n, U size) {
    Node *p = &o->n[n];
    U a = p->in[0], off = (U)p->imm, exact = !size;
    if (!exact && !off && !from_cpu(o, a) && !(o->n[a].flags & NF_OFFSET) && !(is(o, a, O_PARAM) && !o->n[a].imm)) {
        p->form = F_INDEX;
        return;
    }
    U hi = 0, in_page = off & 0x3ffff, entry = 0;
    if (size == 8 && (in_page == 0x708 || in_page == 0x710) && is(o, a, ADD + WIDE) && !isk(o, o->n[a].in[1]) && from_cpu(o, a)) {
        hi = off - in_page + 0x708; /* tag and addend of a TLB entry: from one address */
        entry = 1;
    } else if (exact || (off & (size - 1)) || off / size > 4095) hi = exact || (off & (size - 1)) ? off : off & ~4095u;
    U room = 1u << 25;
    o->block = p->block;
    U h = host(o, a, hi, &room);
    p = &o->n[n];
    p->in[0] = h;
    p->imm = (p->imm & ~(W)UINT32_MAX) | (off - hi);
    p->form = F_BASE;
    if (entry) p->f1 = 1;
    select_from(o, h);
}

/* The vector lane that a scalar operand was taken from. */
static int lane_of(Opt *o, U x, U size, U *v) {
    Node *p = &o->n[x];
    if (p->type == F32 || p->type == F64 || p->type == V128) {
        *v = x;
        return 0;
    }
    if (p->count > 1) return -1;
    if (p->op == EXTRACT64 || (p->op == O_FD + 0x1b && size <= 2)) {
        *v = p->in[0];
        return (int)(p->op == EXTRACT64 ? p->imm << (3 - size) : p->imm << (2 - size));
    }
    return -1;
}

static void select_node(Opt *o, U n) {
    Node *p = &o->n[n];
    U op = p->op, wide, k, st, size;
    if ((size = memory_bytes(op, &st))) {
        if (st && (op == 0x37 || op == 0x36 || op == 0x3e) && is(o, p->in[1], EXTRACT64) && !o->n[p->in[1]].imm && o->n[p->in[1]].count == 1) {
            p->op = O_STOREV;
            p->f1 = op == 0x37 ? 3 : 2;
            p->in[1] = o->n[p->in[1]].in[0];
        } else if (st && isv(o, p->in[1], 0))
            p->absorb = 2;
        addressing(o, n, size);
        return;
    }
    if ((op > O_FD && op <= O_FD + 10) || (op >= O_FD + 0x54 && op <= O_FD + 0x5b) || (op > O_FE + 3 && op < O_POISON)) {
        addressing(o, n, 0);
        p = &o->n[n];
        if (op > O_FE + 3)
            for (U i = 1; i < p->nin; i++)
                if (isv(o, p->in[i], 0)) p->absorb |= 1u << i;
        return;
    }
    if (compares(op)) {
        if (op >= 0x5b) return;
        wide = op >= EQZ + CWIDE;
        k = op - (wide ? CWIDE : 0);
        Node *a = &o->n[p->in[0]];
        if (k <= NE && isv(o, p->in[1], 0) && a->op == AND + (wide ? WIDE : 0) && a->count == 1 && a->form <= F_SHIFT && a->form != F_NEG) {
            p->form = F_TST;
            p->absorb = 3;
            return;
        }
        U was = p->in[0];
        operand(o, n, wide, 0, 1);
        p = &o->n[n];
        if (p->form != F_RR && p->in[0] != was && k > NE) {
            static const uint8_t swap[] = {0, 0, 0, GT_S, GT_U, LT_S, LT_U, GE_S, GE_U, LE_S, LE_U};
            p->op = swap[k - EQZ] + (wide ? CWIDE : 0);
        }
        return;
    }
    if (op == O_NZCV) {
        wide = p->imm >> 4 & 1;
        Node *a = &o->n[p->in[0]];
        if ((p->imm & 15) == 3) return;
        if ((p->imm & 15) == 2) {
            p->nin = 1;
            if (a->op == AND + (wide ? WIDE : 0) && a->count == 1 && a->form <= F_SHIFT && a->form != F_NEG) p->form = F_TST, p->absorb = 1;
            return;
        }
        operand(o, n, wide, 0, 0);
        p = &o->n[n];
        if (p->form == F_NEG && isv(o, p->in[1], 0)) p->form = F_RR, p->absorb = 0;
        return;
    }
    if (op == 27) {
        if (is_test(o, p->in[2])) p->absorb = 4;
        if (p->type != I32 && p->type != I64) return;
        for (U i = 2; i--;) {
            Node *b = &o->n[p->in[i]];
            U kind = 0, w = p->type == I64 ? WIDE : 0;
            if (isv(o, p->in[i], 0)) {
                p->absorb |= 1u << i;
                continue;
            }
            if (p->f1) continue;
            if (b->op == O_CONST) kind = b->imm == 1 ? 1 : b->imm == (w ? UINT64_MAX : UINT32_MAX) ? 2 : 0;
            else if (b->count == 1 && b->op == ADD + w && isv(o, b->in[1], 1) && b->absorb == 2) kind = 5;
            else if (b->count == 1 && b->op == XOR + w && b->form == F_NOT && isk(o, b->in[1])) kind = 6;
            if (!kind) continue;
            p->f1 = (uint8_t)(kind | i << 3); /* 1 csinc, 2 csinv, with a register + 4; input i is the one */
            p->absorb |= 1u << i;
        }
        return;
    }
    if (op >= CLZ && op <= ROTR + WIDE) {
        wide = op >= CLZ + WIDE;
        U w = wide ? WIDE : 0, bits = wide ? 64 : 32;
        k = op - w;
        Node *a = &o->n[p->in[0]], *b = p->nin > 1 ? &o->n[p->in[1]] : NULL;
        W v = b ? b->imm : 0;
        int kb = b && b->op == O_CONST;
        if ((k == AND || k == OR) && !wide && a->bits == 1 && b->bits == 1 && !kb) { /* ccmp */
            U x = is_test(o, p->in[0]) && a->count == 1, y = is_test(o, p->in[1]) && b->count == 1;
            U simple_x = x && compares(a->op), simple_y = y && compares(b->op);
            if (x || y) {
                p->form = F_CHAIN;
                if (y && !simple_y) {
                    if (x && !simple_x) y = 0; /* one of them goes through a register */
                    else exchange(p), k = x, x = y, y = k;
                }
                p->absorb = (uint8_t)(x | y << 1);
                return;
            }
        }
        if (k == AND && kb && !(v & (v + 1)) && a->op == SHR_U + w && a->absorb == 2) { /* ubfx */
            U by = (U)o->n[a->in[1]].imm, len = (U)__builtin_popcountll(v);
            if (by + len > bits) len = bits - by;
            p->form = F_BITS;
            p->absorb = 3;
            ENC(n) = by << 16 | (by + len - 1) << 10;
            return;
        }
        if (k == XOR && kb && v == (wide ? UINT64_MAX : UINT32_MAX)) {
            p->form = F_NOT;
            p->absorb = 2;
            return;
        }
        if (k == OR && !kb) { /* extr */
            for (U i = 0; i < 2; i++) {
                a = &o->n[p->in[i]];
                b = &o->n[p->in[!i]];
                if (a->op == SHL + w && b->op == SHR_U + w && a->count == 1 && b->count == 1 && a->absorb == 2 && b->absorb == 2 &&
                    o->n[a->in[1]].imm + o->n[b->in[1]].imm == bits) {
                    U lsb = (U)o->n[b->in[1]].imm;
                    if (i) exchange(p);
                    p->form = F_EXTR;
                    p->absorb = 3;
                    ENC(n) = lsb << 10;
                    return;
                }
            }
            a = &o->n[p->in[0]];
            b = &o->n[p->in[1]];
        }
        if (k >= AND && k <= XOR && !kb)
            for (U i = 0; i < 2; i++) {
                if (is(o, p->in[!i], XOR + w) && o->n[p->in[!i]].form == F_NOT && o->n[p->in[!i]].absorb == 2 && isk(o, o->n[p->in[!i]].in[1]) &&
                    o->n[p->in[!i]].count == 1) {
                    if (i) exchange(p);
                    p->form = F_NOT;
                    p->absorb = 2;
                    return;
                }
            }
        if (k == ADD || k == SUB || (k >= AND && k <= XOR)) {
            operand(o, n, wide, k >= AND, k != SUB);
            p = &o->n[n];
            if (p->form == F_RR && !kb && (k == ADD || k == SUB))
                for (U i = 0; i < (k == ADD ? 2u : 1u); i++) {
                    b = &o->n[p->in[!i]];
                    if (b->op == MUL + w && b->count == 1) {
                        if (i) exchange(p);
                        p->form = F_MUL;
                        p->absorb = 2;
                        break;
                    }
                }
            if (k == SUB && isv(o, p->in[0], 0) && p->form != F_EXT && p->form != F_IMM && p->form != F_NEG) p->absorb |= 1;
            return;
        }
        if (k >= SHL && k <= SHR_U && kb) {
            U by = (U)v, r, s = bits - 1;
            p->absorb = 2;
            p->form = F_BITS;
            if (k == SHL) {
                r = -by & (bits - 1);
                s = bits - 1 - by;
                U len = a->op == AND + w && isk(o, a->in[1]) && a->absorb == 2 && !(o->n[a->in[1]].imm & (o->n[a->in[1]].imm + 1))
                            ? (U)__builtin_popcountll(o->n[a->in[1]].imm)
                        : a->op == ZEXT && wide ? 32
                                                : 0;
                if (len && (a->count == 1 || a->op == ZEXT)) {
                    if (len - 1 < s) s = len - 1;
                    p->absorb = 3;
                } else if (a->op == SEXT && wide && a->count == 1 && by <= 4)
                    p->absorb = 3, p->f1 = 1, s = 31; /* sbfiz */
            } else {
                r = by;
                if (a->op == SHL + w && a->absorb == 2) {
                    U up = (U)o->n[a->in[1]].imm;
                    r = (by - up) & (bits - 1);
                    s = bits - 1 - up;
                    p->absorb = 3;
                } else if (a->op == SEXT && wide && k == SHR_S && by < 32)
                    s = 31, p->absorb = 3;
            }
            ENC(n) = r << 16 | s << 10;
            return;
        }
        if (k == ROTR && kb) {
            p->absorb = 2;
            p->form = F_BITS;
            ENC(n) = v << 10;
        }
        return;
    }
    if (op >= O_FD && op < O_FE) {
        U v;
        k = op - O_FD;
        if ((k >= 0x6b && k <= 0x6d) || (k >= 0x8b && k <= 0x8d) || (k >= 0xab && k <= 0xad) || (k >= 0xcb && k <= 0xcd)) {
            if (isk(o, p->in[1])) p->absorb = 2, p->form = F_IMM;
        } else if (k >= 0x11 && k <= 0x14) {
            size = k & 1 ? 2 : 3;
            int lane = lane_of(o, p->in[0], size, &v);
            if (lane >= 0) p->form = F_LANE, p->in[0] = v, p->f1 = (uint8_t)lane;
        } else if (k == 0x1c || k == 0x1e || k == 0x20 || k == 0x22) {
            size = k == 0x1c || k == 0x20 ? 2 : 3;
            int lane = lane_of(o, p->in[1], size, &v);
            if (lane >= 0) p->form = F_LANE, p->in[1] = v, p->f1 = (uint8_t)lane;
            else if (isv(o, p->in[1], 0)) p->absorb = 2;
        } else if ((k == 0x17 || k == 0x1a) && isv(o, p->in[1], 0))
            p->absorb = 2;
    }
}

static void select_from(Opt *o, U n) { /* inputs first: an instruction absorbs only finished ones */
    if (o->reg[n]) return;
    o->reg[n] = 1;
    U k, *a = inputs(o, n, &k), phi = is(o, n, O_PHI);
    for (U j = 0; j < k && !phi; j++) select_from(o, a[j]);
    select_node(o, n);
}

static int implicit(Opt *o, U n) { /* made where it is wanted, without a register of its own */
    return o->n[n].op == O_CONST || o->n[n].op == O_BACK;
}

static U leaves(Opt *o, U n, U *out, U k) {
    Node *p = &o->n[n];
    U count, *a = inputs(o, n, &count);
    if (p->op == O_PHI) return k;
    for (U i = 0; i < count; i++) {
        if (a[i] == o->hx || a[i] == o->hc) continue;
        if (p->flags & NF_VAR) {
            if (!implicit(o, a[i])) out[k++] = a[i];
        } else if (p->absorb >> i & 1)
            k = leaves(o, a[i], out, k);
        else
            out[k++] = a[i];
        OCHECK(k < 24);
    }
    return k;
}

static U end_leaves(Opt *o, U b, U *out) {
    BB *p = &o->b[b];
    U count, *a = ends(o, b, &count), k = 0;
    if (p->term == T_SWITCH) return out[0] = p->cond, 1;
    if (p->term == T_BR) return is_test(o, p->cond) ? leaves(o, p->cond, out, 0) : (out[0] = p->cond, 1);
    for (U i = 0; i < count; i++)
        if (!implicit(o, a[i])) out[k++] = a[i];
    return k;
}

static void need(Opt *o, U n, U *top) {
    if (o->n[n].flags & NF_LIVE) return;
    o->n[n].flags |= NF_LIVE;
    o->work[(*top)++] = n;
}

/* Choose instruction forms. Afterwards only nodes that need a register are live, and the uses
 * are those of the registers. */
static void select_all(Opt *o) {
    U st, top = 0, l[24];
    for (U i = 2; i < o->nn; i++) {
        Node *p = &o->n[i];
        if ((p->flags & NF_LIVE) && memory_bytes(p->op, &st) && p->imm) o->n[p->in[0]].flags |= NF_OFFSET;
    }
    memset(o->reg, 0, MAX_NODES);
    for (U i = 2, n = o->nn; i < n; i++)
        if (o->n[i].flags & NF_LIVE) select_from(o, i);
    for (U i = 0; i < o->nn; i++) {
        o->n[i].flags &= ~NF_LIVE;
        if (o->n[i].op == O_PARAM && o->n[i].imm < 2) o->n[i].op = O_BACK;
    }
    for (U i = 2; i < o->nn; i++)
        if ((o->n[i].flags & NF_ROOT) && o->b[o->n[i].block].reach) need(o, i, &top);
    for (U i = 0; i < o->nrpo; i++) {
        U k = end_leaves(o, o->rpo[i], l);
        while (k--) need(o, l[k], &top);
    }
    o->nuse = 1;
    for (U i = 0; i < o->nn; i++) o->n[i].uses = o->n[i].count = 0;
    while (top) {
        U n = (U)o->work[--top], k;
        if (o->n[n].op == O_PHI) {
            U *a = inputs(o, n, &k);
            for (U j = 0; j < k; j++) {
                if (implicit(o, a[j])) continue;
                need(o, a[j], &top);
                use(o, a[j], n, j);
            }
            continue;
        }
        k = leaves(o, n, l, 0);
        for (U j = 0; j < k; j++) {
            need(o, l[j], &top);
            use(o, l[j], n, j);
        }
    }
    for (U i = 0; i < o->nrpo; i++) {
        U k = end_leaves(o, o->rpo[i], l);
        while (k--) use(o, l[k], ENDS + o->rpo[i], k);
    }
}

/* ---- place ---- */

static int floats(const Node *p) {
    return !(p->flags & NF_PIN) && p->op != O_PHI && p->op != O_PARAM;
}

enum { PLACED = 1, EARLY = 2 };

static U earliest(Opt *o, U n, uint8_t *seen, U *early) {
    if (!floats(&o->n[n])) return o->n[n].block;
    if (seen[n] & EARLY) return early[n];
    seen[n] |= EARLY;
    U l[24], k = leaves(o, n, l, 0), b = 1;
    if (o->raised && o->n[n].op >= 0x5b && o->n[n].op <= 0x66) b = o->n[n].block; /* it may set a flag */
    if (o->raised && o->n[n].op == O_NZCV && (o->n[n].imm & 15) == 3) b = o->n[n].block;
    while (k--) {
        U c = earliest(o, l[k], seen, early);
        if (o->b[c].depth > o->b[b].depth) b = c;
    }
    return early[n] = b;
}

static U latest(Opt *o, U n, uint8_t *seen, U *early) {
    Node *p = &o->n[n];
    if (!floats(p) || (seen[n] & PLACED)) return p->block;
    seen[n] |= PLACED;
    U at = 0;
    for (U u = p->uses; u; u = o->use[u].next) {
        Use *q = &o->use[u];
        if (!(q->user & ENDS) && o->n[q->user].op != O_PHI) latest(o, q->user, seen, early);
        U b = before_stores(o, n, use_block(o, q));
        at = at ? common(o, at, b) : b;
    }
    if (!at) at = p->block;
    U best = at, top = earliest(o, n, seen, early);
    for (U b = at;; b = o->b[b].idom) {
        if (o->b[b].freq < o->b[best].freq * 0.99f && !((p->flags & NF_XLOAD) && o->b[b].tail >= 2)) best = b;
        if (b == top || b == 1) break;
    }
    return p->block = best;
}

/* Put node n, and the floating nodes of the same block it needs, into the order. */
static void put(Opt *o, U n, uint8_t *done) {
    if (done[n]) return;
    done[n] = 1;
    U l[24], k = leaves(o, n, l, 0);
    for (U j = 0; j < k; j++)
        if (floats(&o->n[l[j]]) && o->n[l[j]].block == o->n[n].block) put(o, l[j], done);
    o->order[o->norder++] = n;
}

static void place(Opt *o) {
    uint8_t *seen = o->reg;
    U *early = o->web, *head = o->slot, *next = o->node_of, l[24];
    memset(seen, 0, o->nn);
    for (U i = 2; i < o->nn; i++)
        if (o->n[i].flags & NF_LIVE) latest(o, i, seen, early);
    /* Buckets: what floats into each block. */
    memset(head, 0, o->nbb * sizeof(U));
    for (U i = o->nn; --i >= 2;)
        if ((o->n[i].flags & NF_LIVE) && floats(&o->n[i])) next[i] = head[o->n[i].block], head[o->n[i].block] = i;
    memset(seen, 0, o->nn);
    o->norder = 0;
    /* Blocks keep the pinned nodes in program order; the others come where they are first needed. */
    for (U r = 0; r < o->nrpo; r++) {
        U b = o->rpo[r], k;
        BB *p = &o->b[b];
        p->order = o->norder;
        for (U i = head[b]; i; i = next[i]) /* loads of struct x, before anything stores to it */
            if (o->n[i].flags & NF_XLOAD) put(o, i, seen);
        for (U i = p->first; i < p->last; i++)
            if ((o->n[i].flags & (NF_LIVE | NF_PIN)) == (NF_LIVE | NF_PIN) && o->n[i].block == b) put(o, i, seen);
        for (U i = head[b]; i; i = next[i]) {
            U later = 0;
            for (U u = o->n[i].uses; u && !later; u = o->use[u].next)
                later = use_block(o, &o->use[u]) != b || !(o->use[u].user & ENDS);
            if (later) put(o, i, seen);
        }
        k = end_leaves(o, b, l);
        for (U j = 0; j < k; j++)
            if (floats(&o->n[l[j]]) && o->n[l[j]].block == b) put(o, l[j], seen);
        for (U i = head[b]; i; i = next[i]) put(o, i, seen);
        o->order[o->norder++] = ENDS + b;
        p->norder = o->norder - p->order;
    }
}

/* ---- allocate ---- */

/* x7, x16, x17, q7, q30 and q31 stay free for instruction sequences; x18 is the system's,
 * x27 and x28 the kernel's. */
/* x25 is not here: the outer JIT keeps its native stack limit there across calls. */
static const uint8_t pool_g[] = {8, 9, 10, 11, 12, 13, 14, 15, 4, 5, 6, 3, 2, 1, 0, 19, 20, 21, 22, 23, 24, 26};
static const uint8_t pool_v[] = {16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 0, 1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15};
enum { NG = sizeof pool_g, NV = sizeof pool_v };

static U is_vector(const Node *p) {
    return p->type == V128 || p->type == F32 || p->type == F64;
}

#define BIT(set, v) ((set)[(v) / 64] >> ((v) % 64) & 1)
#define SET(set, v) ((set)[(v) / 64] |= 1ull << ((v) % 64))
#define CLEAR(set, v) ((set)[(v) / 64] &= ~(1ull << ((v) % 64)))
#define LIVE_IN(block) (o->live + (size_t)o->b[block].rpo * o->words)

static U phi_input(Opt *o, U phi, U e) { /* what a phi takes over edge e */
    U i = 0;
    EACH_EDGE(j, o->b[o->n[phi].block].preds) {
        if (j == e) break;
        i++;
    }
    return o->args[o->n[phi].in[0] + i];
}

static void live_out(Opt *o, U b, W *out) {
    BB *p = &o->b[b];
    memset(out, 0, o->words * sizeof(W));
    for (U i = 0; i < nsucc(p); i++) {
        U e = succ(o, p)[i], to = o->e[e].to;
        W *in = LIVE_IN(to);
        for (U j = 0; j < o->words; j++) out[j] |= in[j];
        for (U n = o->b[to].first; n < o->b[to].last && o->n[n].op == O_PHI; n++) {
            if (!(o->n[n].flags & NF_LIVE)) continue;
            U a = phi_input(o, n, e);
            if (!implicit(o, a)) SET(out, (U)o->n[a].vreg);
        }
    }
}

static U item_leaves(Opt *o, U item, U *l) {
    return item & ENDS ? end_leaves(o, item - ENDS, l) : leaves(o, item, l, 0);
}

static U by_location(Opt *o, U item) { /* calls and returns take their operands from anywhere */
    return item & ENDS ? o->b[item - ENDS].term != T_BR && o->b[item - ENDS].term != T_SWITCH : (o->n[item].flags & NF_VAR) != 0;
}

/* Values are spilled by group: all that one guest register is during one loop, so that blocks
 * agree on what is in memory. The victims are the groups with the fewest uses for their length. */
static void spill_one(Opt *o, U n, W *live, U *count) {
    if (o->spilled[n]) return;
    o->spilled[n] = 1;
    U v = (U)o->n[n].vreg;
    if (BIT(live, v)) CLEAR(live, v), count[is_vector(&o->n[n])]--;
}

static void relieve(Opt *o, W *live, U *count, U cls, U limit, U extra, const U *keep, U nkeep) {
    while (count[cls] + extra > limit) {
        U best = 0, alone = 0;
        float least = 0;
        for (U pass = 0; pass < 2 && !best; pass++) {
            alone = pass;
            for (U j = 0; j < o->words; j++)
                for (W w = live[j]; w; w &= w - 1) {
                    U v = j * 64 + (U)__builtin_ctzll(w), n = o->node_of[v], kept = 0;
                    if (is_vector(&o->n[n]) != cls) continue;
                    for (U i = 0; i < nkeep; i++) kept |= pass ? keep[i] == n : o->group[keep[i]] == o->group[n];
                    if (kept) continue;
                    float f = o->cost[o->group[n]];
                    if (!best || f < least) best = n, least = f;
                }
        }
        OCHECK(best);
        if (alone) spill_one(o, best, live, count);
        else
            for (U n = o->group[best]; n; n = o->member[n]) spill_one(o, n, live, count);
    }
}

static void spill_all(Opt *o) {
    W *live = o->work;
    U l[24];
    for (U r = o->nrpo; r--;) {
        U b = o->rpo[r], count[2] = {0, 0};
        BB *p = &o->b[b];
        live_out(o, b, live);
        for (U j = 0; j < o->words; j++)
            for (W w = live[j]; w; w &= w - 1) {
                U v = j * 64 + (U)__builtin_ctzll(w), n = o->node_of[v];
                if (o->spilled[n]) CLEAR(live, v);
                else count[is_vector(&o->n[n])]++;
            }
        relieve(o, live, count, 0, NG, 0, NULL, 0);
        relieve(o, live, count, 1, NV, 0, NULL, 0);
        for (U i = p->order + p->norder; i-- > p->order;) {
            U item = o->order[i], k = item_leaves(o, item, l), temps[2] = {0, 0}, loose = by_location(o, item);
            if (!(item & ENDS) && o->n[item].vreg >= 0) {
                U v = (U)o->n[item].vreg, cls = is_vector(&o->n[item]);
                if (BIT(live, v)) CLEAR(live, v), count[cls]--;
                relieve(o, live, count, cls, cls ? NV : NG, 1, NULL, 0);
            }
            for (U j = 0; j < k; j++) {
                U n = l[j], v = (U)o->n[n].vreg, cls = is_vector(&o->n[n]);
                if (o->spilled[n]) temps[cls] += !loose;
                else if (!BIT(live, v)) SET(live, v), count[cls]++;
            }
            relieve(o, live, count, 0, NG, temps[0], l, k);
            relieve(o, live, count, 1, NV, temps[1], l, k);
        }
        for (U n = p->first; n < p->last && o->n[n].op == O_PHI; n++)
            if ((o->n[n].flags & NF_LIVE) && !o->spilled[n] && !BIT(live, (U)o->n[n].vreg))
                SET(live, (U)o->n[n].vreg), count[is_vector(&o->n[n])]++;
        relieve(o, live, count, 0, NG, 0, NULL, 0);
        relieve(o, live, count, 1, NV, 0, NULL, 0);
    }
}

typedef struct {
    uint32_t busy[2];
    W slots[2][(MAX_LOCALS + MAX_SLOTS) / 64 + 1];
    float owner[2][32];
    uint8_t home[MAX_LOCALS + 1]; /* 1 + the register a local likes to be in */
    U holds[2][32], turn; /* spilled values that are still in a register */
} Colours;

static U pick(Opt *o, U n, U cls, Colours *x) {
    U l = o->n[n].local, r = l ? x->home[l] : 0;
    if (!r || (x->busy[cls] >> (r - 1) & 1)) {
        const uint8_t *pool = cls ? pool_v : pool_g;
        float least = 0;
        r = 0;
        for (U i = 0; i < (cls ? (U)NV : (U)NG); i++)
            if (!(x->busy[cls] >> pool[i] & 1) && (!r || x->owner[cls][pool[i]] < least)) r = pool[i] + 1u, least = x->owner[cls][pool[i]];
        OCHECK(r);
        if (l && !x->home[l]) x->home[l] = (uint8_t)r, x->owner[cls][r - 1] += o->cost[o->group[n]] + 1e-6f;
    }
    o->used[cls] |= 1u << (r - 1);
    x->holds[cls][r - 1] = 0;
    return r - 1;
}

static void pick_slot(Opt *o, U n, U cls, Colours *x) {
    U l = o->n[n].local;
    if (!l || BIT(x->slots[cls], l)) {
        l = o->c->nlocal + 1;
        while (BIT(x->slots[cls], l)) l++;
        OCHECK(l < MAX_LOCALS + MAX_SLOTS);
    }
    o->slot[n] = l;
    o->slot_of[cls][l] = 1;
}

static void define(Opt *o, U n, Colours *x, U stays) {
    U cls = is_vector(&o->n[n]);
    if (o->spilled[n]) {
        if (implicit(o, n)) return;
        pick_slot(o, n, cls, x);
        if (stays) SET(x->slots[cls], o->slot[n]);
        if (o->n[n].op == O_PHI || o->n[n].op == O_PARAM) return;
    }
    o->reg[n] = (uint8_t)pick(o, n, cls, x);
    if (stays && !o->spilled[n]) x->busy[cls] |= 1u << o->reg[n];
    if (stays && o->spilled[n]) x->holds[cls][o->reg[n]] = n;
}

/* Groups, what their uses cost, and how long they live. */
static void group_values(Opt *o) {
    U nl = o->c->nlocal + 1, nloop = 0, *first = o->web, *loop = o->slot;
    for (U i = 0; i < o->nrpo; i++)
        if (o->b[o->rpo[i]].loop == o->rpo[i]) loop[o->rpo[i]] = ++nloop;
    OCHECK(nl * (nloop + 1) <= MAX_NODES);
    memset(first, 0, nl * (nloop + 1) * sizeof(U));
    for (U v = 0; v < o->nvreg; v++) {
        U n = o->node_of[v];
        Node *p = &o->n[n];
        if (p->op == O_PARAM) p->local = (U)p->imm + 1;
        for (U u = p->uses; u && !p->local; u = o->use[u].next)
            if (!(o->use[u].user & ENDS) && o->n[o->use[u].user].op == O_PHI) p->local = o->n[o->use[u].user].local;
        float c = p->op == O_PHI || p->op == O_PARAM ? 0 : o->b[p->block].freq;
        for (U u = p->uses; u; u = o->use[u].next)
            if (o->use[u].user & ENDS || o->n[o->use[u].user].op != O_PHI) c += o->b[use_block(o, &o->use[u])].freq;
        if (p->op == O_CONST) c *= 0.3f;
        U g = n;
        o->member[n] = 0;
        if (p->local && p->op != O_CONST) {
            U at = p->local + nl * (o->b[p->block].loop ? loop[o->b[p->block].loop] : 0);
            if (first[at]) {
                g = first[at];
                o->member[n] = o->member[g];
                o->member[g] = n;
            } else
                first[at] = n;
        }
        o->group[n] = g;
        if (g == n) o->cost[n] = c, o->len[n] = 4;
        else o->cost[g] += c, o->len[g] += 4;
    }
    for (U i = 0; i < o->nrpo; i++) {
        W *in = LIVE_IN(o->rpo[i]);
        float size = (float)o->b[o->rpo[i]].norder;
        for (U j = 0; j < o->words; j++)
            for (W w = in[j]; w; w &= w - 1) o->len[o->group[o->node_of[j * 64 + (U)__builtin_ctzll(w)]]] += size;
    }
    for (U v = 0; v < o->nvreg; v++) {
        U n = o->node_of[v];
        if (o->group[n] == n) o->cost[n] /= o->len[n];
    }
}

static void allocate(Opt *o) {
    U l[24];
    o->nvreg = 0;
    memset(o->spilled, 0, o->nn);
    for (U i = 2; i < o->nn; i++) {
        Node *p = &o->n[i];
        p->vreg = -1;
        if (!(p->flags & NF_LIVE) || p->type == VOID || !p->type) continue;
        p->vreg = (int)o->nvreg;
        o->node_of[o->nvreg++] = i;
    }
    o->words = (o->nvreg + 63) / 64;
    OCHECK((size_t)o->words * o->nrpo <= MAX_STATE / 2 && o->words * 4 < MAX_ARGS);
    memset(o->live, 0, (size_t)o->words * o->nrpo * sizeof(W));
    W *t = o->work;
    for (U changed = 1; changed;) {
        changed = 0;
        for (U r = o->nrpo; r--;) {
            U b = o->rpo[r];
            BB *p = &o->b[b];
            live_out(o, b, t);
            for (U i = p->order + p->norder; i-- > p->order;) {
                U item = o->order[i], k = item_leaves(o, item, l);
                if (!(item & ENDS) && o->n[item].vreg >= 0) CLEAR(t, (U)o->n[item].vreg);
                while (k--) SET(t, (U)o->n[l[k]].vreg);
            }
            for (U n = p->first; n < p->last && o->n[n].op == O_PHI; n++)
                if (o->n[n].vreg >= 0) CLEAR(t, (U)o->n[n].vreg);
            W *in = LIVE_IN(b);
            for (U j = 0; j < o->words; j++)
                if (t[j] & ~in[j]) in[j] |= t[j], changed = 1;
        }
    }
    group_values(o);
    spill_all(o);

    static _Thread_local Colours x;
    memset(&x, 0, sizeof x);
    memset(o->slot, 0, o->nn * sizeof(U));
    for (U cls = 0; cls < 2; cls++) memset(o->slot_of[cls], 0, (MAX_LOCALS + MAX_SLOTS) * sizeof(U));
    o->used[0] = o->used[1] = o->ntemps = 0;
    for (U n = 2; n < o->nn; n++)
        if (o->n[n].op == O_PARAM && o->n[n].vreg >= 0) {
            o->reg[n] = (uint8_t)o->n[n].imm;
            o->used[0] |= 1u << o->reg[n];
            x.home[o->n[n].local] = o->reg[n] + 1;
            x.owner[0][o->reg[n]] += o->cost[o->group[n]];
            if (o->spilled[n]) pick_slot(o, n, 0, &x);
        }
    for (U r = 0; r < o->nrpo; r++) {
        U b = o->rpo[r];
        BB *p = &o->b[b];
        W *in = LIVE_IN(b), *live = t;
        x.busy[0] = x.busy[1] = 0;
        memset(x.slots, 0, sizeof x.slots);
        memset(x.holds, 0, sizeof x.holds);
        for (U j = 0; j < o->words; j++)
            for (W w = in[j]; w; w &= w - 1) {
                U n = o->node_of[j * 64 + (U)__builtin_ctzll(w)], cls = is_vector(&o->n[n]);
                if (!o->spilled[n]) x.busy[cls] |= 1u << o->reg[n];
                else if (!implicit(o, n)) SET(x.slots[cls], o->slot[n]);
            }
        /* Where values die. */
        live_out(o, b, live);
        for (U i = p->order + p->norder; i-- > p->order;) {
            U item = o->order[i], k = item_leaves(o, item, l), mask = 0;
            if (!(item & ENDS) && o->n[item].vreg >= 0) {
                if (!BIT(live, (U)o->n[item].vreg)) mask |= 1u << 31;
                CLEAR(live, (U)o->n[item].vreg);
            }
            for (U j = 0; j < k; j++)
                if (!BIT(live, (U)o->n[l[j]].vreg)) {
                    mask |= 1u << j;
                    SET(live, (U)o->n[l[j]].vreg);
                }
            o->kills[i] = mask;
        }
        for (U n = p->first; n < p->last && o->n[n].op == O_PHI; n++)
            if (o->n[n].vreg >= 0) define(o, n, &x, 1);
        for (U i = p->order; i < p->order + p->norder; i++) {
            U item = o->order[i], k = item_leaves(o, item, l);
            uint32_t taken[2] = {x.busy[0], x.busy[1]};
            o->temp_at[i] = o->ntemps;
            if (!by_location(o, item))
                for (U j = 0; j < k; j++) {
                    if (!o->spilled[l[j]]) continue;
                    U cls = is_vector(&o->n[l[j]]), dup = 0, reg = 0;
                    for (U z = o->temp_at[i]; z < o->ntemps; z++) dup |= o->temps[z].node == l[j];
                    if (dup) continue;
                    OCHECK(o->ntemps < MAX_ARGS);
                    const uint8_t *pool = cls ? pool_v : pool_g;
                    U size = cls ? NV : NG, fresh = 1;
                    for (U z = 0; z < size && !reg; z++)
                        if (x.holds[cls][pool[z]] == l[j] && !(taken[cls] >> pool[z] & 1)) reg = pool[z] + 1u, fresh = 0;
                    for (U pass = 0; pass < 2; pass++)
                        for (U z = 0; z < size && !reg; z++) {
                            U at = pool[(z + x.turn) % size];
                            if (!(taken[cls] >> at & 1) && (pass || !x.holds[cls][at])) reg = at + 1u;
                        }
                    OCHECK(reg);
                    if (fresh) x.turn++, x.holds[cls][reg - 1] = l[j];
                    o->temps[o->ntemps].fresh = (uint8_t)fresh;
                    taken[cls] |= 1u << (reg - 1);
                    o->used[cls] |= 1u << (reg - 1);
                    o->temps[o->ntemps].node = l[j];
                    o->temps[o->ntemps++].reg = (uint8_t)(reg - 1);
                }
            for (U j = 0; j < k; j++)
                if (o->kills[i] >> j & 1) {
                    U cls = is_vector(&o->n[l[j]]);
                    if (!o->spilled[l[j]]) x.busy[cls] &= ~(1u << o->reg[l[j]]);
                    else if (!implicit(o, l[j])) CLEAR(x.slots[cls], o->slot[l[j]]);
                }
            if (!(item & ENDS) && o->n[item].vreg >= 0) define(o, item, &x, !(o->kills[i] >> 31));
        }
    }
    o->temp_at[o->norder] = o->ntemps;
    o->nslots = 0;
    for (U cls = 2; cls--;) /* vectors first: they are aligned */
        for (U i = 0; i < MAX_LOCALS + MAX_SLOTS; i++)
            if (o->slot_of[cls][i]) o->slot_of[cls][i] = o->nslots, o->nslots += 1 + cls;
}

/* ---- write ---- */

static U R(Opt *o, U n) { /* the register that holds n at this instruction */
    if (n == o->hx) return 29;
    if (n == o->hc) return 30;
    if (o->spilled[n]) {
        for (U i = o->tmp_first; i < o->tmp_n; i++)
            if (o->temps[i].node == n) return o->temps[i].reg;
        OCHECK(0);
    }
    if (isk(o, n) && o->n[n].vreg < 0) {
        OCHECK(!o->n[n].imm);
        return 31;
    }
    OCHECK(o->n[n].vreg >= 0);
    return o->reg[n];
}

static U RZ(Opt *o, U n, U i) { /* input i of n; a constant 0 that n absorbed is xzr, also if others have it in a register */
    U a = o->n[n].in[i];
    return (o->n[n].absorb >> i & 1) && isv(o, a, 0) ? 31 : R(o, a);
}

static U slot_at(Opt *o, U n) { /* in words from sp */
    return o->save_area + o->slot_of[is_vector(&o->n[n])][o->slot[n]];
}

static void slot_access(Opt *o, U n, U reg, int get) {
    Compiler *c = o->c;
    if (get && isk(o, n)) literal(c, reg, o->n[n].imm);
    else if (get && is(o, n, O_BACK)) emit(c, rr(0xcb000000, reg, 29 + (U)o->n[n].imm, 27));
    else if (is_vector(&o->n[n])) vector_io(c, reg, slot_at(o, n), get);
    else slot_io(c, reg, slot_at(o, n), get);
}

/* The register under an absorbed shift or extension. */
static U under(Opt *o, U n) {
    Node *p = &o->n[o->n[n].in[1]];
    if (o->n[n].form == F_EXT && p->op == SHL + WIDE) p = &o->n[p->in[0]];
    return R(o, p->in[0]);
}

static U word_of(Opt *o, U n) { /* sf */
    U op = o->n[n].op;
    return (compares(op) ? op >= EQZ + CWIDE : op == O_NZCV ? o->n[n].imm >> 4 & 1 : op >= CLZ + WIDE) ? 1u << 31 : 0;
}

/* a <op> second operand, for the encodings of add and sub (0x0b000000), or logical ones. */
static void operate(Opt *o, U base, U n, U d, U a) {
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U e = (U)ENC(n), logical = (base & 0x1f000000) == 0x0a000000;
    switch (p->form) {
    case F_IMM:
        emit(c, (base ^ (logical ? 0x18000000 : 0x1a000000)) | e | a << 5 | d);
        break;
    case F_NEG:
        emit(c, (base ^ 0x5a000000) | e | a << 5 | d);
        break;
    case F_SHIFT:
    case F_EXT:
        emit(c, rr(base | e | (p->form == F_EXT ? 1u << 21 : 0), d, a, under(o, n)));
        break;
    case F_NOT:
        emit(c, rr(base | 1u << 21, d, a, R(o, o->n[p->in[1]].in[0])));
        break;
    default:
        emit(c, rr(base, d, a, R(o, p->in[1])));
    }
}

static const uint8_t int_cc[] = {0, 0, 1, 11, 3, 12, 8, 13, 9, 10, 2};
static const uint8_t float_cc[] = {0, 1, 4, 12, 9, 10};

static void and_flags(Opt *o, U n, U d) { /* ands d, ... for an absorbed AND */
    U sf = word_of(o, n);
    operate(o, sf | 0x6a000000, n, d, R(o, o->n[n].in[0]));
}

static void check(Opt *o, U ok, U code) { /* trap unless condition ok holds; the trap is at the end */
    OCHECK(o->ntraps < 4096);
    o->traps[o->ntraps].at = o->c->n;
    o->traps[o->ntraps++].code = code;
    emit(o->c, 0x54000000 | (ok ^ 1));
}

static U test(Opt *o, U n, U absorbed);

/* Whether the comparison at `at` only repeats one just before it, with nothing but reads of the flags in between. */
static int flags_hold(Opt *o, U at) {
    const U *w = o->c->words, cmp = w[at];
    for (U i = at; i-- > o->block_start && at - i < 8;) {
        if (w[i] == cmp) return 1;
        if ((w[i] & ~31u) != 0xd53b4200 && (w[i] & 0x1fe00000) != 0x1a800000) return 0;
        if ((w[i] & 31) == (cmp >> 5 & 31) || (w[i] & 31) == (cmp >> 16 & 31)) return 0;
    }
    return 0;
}

static U second_test(Opt *o, U n, U absorbed, U cond, U want) {
    /* ccmp: test n if cond holds, else leave flags for which the result is `want` */
    static const uint8_t yes[] = {4, 0, 2, 0, 8, 0, 1, 0, 2, 0, 0, 8, 0, 4};
    Compiler *c = o->c;
    Node *p = &o->n[n];
    if (!absorbed) {
        emit(c, 0x7a400800 | cond << 12 | R(o, n) << 5 | (want ? 0 : 4));
        return 1;
    }
    U op = p->op;
    if (op >= 0x5b) {
        U wide = op >= 97, cc = p->imm ? 6 : float_cc[(op - 91) % 6];
        emit(c, rr(0x1e200400 | wide << 22 | cond << 12 | yes[want ? cc : cc ^ 1], 0, R(o, p->in[0]), R(o, p->in[1])));
        return cc;
    }
    U sf = word_of(o, n), cc = int_cc[op - EQZ - (sf ? CWIDE : 0)], bits = yes[want ? cc : cc ^ 1], b, a;
    W v = isk(o, p->in[1]) ? o->n[p->in[1]].imm : 0;
    if (p->form == F_TST) {
        U q = p->in[0];
        operate(o, sf | 0x0a000000, q, 17, R(o, o->n[q].in[0]));
        emit(c, sf | 0x7a400800 | cond << 12 | 17 << 5 | bits);
        return cc;
    }
    a = R(o, p->in[0]);
    if (p->form == F_IMM && v < 32) {
        emit(c, sf | 0x7a400800 | (U)v << 16 | cond << 12 | a << 5 | bits);
        return cc;
    }
    if (p->form == F_NEG && (sf ? -v : (U)-v) < 32) {
        emit(c, sf | 0x3a400800 | (U)(sf ? -v : (U)-v) << 16 | cond << 12 | a << 5 | bits);
        return cc;
    }
    b = 17;
    if (p->form == F_IMM || p->form == F_NEG) literal(c, 17, v);
    else if (p->form == F_SHIFT) emit(c, rr(sf | 0x2a0003e0 | (U)ENC(n), 17, 31, under(o, n)));
    else if (p->form == F_EXT) {
        U e = (U)ENC(n), by = e >> 10 & 7;
        emit(c, (e >> 13 == 2 ? 0xd3400000 : 0x93400000) | ((-by & 63) << 16) | 31 << 10 | under(o, n) << 5 | 17);
    } else
        b = R(o, p->in[1]);
    emit(c, rr(sf | 0x7a400000 | cond << 12 | bits, 0, a, b));
    return cc;
}

/* Set the flags from node n; the condition under which it is true. */
static U test(Opt *o, U n, U absorbed) {
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U op = p->op;
    if (!absorbed) {
        emit(c, 0x7100001f | R(o, n) << 5);
        return 1;
    }
    if (compares(op)) {
        if (op >= 0x5b) {
            emit(c, rr(0x1e202000 | (U)(op >= 97) << 22, 0, R(o, p->in[0]), R(o, p->in[1])));
            return p->imm ? 6 : float_cc[(op - 91) % 6];
        }
        U sf = word_of(o, n), at = c->n;
        if (p->form == F_TST) and_flags(o, p->in[0], 31);
        else operate(o, sf | 0x6b000000, n, 31, R(o, p->in[0]));
        if (c->n == at + 1 && flags_hold(o, at)) c->n--;
        return int_cc[op - EQZ - (sf ? CWIDE : 0)];
    }
    if (op == O_CCOF) {
        emit(c, 0xd51b4200 | R(o, p->in[0]));
        return (U)p->imm;
    }
    if (p->form == F_CHAIN) {
        U first = test(o, p->in[0], p->absorb & 1);
        return op == AND ? second_test(o, p->in[1], p->absorb >> 1 & 1, first, 0)
                         : second_test(o, p->in[1], p->absorb >> 1 & 1, first ^ 1, 1);
    }
    U k = op - O_FD, a = R(o, p->in[0]);
    OCHECK(op > O_FD);
    if (k != 0x53) {
        emit(c, 0x4e209800 | ((k - 0x63) >> 5) << 22 | a << 5 | 7); /* cmeq #0 */
        a = 7;
    }
    emit(c, rr(0x6ea0a400, 7, a, a)); /* umaxp */
    emit(c, 0x9e6600f1);              /* fmov x17, d7 */
    cmpimm(c, 17, 0, 0x80000000);
    return k == 0x53;
}

static void vmove(Opt *o, U d, U a) {
    vector_move(o->c, d, a);
}

static void write_vector(Opt *o, U n, U d) {
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U k = p->op - O_FD;
    VecOp op = k < 256 ? vec_ops[k] : (VecOp)OTHER;
    if (k == 0x13 || k == 0x14) op.form = VF_OTHER;
    if (op.form == VF_UNARY) {
        emit(c, op.word | R(o, p->in[0]) << 5 | d);
        return;
    }
    if (op.form >= VF_BINARY) {
        U a = R(o, p->in[0]), b = R(o, p->in[1]);
        emit(c, op.form == VF_SWAPPED ? rr(op.word, d, b, a) : rr(op.word, d, a, b));
        if (op.form == VF_INVERTED) emit(c, 0x6e205800 | d << 5 | d);
        return;
    }
    if (k == 13) {
        W v[2] = {p->imm, p->imm2};
        shuffle(c, d, R(o, p->in[0]), R(o, p->in[1]), (const uint8_t *)v);
        return;
    }
    if (k >= 15 && k <= 20) {
        U size = k == 15 ? 0 : k == 16 ? 1 : k & 1 ? 2 : 3, a = R(o, p->in[0]);
        emit(c, (p->form == F_LANE ? 0x4e000400 : 0x4e000c00) | element(p->form == F_LANE ? p->f1 : 0, size) | a << 5 | d);
        return;
    }
    if (k >= 21 && k <= 34) {
        static const uint8_t sizes[] = {0, 0, 0, 1, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3};
        U size = sizes[k - 21], lane = element((U)p->imm, size), a = R(o, p->in[0]);
        if (p->nin == 2) {
            U from = p->form == F_LANE ? R(o, p->in[1]) : RZ(o, n, 1), real = p->form == F_LANE;
            if (real && from == d && d != a) {
                vmove(o, 7, from);
                from = 7;
            }
            vmove(o, d, a);
            emit(c, (real ? 0x6e000400 | (U)p->f1 << (11 + size) : 0x4e001c00) | lane | from << 5 | d);
        } else if (k >= 31)
            emit(c, 0x5e000400 | lane | a << 5 | d);
        else if (k == 29 && !p->imm)
            emit(c, 0x9e660000 | a << 5 | d); /* fmov */
        else
            emit(c, (k == 21 || k == 24 ? 0x0e002c00 : size == 3 ? 0x4e003c00 : 0x0e003c00) | lane | a << 5 | d);
        return;
    }
    if (k == 0x6b || k == 0x6c || k == 0x6d || k == 0x8b || k == 0x8c || k == 0x8d || k == 0xab || k == 0xac || k == 0xad ||
        k == 0xcb || k == 0xcc || k == 0xcd) {
        U size = (k - 0x6b) >> 5, kind = (k - 0x6b) & 31, bits = 8u << size, a = R(o, p->in[0]);
        U by = p->form == F_IMM ? (U)o->n[p->in[1]].imm & (bits - 1) : bits;
        if (by == bits) {
            emit(c, 0x12000011 | (2 + size) << 10 | R(o, p->in[1]) << 5);
            if (kind) emit(c, 0x4b1103f1);
            emit(c, 0x4e000c00 | element(0, size) | 17 << 5 | 7);
            emit(c, rr((kind == 2 ? 0x6e204400 : 0x4e204400) | size << 22, d, a, 7));
        } else if (!by)
            vmove(o, d, a);
        else if (!kind)
            emit(c, 0x4f005400 | (bits + by) << 16 | a << 5 | d);
        else
            emit(c, (kind == 1 ? 0x4f000400 : 0x6f000400) | (2 * bits - by) << 16 | a << 5 | d);
        return;
    }
    if (k >= 0xfc && k < 256) {
        U a = R(o, p->in[0]), uns = (k & 1) << 29;
        if (k < 0xfe) {
            emit(c, 0x4ee1b800 | uns | a << 5 | d);
            emit(c, (uns ? 0x2ea14800 : 0x0ea14800) | d << 5 | d);
        } else {
            emit(c, 0x0f20a400 | uns | a << 5 | d);
            emit(c, 0x4e61d800 | uns | d << 5 | d);
        }
        return;
    }
    U a = R(o, p->in[0]), b = R(o, p->in[1]);
    if (k == 0x52 || k > 255) {
        U z = R(o, p->in[2]);
        if (k > 255) {
            U to = z != d && (a == d || b == d) ? 7 : d, word = k & 1 ? 0x4e20cc00 : 0x4ea0cc00;
            vmove(o, to, z);
            emit(c, rr(word | (k >= 0x107) << 22, to, a, b));
            vmove(o, d, to);
        } else if (d == z)
            emit(c, rr(0x6e601c00, d, a, b));
        else if (d == b)
            emit(c, rr(0x6ea01c00, d, a, z));
        else {
            vmove(o, d, a);
            emit(c, rr(0x6ee01c00, d, b, z));
        }
    } else if (k == 0x65 || k == 0x66 || k == 0x85 || k == 0x86) {
        U word = (k & 1 ? 0x0e214800 : 0x2e212800) | (k >> 7) << 22, to = d == b ? 7 : d;
        emit(c, word | a << 5 | to);
        emit(c, word | 1u << 30 | b << 5 | to);
        vmove(o, d, to);
    } else if (k == 0xba) {
        emit(c, rr(0x0e60c000, 30, a, b));
        emit(c, rr(0x4e60c000, 31, a, b));
        emit(c, rr(0x4ea0bc00, d, 30, 31));
    } else if (k == 0xd5) {
        emit(c, 0x4ea00800 | b << 5 | 7);
        emit(c, rr(0x4ea09c00, 7, 7, a));
        emit(c, 0x6ea02800 | 7 << 5 | 7);
        emit(c, 0x4f605400 | 7 << 5 | 7);
        emit(c, 0x0ea12800 | a << 5 | 30);
        emit(c, 0x0ea12800 | b << 5 | 31);
        emit(c, rr(0x2ea08000, 7, 30, 31));
        vmove(o, d, 7);
    } else {
        OCHECK(k == 0xea || k == 0xeb || k == 0xf6 || k == 0xf7);
        U word = 0x6ea0e400 | (k >= 0xf6) << 22;
        emit(c, k & 1 ? rr(word, 7, b, a) : rr(word, 7, a, b));
        emit(c, rr(0x6e601c00, 7, b, a));
        vmove(o, d, 7);
    }
}

static void write_memory(Opt *o, U n, U d, U size, U st) {
    static const U ops[] = {0xb9400000, 0xf9400000, 0xbd400000, 0xfd400000, 0x39c00000, 0x39400000, 0x79c00000, 0x79400000,
                            0x39800000, 0x39400000, 0x79800000, 0x79400000, 0xb9800000, 0xb9400000, 0xb9000000, 0xf9000000,
                            0xbd000000, 0xfd000000, 0x39000000, 0x79000000, 0x39000000, 0x79000000, 0xb9000000};
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U op = p->op, word, data = st ? RZ(o, n, 1) : d;
    if (op >= 0x28 && op <= 0x3e) {
        word = ops[op - 0x28];
        if (st && is_vector(&o->n[p->in[1]])) word = size == 8 ? 0xfd000000 : 0xbd000000;
    } else if (op == O_STOREV) {
        size = 1u << p->f1;
        word = size == 8 ? 0xfd000000 : 0xbd000000;
    } else
        word = op == O_FD ? 0x3dc00000 : op == O_FD + 11 ? 0x3d800000 : op == O_FD + 0x5c ? 0xbd400000 : 0xfd400000;
    U a = R(o, p->in[0]);
    if (p->form == F_INDEX) emit(c, rr((word - 0x1000000) | 0x204800, data, 27, a));
    else emit(c, word | (U)p->imm / size << 10 | a << 5 | data);
    if (op > O_FD && op < O_FD + 7) {
        U k = op - O_FD;
        emit(c, 0x0f00a400 | (k & 1 ? 0 : 1u << 29) | 8u << (16 + (k - 1) / 2) | d << 5 | d);
    }
}

static void write_atomic(Opt *o, U n, U d) {
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U sub = p->op - O_FE;
    if (sub == 3) {
        emit(c, 0xd5033bbf);
        return;
    }
    U form = (sub - 0x10) % 7, kind = (sub - 0x10) / 7, size = atomic_size(sub), at = R(o, p->in[0]);
    U t = form == 0 || form == 2 || form == 3 ? I32 : I64, word = size << 30 | at << 5;
    if (size) {
        emit(c, 0xf240001f | (size - 1) << 10 | at << 5);
        check(o, 0, 4);
    }
    if (kind == 1) {
        emit(c, 0x089ffc00 | word | RZ(o, n, 1));
    } else if (!kind)
        emit(c, 0x08dffc00 | word | d);
    else if (kind == 8) {
        U skip = 0, old = RZ(o, n, 1), v = RZ(o, n, 2);
        if (form > 1) {
            emit(c, 0xd3400010 | ((8u << size) - 1) << 10 | old << 5);
            emit(c, rr((t == I64 ? 1u << 31 : 0) | 0x6b00001f, 31, 16, old));
            emit(c, 0x54000060);
            emit(c, 0x08dffc00 | word | 7);
            skip = c->n;
            emit(c, 0x14000000);
        }
        emit(c, rr(0xaa000000, 7, 31, old));
        emit(c, 0x08e0fc00 | word | 7 << 16 | v);
        if (skip) patch(c, skip, c->n);
        mov(c, d, 7);
    } else {
        static const U ops[] = {0x38e00000, 0x38e00000, 0x38e01000, 0x38e03000, 0x38e02000, 0x38e08000};
        U v = RZ(o, n, 1);
        if (kind == 3) emit(c, rr(0xcb000000, 7, 31, v)), v = 7;
        if (kind == 4) emit(c, rr(0xaa200000, 7, 31, v)), v = 7;
        emit(c, ops[kind - 2] | word | v << 16 | d);
    }
}

static void write_raw(Opt *o, U n, U d) {
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U w = (U)p->imm, k = (U)p->imm2, a = R(o, p->in[0]), m = k & RAW_M ? R(o, p->in[1]) : 0, to = d;
    w &= ~(0x3ffu);
    if (k & RAW_M) {
        if (k & RAW_M15 && m > 15) {
            vmove(o, 7, m);
            m = 7;
            OCHECK(!(k & RAW_D));
        }
        w = k & RAW_M15 ? (w & ~(15u << 16)) | m << 16 : (w & ~(31u << 16)) | m << 16;
    }
    if (k & RAW_A) w = (w & ~(31u << 10)) | R(o, p->in[2]) << 10;
    if (k & RAW_D) {
        U z = R(o, p->in[2]);
        if (z != d && (a == d || (k & RAW_M && m == d))) to = 7;
        vmove(o, to, z);
    }
    emit(c, w | a << 5 | to);
    if (to != d) vmove(o, d, to);
}

static void write_integer(Opt *o, U n, U d) {
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U wide = p->op >= CLZ + WIDE, k = p->op - (wide ? WIDE : 0), sf = wide << 31, e = (U)ENC(n), a;
    static const U ops[] = {0x0a000000, 0x2a000000, 0x4a000000};
    if (p->form == F_CHAIN) {
        emit(c, 0x1a9f07e0 | (test(o, n, 1) ^ 1) << 12 | d);
        return;
    }
    switch (p->form) {
    case F_BITS: {
        U base = k == ROTR ? 0 : k == SHR_S || p->f1 ? 0x13000000 : 0x53000000, size = wide ? 0x80400000 : 0;
        U x = p->in[0];
        if (p->absorb & 1) x = o->n[x].in[0];
        a = R(o, x);
        if (k == ROTR) emit(c, rr(size | 0x13800000 | e, d, a, a));
        else emit(c, base | size | e | a << 5 | d);
        return;
    }
    case F_EXTR:
        emit(c, rr((wide ? 0x93c00000 : 0x13800000) | e, d, R(o, o->n[p->in[0]].in[0]), R(o, o->n[p->in[1]].in[0])));
        return;
    case F_MUL: {
        Node *m = &o->n[p->in[1]];
        emit(c, rr(sf | 0x1b000000 | (k == SUB ? 0x8000 : 0) | RZ(o, n, 0) << 10, d, R(o, m->in[0]), R(o, m->in[1])));
        return;
    }
    case F_NOT:
        if (k == XOR && isk(o, p->in[1])) {
            emit(c, rr(sf | 0x2a2003e0, d, 31, R(o, p->in[0])));
            return;
        }
        break;
    default:
        break;
    }
    a = RZ(o, n, 0);
    if (k == ADD || k == SUB) {
        operate(o, sf | (k == ADD ? 0x0b000000 : 0x4b000000), n, d, a);
    } else if (k >= AND && k <= XOR) {
        operate(o, sf | ops[k - AND], n, d, a);
    } else if (k <= CTZ) {
        if (k == CTZ) emit(c, sf | 0x5ac00000 | a << 5 | d), a = d;
        emit(c, sf | 0x5ac01000 | a << 5 | d);
    } else if (k == POPCNT) {
        emit(c, (wide ? 0x9e670007 : 0x1e270007) | a << 5);
        emit(c, 0x0e2058e7);
        emit(c, 0x0e31b8e7);
        emit(c, 0x0e013ce0 | d);
    } else {
        U b = R(o, p->in[1]);
        if (k >= DIV_S && k <= REM_U) {
            if (p->flags & NF_ROOT) {
                cmpimm(c, b, 0, sf);
                check(o, 1, 2);
                if (k == DIV_S) {
                    emit(c, sf | 0x3100041f | b << 5);
                    U skip = c->n;
                    emit(c, 0x54000001);
                    cmpimm(c, a, 1ull << (wide ? 63 : 31), sf);
                    check(o, 1, 3);
                    patch(c, skip, c->n);
                }
            }
            U div = sf | (k == DIV_S || k == REM_S ? 0x1ac00c00 : 0x1ac00800);
            if (k >= REM_S) {
                emit(c, rr(div, 16, a, b));
                emit(c, rr(sf | 0x1b008000 | a << 10, d, 16, b));
            } else
                emit(c, rr(div, d, a, b));
        } else if (k == MUL)
            emit(c, rr(sf | 0x1b007c00, d, a, b));
        else {
            if (k == ROTL) emit(c, rr(sf | 0x4b000000, 17, 31, b)), b = 17;
            emit(c, rr(sf | (k == SHL ? 0x1ac02000 : k == SHR_S ? 0x1ac02800 : k == SHR_U ? 0x1ac02400 : 0x1ac02c00), d, a, b));
        }
    }
}

static void write_select(Opt *o, U n, U d) {
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U cc = test(o, p->in[2], p->absorb >> 2 & 1), a = 0, b = 1, kind = p->f1 & 3;
    if (is_vector(p)) {
        emit(c, rr(0x1e200c00 | (p->type == F64) << 22 | cc << 12, d, RZ(o, n, a), RZ(o, n, b)));
        return;
    }
    if (kind && !(p->f1 >> 3)) { /* the special one is the first: swap */
        U z = a;
        a = b;
        b = z;
        cc ^= 1;
    }
    U sf = p->type == I64 ? 1u << 31 : 0;
    U y = !kind ? RZ(o, n, b) : p->f1 & 4 ? R(o, o->n[p->in[b]].in[0]) : 31;
    emit(c, rr(sf | (kind == 1 ? 0x1a800400 : kind == 2 ? 0x5a800000 : 0x1a800000) | cc << 12, d, RZ(o, n, a), y));
}

static void write_convert(Opt *o, U n, U d) {
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U op = p->op, a = R(o, p->in[0]);
    if ((op >= O_FC && op < O_FC + 8) || (op >= 168 && op <= 171) || (op >= 174 && op <= 177)) {
        U sat = op >= O_FC, k = sat ? op - O_FC : op >= 174 ? op - 170 : op - 168, wide = k >> 2, src = k >> 1 & 1, uns = k & 1;
        if (!sat) {
            U exponent = (wide ? 64 : 32) - !uns, shift = src ? 52 : 23;
            W power = (W)(exponent + (src ? 1023 : 127)) << shift;
            U move = src ? 0x9e670200 : 0x1e270200;
            emit(c, 0x1e25c007 | src << 22 | a << 5);
            literal(c, 16, uns ? 0 : power | 1ull << (src ? 63 : 31));
            emit(c, move | 30);
            emit(c, rr(0x1e202000 | src << 22, 0, 7, 30));
            check(o, 10, 3);
            literal(c, 16, power);
            emit(c, move | 30);
            emit(c, rr(0x1e202000 | src << 22, 0, 7, 30));
            check(o, 4, 3);
        }
        emit(c, 0x1e380000 | wide << 31 | src << 22 | uns << 16 | a << 5 | d);
    } else if (op == 182 || op == 187)
        emit(c, (op == 182 ? 0x1e624000 : 0x1e22c000) | a << 5 | d);
    else if (op >= 178 && op <= 186) {
        U wide = op >= 183, k = op - (wide ? 183 : 178);
        emit(c, 0x1e220000 | (k >> 1) << 31 | wide << 22 | (k & 1) << 16 | a << 5 | d);
    } else if (op == 188)
        emit(c, 0x1e260000 | a << 5 | d);
    else if (op == 189)
        emit(c, 0x9e660000 | a << 5 | d);
    else if (op == 190)
        emit(c, 0x1e270000 | a << 5 | d);
    else if (op == 191)
        emit(c, 0x9e670000 | a << 5 | d);
    else
        OCHECK(0);
}

static void write_float(Opt *o, U n, U d) {
    static const U ops[] = {0x1e20c000, 0x1e214000, 0x1e24c000, 0x1e254000, 0x1e25c000, 0x1e244000, 0x1e21c000,
                            0x1e202800, 0x1e203800, 0x1e200800, 0x1e201800, 0x1e205800, 0x1e204800};
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U wide = p->op >= 153, k = (p->op - 139) % 14, a = R(o, p->in[0]), b = k >= 7 ? R(o, p->in[1]) : 0;
    if (k == 13) { /* copysign: the sign from b */
        emit(c, 0x4f000400 | 7);                                    /* movi #0 */
        emit(c, (wide ? 0x6ee0f800 : 0x6ea0f800) | 7 << 5 | 7); /* fneg: only the signs */
        emit(c, rr(0x6e601c00, 7, b, a)); /* bsl */
        vmove(o, d, 7);
        return;
    }
    emit(c, rr(ops[k] | wide << 22, d, a, b));
}

/* ---- moves between locations: a register, or 64 + a frame slot ---- */

typedef struct {
    U to[160], from[160], n, konst[160], kto[160], nk;
} Moves;

static void move_one(Opt *o, U cls, U to, U from) {
    Compiler *c = o->c;
    if (to == from) return;
    if (from >= 64 && to >= 64) {
        U s = cls ? 30 : 16;
        move_one(o, cls, s, from);
        move_one(o, cls, to, s);
    } else if (from >= 64)
        cls ? vector_io(c, to, from - 64, 1) : slot_io(c, to, from - 64, 1);
    else if (to >= 64)
        cls ? vector_io(c, from, to - 64, 0) : slot_io(c, from, to - 64, 0);
    else
        cls ? vmove(o, to, from) : mov(c, to, from);
}

static void move_all(Opt *o, U cls, Moves *m) {
    U spare = cls ? 31 : 17;
    for (U left = m->n; left;) {
        U moved = 0;
        for (U i = 0; i < left; i++) {
            U blocked = 0;
            for (U j = 0; j < left && !blocked; j++) blocked = j != i && m->from[j] == m->to[i];
            if (blocked && m->to[i] != m->from[i]) continue;
            move_one(o, cls, m->to[i], m->from[i]);
            left--;
            m->to[i] = m->to[left];
            m->from[i] = m->from[left];
            moved = 1;
            i--;
        }
        if (!left || moved) continue;
        move_one(o, cls, spare, m->from[0]); /* a cycle */
        U was = m->from[0];
        for (U j = 0; j < left; j++)
            if (m->from[j] == was) m->from[j] = spare;
    }
    for (U i = 0; i < m->nk; i++) {
        U to = m->kto[i];
        W v = o->n[m->konst[i]].imm;
        if (is(o, m->konst[i], O_BACK)) {
            slot_access(o, m->konst[i], to >= 64 ? 17 : to, 1);
            if (to >= 64) slot_io(o->c, 17, to - 64, 0);
        } else if (to >= 64 && !v) slot_io(o->c, 31, to - 64, 0);
        else {
            literal(o->c, to >= 64 ? 17 : to, v);
            if (to >= 64) slot_io(o->c, 17, to - 64, 0);
        }
    }
}

static U location(Opt *o, U n) {
    return o->spilled[n] ? 64 + slot_at(o, n) : o->reg[n];
}

static void add_move(Opt *o, Moves *m, U to, U n) {
    OCHECK(m->n < 160 && m->nk < 160);
    if (implicit(o, n)) m->kto[m->nk] = to, m->konst[m->nk++] = n;
    else if (to != location(o, n)) m->to[m->n] = to, m->from[m->n++] = location(o, n);
}

static U edge_moves(Opt *o, U b, U count_only) {
    BB *p = &o->b[b];
    if (p->term != T_JUMP) return 0;
    U e = p->e[0], to = o->e[e].to;
    static _Thread_local Moves m[2];
    m[0].n = m[0].nk = m[1].n = m[1].nk = 0;
    for (U n = o->b[to].first; n < o->b[to].last && o->n[n].op == O_PHI; n++)
        if (o->n[n].vreg >= 0) {
            U a = phi_input(o, n, e);
            if (o->spilled[n] && a == n) continue;
            add_move(o, &m[is_vector(&o->n[n])], location(o, n), a);
        }
    U count = m[0].n + m[0].nk + m[1].n;
    if (!count_only) move_all(o, 0, &m[0]), move_all(o, 1, &m[1]);
    return count;
}

/* ---- frame, calls, exits ---- */

typedef struct {
    U vp, save;
} Frame;
static _Thread_local Frame frame_;

/* All regions of this tier have the same frame, so that one can go on to the next without
 * taking it down: x29, x30, x19..x26, room for v8..v15, then 110 words for values. What needs
 * more takes it below. */
enum { FRAME = 128, FRAME_HEAD = 18 };

static void frame_io(Opt *o, int load) {
    Compiler *c = o->c;
    if (!load) emit(c, 0xd10003ff | (U)immediate(FRAME * 8));
    pair(c, 29, 0, load);
    for (U i = 0; i < 8; i += 2) pair(c, 19 + i, 2 + i, load);
    if (load) emit(c, 0x910003ff | (U)immediate(FRAME * 8));
}

static void own_io(Opt *o, int load) { /* what only this region needs */
    Compiler *c = o->c;
    if (load && o->extra) emit(c, 0x910003ff | (U)immediate(o->extra * 8));
    for (U i = 0; i < frame_.vp; i += 2) emit(c, (load ? 0x6d4003e0 : 0x6d0003e0) | (10 + i) << 15 | (9 + i) << 10 | (8 + i));
    if (!load && o->extra) emit(c, 0xd10003ff | (U)immediate(o->extra * 8));
}

static void guest_args(Compiler *c) { /* x0 and x1 from x29 and x30 */
    emit(c, rr(0xcb000000, 0, 29, 27));
    emit(c, rr(0xcb000000, 1, 30, 27));
}

static void layout_frame(Opt *o) {
    Frame *f = &frame_;
    *f = (Frame){0};
    for (U i = 0; i < 8; i++)
        if (o->used[1] >> (8 + i) & 1) f->vp = (i + 2) & ~1u;
    U at = 0;
    if (o->calls) { /* vectors first: they are aligned */
        at += 2 * (U)__builtin_popcount(o->used[1]);
        at += ((U)__builtin_popcount(o->used[0] & 0x7ffff) + 3) & ~1u; /* then struct x, struct kw_cpu */
    }
    U need = at + o->nslots, base = FRAME_HEAD;
    o->extra = 0;
    if (need > FRAME - FRAME_HEAD) {
        o->extra = (need + 1) & ~1u;
        if (o->extra >= 512) o->extra = (o->extra + 511) & ~511u;
        OCHECK(o->extra < 4000);
        base = 0;
    }
    f->save = base;
    o->save_area = base + at;
    o->hc_slot = base + at - 1;
    o->hx_slot = base + at - 2;
}

static void save_stub(Opt *o, int load) { /* every register in use, for a call that rarely happens */
    Compiler *c = o->c;
    U at = frame_.save, v = 0;
    for (U i = 0; i < o->nstubs; i++)
        if ((o->stubs[i] >> 31) == (U)load) c->words[o->stubs[i] & 0x7fffffff] |= disp(c, o->stubs[i] & 0x7fffffff, c->n, 26);
    for (U r = 0; r < 32; r++)
        if (o->used[1] >> r & 1) vector_io(c, r, at + 2 * v++, load);
    at += 2 * v;
    v = 0;
    for (U r = 0; r < 19; r++)
        if (o->used[0] >> r & 1) slot_io(c, r, at + v++, load);
    emit(c, 0xd65f03c0);
}

static void to_stub(Opt *o, U load) {
    OCHECK(o->nstubs < MAX_EDGES);
    o->stubs[o->nstubs++] = o->c->n | load << 31;
    emit(o->c, 0x94000000);
}

static void sync_flags(Compiler *c) { /* what the raised instructions collected; x17 stays (see write_leave()) */
    emit(c, 0xd53b4430);                                         /* mrs x16, fpsr */
    emit(c, 0xb9400000 | FPSR_OFF / 4 << 10 | 29 << 5 | 7);
    emit(c, rr(0x2a000000, 7, 7, 16));
    emit(c, 0xb9000000 | FPSR_OFF / 4 << 10 | 29 << 5 | 7);
}

/* x16: the number of the function in table entry args[4]. */
static void table_entry(Opt *o, U index) {
    Compiler *c = o->c;
    W k = isk(o, index) ? o->n[index].imm : UINT64_MAX;
    U base = (CW_JIT_CTX_WORDS + TABLE) * 8;
    if (k < c->kw->limit) {
        U at = base + (U)k * 8;
        if (at >= 32760) emit(c, 0x91400210 | (at >> 12) << 10 | 28 << 5), at &= 4095;
        emit(c, 0xf9400010 | at / 8 << 10 | (base + (U)k * 8 >= 32760 ? 16 : 28) << 5);
    } else {
        cmpimm(c, 16, c->kw->limit, 0);
        check(o, 3, 8);
        emit(c, rr(0x8b204c00, 16, 28, 16));
        emit(c, 0xf9400000 | (CW_JIT_CTX_WORDS + TABLE) << 10 | 16 << 5 | 16);
    }
}

/* Function x16 exists and has kwemu's signature; its entry in the function table. */
static void function_entry(Opt *o) {
    Compiler *c = o->c;
    emit(c, 0xb100061f);
    check(o, 1, 9);
    cmpimm(c, 16, c->kw->j->image->meta[CW_META_NFUNCS], 0x80000000);
    check(o, 3, 8);
    literal(c, 17, (CW_JIT_CTX_WORDS + FUNCS + 1) * 8);
    emit(c, rr(0x8b001000, 17, 17, 16));
    emit(c, rr(0x78606800, 17, 28, 17));
    if (c->canon < 4096)
        cmpimm(c, 17, c->canon, 0);
    else {
        literal(c, 7, c->canon);
        emit(c, rr(0x6b000000, 31, 17, 7));
    }
    check(o, 0, 10);
    reloc(c, 0x90000011);
    emit(c, 0x91000231);
    emit(c, rr(0x8b000800, 16, 17, 16));
}

/* Arguments to x0..x3, the address of table entry args[4] to x16. */
static void target(Opt *o, const U *args) {
    Moves m;
    m.n = m.nk = 0;
    for (U i = 0; i < 4; i++) add_move(o, &m, i, args[i]);
    if (!isk(o, args[4]) || o->n[args[4]].imm >= o->c->kw->limit) add_move(o, &m, 16, args[4]);
    move_all(o, 0, &m);
    table_entry(o, args[4]);
    function_entry(o);
}

/* The next region. One of this tier takes over the frame: kw->fast[] knows where it starts,
 * or leads to code that takes the frame down and goes through the function table. After raised
 * instructions their flags are still in the host's FPSR, for the next region to add to (moving
 * them takes 20 cycles); then it is entered PENDING instructions earlier, where code that does
 * not go on collecting puts them away. */
enum { PENDING = 4 }; /* instructions */

static void write_tail(Opt *o, const U *args) {
    Compiler *c = o->c;
    KwJit *kw = c->kw;
    if (!is(o, args[0], O_BACK) || o->n[args[0]].imm || !is(o, args[1], O_BACK) || !o->n[args[1]].imm || !chains(kw, c->canon)) {
        if (o->raised) sync_flags(c);
        target(o, args);
        own_io(o, 1);
        frame_io(o, 1);
        emit(c, 0xd61f0200);
        return;
    }
    Moves m;
    m.n = m.nk = 0;
    for (U i = 2; i < 4; i++) add_move(o, &m, i, args[i]);
    if (!isk(o, args[4]) || o->n[args[4]].imm >= kw->limit) add_move(o, &m, 16, args[4]);
    move_all(o, 0, &m);
    own_io(o, 1);
    table_entry(o, args[4]);
    literal(c, 17, kw->chain_first);
    emit(c, rr(0xcb000000, 17, 16, 17));
    cmpimm(c, 17, kw->chain_count, 0x80000000);
    U far = c->n;
    emit(c, 0x54000002); /* b.hs */
    literal(c, 7, (W)(uintptr_t)kw->fast);
    emit(c, rr(0xf8607800, 16, 7, 17));
    if (o->raised) emit(c, 0xd1000210 | PENDING * 4 << 10); /* sub x16, x16, #16 */
    emit(c, 0xd61f0200);
    patch(c, far, c->n);
    if (o->raised) {
        mov(c, 17, 16);
        sync_flags(c);
        mov(c, 16, 17);
    }
    guest_args(c);
    frame_io(o, 1);
    function_entry(o);
    emit(c, 0xd61f0200);
}

static void write_call(Opt *o, U n, U d) {
    Compiler *c = o->c;
    U k, *a = inputs(o, n, &k);
    if (o->raised) sync_flags(c);
    to_stub(o, 0);
    slot_io(c, 30, o->hc_slot, 1);
    target(o, a);
    /* The callee reads its logical depth and value-stack base from x29 and gives it back
     * unchanged: pass the word this region was entered with (frame slot 0). */
    slot_io(c, 29, o->hx_slot, 0);
    slot_io(c, 29, o->extra, 1);
    emit(c, 0xd63f0200);
    slot_io(c, 29, o->hx_slot, 1);
    mov(c, 17, 0);
    to_stub(o, 1);
    slot_io(c, 30, o->hc_slot, 1);
    if (o->raised) emit(c, 0xd51b443f); /* msr fpsr, xzr */
    mov(c, d, 17);
}

static void write_node(Opt *o, U n, U d) {
    Compiler *c = o->c;
    Node *p = &o->n[n];
    U op = p->op, st, size = memory_bytes(op, &st);
    if (size || op == O_STOREV) write_memory(o, n, d, size, st);
    else if (op == O_CONST) {
        if (p->imm) literal(c, d, p->imm);
        else emit(c, 0xd2800000 | d);
    } else if (op == O_VCONST) {
        W v[2] = {p->imm, p->imm2};
        vector_constant(c, d, (const uint8_t *)v);
    } else if (op == O_CALL) write_call(o, n, d);
    else if (op == O_BACK) slot_access(o, n, d, 1);
    else if (op == O_RAW) write_raw(o, n, d);
    else if (op == O_HOST) emit(c, rr(0x8b204000, d, 27, R(o, p->in[0])));
    else if (op == O_NZCV) {
        U wide = (U)(p->imm >> 4 & 1) << 31, kind = p->imm & 15;
        if (kind == 3) emit(c, rr(0x1e202000 | (wide ? 1u << 22 : 0), 0, R(o, p->in[0]), R(o, p->in[1])));
        else if (kind == 2) {
            if (p->form == F_TST) and_flags(o, p->in[0], 31);
            else emit(c, rr(wide | 0x6a000000, 31, R(o, p->in[0]), R(o, p->in[0])));
        } else
            operate(o, wide | (kind ? 0x2b000000 : 0x6b000000), n, 31, R(o, p->in[0]));
        emit(c, 0xd53b4200 | d);
    } else if (op == O_FMOV) emit(c, 0x9e670000 | R(o, p->in[0]) << 5 | d);
    else if (op == O_LOW64) emit(c, 0x1e604000 | R(o, p->in[0]) << 5 | d);
    else if (op == O_LOW32) emit(c, 0x1e204000 | R(o, p->in[0]) << 5 | d);
    else if (compares(op) || op == O_CCOF || op == O_FD + 0x53 || op == O_FD + 0x63 || op == O_FD + 0x83 || op == O_FD + 0xa3 ||
             op == O_FD + 0xc3)
        emit(c, 0x1a9f07e0 | (test(o, n, 1) ^ 1) << 12 | d); /* cset */
    else if (op == 27) write_select(o, n, d);
    else if (op >= CLZ && op <= ROTR + WIDE) write_integer(o, n, d);
    else if (op >= 139 && op <= 166) write_float(o, n, d);
    else if (op == ZEXT) emit(c, rr(0x2a000000, d, 31, R(o, p->in[0])));
    else if (op == SEXT || (op >= 0xc0 && op <= 0xc4)) {
        U bits = op == SEXT || op == 0xc4 ? 31 : op == 0xc0 || op == 0xc2 ? 7 : 15;
        emit(c, (op == 0xc0 || op == 0xc1 ? 0x13000000 : 0x93400000) | bits << 10 | R(o, p->in[0]) << 5 | d);
    } else if (op == O_FC + 21 || op == O_FC + 22)
        emit(c, rr(op == O_FC + 21 ? 0x9b407c00 : 0x9bc07c00, d, R(o, p->in[0]), R(o, p->in[1])));
    else if (op >= O_FE && op < O_POISON) write_atomic(o, n, d);
    else if (op > O_FD && op < O_FE && ((op >= O_FD + 7 && op <= O_FD + 10) || (op >= O_FD + 0x54 && op <= O_FD + 0x5b))) {
        static const U forms[] = {0x0d000000, 0x0d004000, 0x0d008000, 0x0d008400};
        U k = op - O_FD, at = R(o, p->in[0]);
        if (k <= 10) {
            emit(c, 0x4d40c000 | (k - 7) << 10 | at << 5 | d);
            return;
        }
        U s = (k - 0x54) & 3, lane = (U)(p->imm >> 32) << s, form = forms[s] | (lane >> 3) << 30 | (lane & 7) << 10 | at << 5;
        if (k >= 0x58) emit(c, form | R(o, p->in[1]));
        else {
            vmove(o, d, R(o, p->in[1]));
            emit(c, form | 1u << 22 | d);
        }
    } else if (op >= O_FD && op < O_FE) write_vector(o, n, d);
    else write_convert(o, n, d);
}

static void jump(Opt *o, U word, U b) {
    OCHECK(o->njumps < MAX_EDGES);
    o->jumps[o->njumps].at = o->c->n;
    o->jumps[o->njumps++].bb = b;
    emit(o->c, word);
}

static U through(Opt *o, U b) { /* past blocks that do nothing */
    for (U i = 0; i < 8; i++) {
        BB *p = &o->b[b];
        if (p->norder != 1 || p->term != T_JUMP || edge_moves(o, b, 1)) break;
        b = o->e[p->e[0]].to;
    }
    return b;
}

/* Two accesses next to each other are one pair instruction. */
static U paired(Opt *o, U i, U end) {
    Compiler *c = o->c;
    if (i + 1 >= end || (o->order[i + 1] & ENDS)) return 0;
    for (U t = o->temp_at[i]; t < o->temp_at[i + 2]; t++)
        if (o->temps[t].fresh) return 0;
    o->tmp_n = o->temp_at[i + 2];
    U a = o->order[i], b = o->order[i + 1], st, size;
    Node *p = &o->n[a], *q = &o->n[b];
    /* Not the tag and addend of a TLB entry: M3 and later predict the value of an ldr that always
     * finds the same one, so that a chain of guest loads does not wait for the TLB, but not of an ldp. */
    if ((p->op == 0x29 && (p->f1 || q->f1)) || p->op != q->op || p->form != F_BASE || q->form != F_BASE || p->in[0] != q->in[0]) return 0;
    if (p->op != 0x29 && p->op != 0x37 && p->op != O_FD && p->op != O_FD + 11 && p->op != O_FD + 0x5d) return 0;
    if (o->spilled[a] || o->spilled[b]) return 0;
    size = memory_bytes(p->op, &st);
    U lo = (U)p->imm, hi = (U)q->imm, x = st ? RZ(o, a, 1) : o->reg[a], y = st ? RZ(o, b, 1) : o->reg[b], base = R(o, p->in[0]);
    if (lo > hi) {
        U z = lo;
        lo = hi;
        hi = z;
        z = x;
        x = y;
        y = z;
    }
    if (hi != lo + size || lo % size || lo / size > 63) return 0;
    if (!st && (x == y || (p->op == 0x29 && o->reg[a] == base))) return 0;
    if (st && is_vector(&o->n[p->in[1]]) != is_vector(&o->n[q->in[1]])) return 0;
    U word = p->op == 0x29 ? 0xa9400000 : p->op == 0x37 ? 0xa9000000 : p->op == O_FD ? 0xad400000 : p->op == O_FD + 11 ? 0xad000000 : 0x6d400000;
    if (p->op == 0x37 && is_vector(&o->n[p->in[1]])) return 0;
    emit(c, word | lo / size << 15 | y << 10 | base << 5 | x);
    return 1;
}

static void write_block(Opt *o, U b, U next) {
    Compiler *c = o->c;
    BB *p = &o->b[b];
    p->start = o->block_start = c->n;
    for (U i = p->order; i < p->order + p->norder; i++) {
        U item = o->order[i];
        o->tmp_first = o->temp_at[i];
        o->tmp_n = o->temp_at[i + 1];
        if (!(item & ENDS) && paired(o, i, p->order + p->norder - 1)) {
            i++;
            continue;
        }
        o->tmp_n = o->temp_at[i + 1];
        for (U t = o->tmp_first; t < o->tmp_n; t++)
            if (o->temps[t].fresh) slot_access(o, o->temps[t].node, o->temps[t].reg, 1);
        if (item & ENDS) break;
        if (o->spilled[item] && implicit(o, item)) continue;
        write_node(o, item, o->n[item].vreg >= 0 ? o->reg[item] : 0);
        if (o->spilled[item]) slot_access(o, item, o->reg[item], 0);
    }
    switch (p->term) {
    case T_JUMP: {
        edge_moves(o, b, 0);
        U to = through(o, o->e[p->e[0]].to);
        if (to != next) jump(o, 0x14000000, to);
        break;
    }
    case T_BR: {
        U yes = through(o, o->e[p->e[0]].to), no = through(o, o->e[p->e[1]].to), n = p->cond, absorbed = (U)is_test(o, n);
        Node *q = &o->n[n];
        if (yes == no) {
            if (no != next) jump(o, 0x14000000, no);
            break;
        }
        U flip = yes == next, word;
        if (flip) yes = no, no = next;
        if (!absorbed)
            word = (flip ? 0x34000000 : 0x35000000) | R(o, n);
        else if (compares(q->op) && q->op < 0x5b && q->form == F_IMM && isv(o, q->in[1], 0) &&
                 (q->op == EQ || q->op == NE || q->op == EQ + CWIDE || q->op == NE + CWIDE))
            word = word_of(o, n) | ((q->op == NE || q->op == NE + CWIDE) ^ flip ? 0x35000000 : 0x34000000) | R(o, q->in[0]);
        else
            word = 0x54000000 | (test(o, n, 1) ^ flip);
        jump(o, word, yes);
        if (no != next) jump(o, 0x14000000, no);
        break;
    }
    case T_SWITCH: {
        U a = R(o, p->cond), *e = succ(o, p), *kase = e + p->nsw;
        cmpimm(c, a, p->nkase - 1, 0);
        jump(o, 0x54000002, through(o, o->e[e[kase[p->nkase - 1]]].to)); /* b.hs */
        emit(c, 0x10000070);                                            /* adr x16, #12 */
        emit(c, rr(0x8b204800, 16, 16, a));                             /* add x16, x16, w, uxtw #2 */
        emit(c, 0xd61f0200);
        for (U k = 0; k < p->nkase - 1; k++) jump(o, 0x14000000, through(o, o->e[e[kase[k]]].to));
        break;
    }
    case T_RET: {
        Moves m;
        m.n = m.nk = 0;
        add_move(o, &m, 0, p->cond);
        move_all(o, 0, &m);
        if (o->leave_at) {
            emit(c, 0x14000000 | disp(c, c->n, o->leave_at - 1, 26));
            break;
        }
        o->leave_at = c->n + 1;
        if (o->raised) sync_flags(c);
        own_io(o, 1);
        frame_io(o, 1);
        emit(c, 0xd65f03c0);
        break;
    }
    case T_TAIL:
        write_tail(o, o->args + p->sw);
        break;
    default:
        trap(c, 1);
    }
}

static void write_all(Opt *o) {
    Compiler *c = o->c;
    c->n = c->nr = c->npool = o->leave_at = o->njumps = o->nstubs = o->ntraps = 0;
    layout_frame(o);
    /* Where the assumptions do not hold, the first tier's code does the work: no cpu (kwemu's
     * test call), a struct kw_cpu at the very end of memory, an FPCR other than the default. */
    U fail[3], nf = 0, odd = 0;
    fail[nf++] = c->n;
    emit(c, 0xb4000001); /* cbz x1 */
    emit(c, 0xd360fc11); /* lsr x17, x0, #32 */
    fail[nf++] = c->n;
    emit(c, 0xb5000011); /* cbnz x17 */
    emit(c, 0xd359fc30); /* lsr x16, x1, #25 */
    emit(c, 0xf101fe1f); /* cmp x16, #127 */
    fail[nf++] = c->n;
    emit(c, 0x54000002); /* b.hs */
    frame_io(o, 0);
    emit(c, rr(0x8b204000, 29, 27, 0));
    emit(c, rr(0x8b204000, 30, 27, 1));
    emit(c, 0x14000000 | (1 + PENDING));
    if (o->raised) {
        emit(c, 0x14000000 | (PENDING + 3));
        for (U i = 1; i < PENDING; i++) emit(c, 0xd503201f);
    } else
        sync_flags(c);
    o->fast_at = c->n;
    if (o->raised) {
        emit(c, 0xb9400000 | FPCR_OFF / 4 << 10 | 29 << 5 | 16);
        odd = c->n;
        emit(c, 0x35000010);
        emit(c, 0xd51b443f); /* msr fpsr, xzr */
    }
    own_io(o, 0);
    if (o->calls) slot_io(c, 30, o->hc_slot, 0);
    for (U n = 2; n < o->nn; n++)
        if (o->n[n].op == O_PARAM && o->n[n].vreg >= 0 && o->spilled[n]) slot_access(o, n, o->reg[n], 0);
    U *list = o->web, count = 0;
    for (U cold = 0; cold < 2; cold++)
        for (U i = 0; i < o->nrpo; i++)
            if (o->b[o->rpo[i]].cold == cold) list[count++] = o->rpo[i];
    U live = 0;
    for (U i = 0; i < count; i++) /* drop the blocks that jumps go through */
        if (list[i] == 1 || through(o, list[i]) == list[i]) list[live++] = list[i];
    for (U i = 0; i < live; i++) write_block(o, list[i], i + 1 < live ? list[i + 1] : 0);
    if (o->calls) save_stub(o, 0), save_stub(o, 1);
    U stub[16] = {0};
    for (U i = 0; i < o->ntraps; i++) {
        U code = o->traps[i].code;
        if (!stub[code]) stub[code] = c->n, trap(c, code);
        patch(c, o->traps[i].at, stub[code]);
    }
    if (odd) {
        patch(c, odd, c->n);
        guest_args(c);
        frame_io(o, 1);
    }
    for (U i = 0; i < nf; i++) patch(c, fail[i], c->n);
    o->base_entry = c->n;
    emit(c, 0x14000000);
    for (U i = 0; i < o->njumps; i++) patch(c, o->jumps[i].at, o->b[o->jumps[i].bb].start);
    place_pool(c);
}

#ifdef CW_KWEMU_DUMP
static void dump(Opt *o) {
    U l[24];
    for (U r = 0; r < o->nrpo; r++) {
        U b = o->rpo[r];
        BB *p = &o->b[b];
        fprintf(stderr, "b%u%s freq %g @%u:", b, p->cold ? " cold" : "", p->freq, p->start);
        for (U n = p->first; n < p->last && o->n[n].op == O_PHI; n++)
            if (o->n[n].flags & NF_LIVE) {
                fprintf(stderr, " n%u=phi(", n);
                for (U j = 0; j < o->n[n].in[1]; j++) fprintf(stderr, " n%u", o->args[o->n[n].in[0] + j]);
                fprintf(stderr, ")");
            }
        fprintf(stderr, "\n");
        for (U i = p->order; i < p->order + p->norder; i++) {
            U n = o->order[i];
            if (n & ENDS) {
                U k = end_leaves(o, n - ENDS, l);
                fprintf(stderr, "    end %u cond n%u:", p->term, p->cond);
                for (U j = 0; j < k; j++) fprintf(stderr, " n%u", l[j]);
                for (U j = 0; j < nsucc(p); j++) fprintf(stderr, " ->b%u", o->e[succ(o, p)[j]].to);
                fprintf(stderr, "\n");
                break;
            }
            Node *q = &o->n[n];
            fprintf(stderr, "    n%u:%s%u = op %x/%u form %u abs %x f1 %u (n%u n%u n%u) imm %llx %llx%s\n", n, o->spilled[n] ? "spill" : is_vector(q) ? "v" : "x",
                    o->reg[n], q->op, q->op, q->form, q->absorb, q->f1, q->in[0], q->in[1], q->in[2], q->imm, q->imm2, q->flags & NF_LIVE ? "" : " dead");
        }
    }
    for (U i = 2; i < o->nn; i++)
        if (o->n[i].flags & NF_LIVE) fprintf(stderr, "  [n%u op %x form %u abs %x (n%u n%u n%u) imm %llx]\n", i, o->n[i].op, o->n[i].form, o->n[i].absorb, o->n[i].in[0], o->n[i].in[1], o->n[i].in[2], o->n[i].imm);
    FILE *f = fopen(getenv("CW_KWEMU_DUMP"), "wb");
    if (f) fwrite(o->c->words, 4, o->c->n, f), fclose(f);
}
#endif

/* Compile the module in o->c (already parsed). Leaves the code in c->words. */
static void optimize(Opt *o) {
    Compiler *c = o->c;
    o->noraise = 0;
    for (;;) {
        o->nn = 2;
        o->n[0] = (Node){0};
        o->n[1] = (Node){.op = O_POISON, .type = I64, .bits = UINT64_MAX};
        o->nargs = o->nstate = o->nregion = 1;
        o->nedge = o->nlabel = 1;
        o->nbb = 1;
        o->sp = o->depth = o->cold = o->tail = o->dead = o->assume_cpu = o->calls = o->lastpin = 0;
        o->version = 1;
        o->nnear = 0;
        memset(o->near, 0, sizeof o->near);
        o->width = c->nlocal + XSLOTS + 1;
        OCHECK(c->nlocal > 6 && c->local[5].type == I64);
        memset(o->hash, 0, sizeof o->hash);
        memset(o->cur, 0, sizeof o->cur);
        o->block = 1;
        o->block = new_block(o);
        o->b[1].depth = 0;
        o->ncall[0] = 0;
        o->tail_at = o->chain_at = o->chain = 0;
        o->prologue = 1;
        for (U i = 0, depth = 1; i < c->ni; i++) {
            U op = c->ins[i].op;
            o->ncall[i + 1] = (uint16_t)(o->ncall[i] + (op == 17));
            if (op == 4 && depth == 1) o->chain_at = i;
            if (op == 2 && depth == 1 && !o->tail_at) o->tail_at = (U)c->ins[i].imm;
            if (op == 3 && o->tail_at && i > o->tail_at) o->tail_at = UINT32_MAX; /* no simple epilogue */
            if (op >= 2 && op <= 4) depth++;
            if (op == 11) depth--;
        }
        o->raised = 0;
        for (U i = 0; i < c->ni && !o->noraise; i++)
            if (c->ins[i].op == 4 && raise_fp(o, i, 0)) o->raised = 1;
        for (U i = 0; i < c->nlocal; i++)
            o->cur[i] = i < 4 ? pure(o, (Node){.op = O_PARAM, .type = I64, .imm = i, .bits = UINT64_MAX})
                      : c->local[i].type == V128 ? vcst(o, 0, 0)
                                                 : cst(o, c->local[i].type, 0);
        o->cur[o->width - 1] = 1;
        o->hx = one(o, O_HOST, I64, o->cur[0], 0);
        o->hc = one(o, O_HOST, I64, o->cur[1], 0);
        for (U i = 4; i < c->nlocal; i++) OCHECK(c->local[i].type == V128 || c->local[i].type == I64 || c->local[i].type == I32);
        label(o, 2, I64);
        translate(o, 0);
        gather(o);
        if (!clean(o)) break;
        o->why = 1;
    }
    split_edges(o);
    shape(o);
    count_uses(o);
    free_loads(o);
    copy_cold(o);
    select_all(o);
    place(o);
    allocate(o);
    write_all(o);
#ifdef CW_KWEMU_DUMP
    if (getenv("CW_KWEMU_DUMP")) dump(o);
#endif
}

/* ---- helper threads ---- */

typedef struct Job {
    struct Job *next;
    KwJit *kw;
    U slot, id, len, canon;
    uint8_t wasm[];
} Job;

enum { MAX_HELPERS = 8 };
static struct {
    pthread_mutex_t lock;
    pthread_cond_t work, idle;
    Job *head, **tail;
    KwJit *busy[MAX_HELPERS];
    U threads, sync, off;
    U why[4096];
} helpers = {.lock = PTHREAD_MUTEX_INITIALIZER, .work = PTHREAD_COND_INITIALIZER, .idle = PTHREAD_COND_INITIALIZER};

static Opt *opt_new(void) {
    Opt *o = calloc(1, sizeof *o);
    if (!o) return NULL;
#define ROOM(p, count) ((p) = malloc((size_t)(count) * sizeof *(p)))
    if (!ROOM(o->c, 1) || !ROOM(o->n, MAX_NODES) || !ROOM(o->args, MAX_ARGS) || !ROOM(o->state, MAX_STATE) || !ROOM(o->b, MAX_BB) ||
        !ROOM(o->e, MAX_EDGES) || !ROOM(o->l, MAX_LABELS) || !ROOM(o->r, MAX_REGIONS) || !ROOM(o->use, MAX_ARGS) ||
        !ROOM(o->order, MAX_NODES + MAX_BB) || !ROOM(o->rpo, MAX_BB) || !ROOM(o->node_of, MAX_NODES) || !ROOM(o->live, MAX_STATE / 2) ||
        !ROOM(o->work, MAX_ARGS) || !ROOM(o->reg, MAX_NODES) || !ROOM(o->spilled, MAX_NODES) || !ROOM(o->cost, MAX_NODES) ||
        !ROOM(o->slot, MAX_NODES) || !ROOM(o->web, MAX_NODES) || !ROOM(o->kills, MAX_NODES + MAX_BB) || !ROOM(o->temps, MAX_ARGS) ||
        !ROOM(o->temp_at, MAX_NODES + MAX_BB + 1) || !ROOM(o->group, MAX_NODES) || !ROOM(o->member, MAX_NODES) ||
        !ROOM(o->len, MAX_NODES) || !ROOM(o->slot_of[0], MAX_LOCALS + MAX_SLOTS) || !ROOM(o->slot_of[1], MAX_LOCALS + MAX_SLOTS) ||
        !ROOM(o->stubs, MAX_EDGES) || !ROOM(o->jumps, MAX_EDGES))
        return NULL; /* the process is out of memory anyway */
    return o;
}

/* Put c->words into a free range; 0 if there is none. The caller holds kw->lock. */
static U allot(KwJit *kw, U size) {
    U i = 0;
    while (i < kw->nfree && kw->ranges[i].size < size) i++;
    if (i == kw->nfree) return 0;
    Range *r = &kw->ranges[i];
    U entry = r->start;
    r->start += size;
    r->size -= size;
    if (!r->size) {
        kw->nfree--;
        memmove(r, r + 1, (kw->nfree - i) * sizeof *r);
    }
    kw->live += size;
    if (kw->peak < kw->live) kw->peak = kw->live;
    return entry;
}

/* Resolve the image-relative trap exits and ADRP instructions, and write the code. */
static void settle(Compiler *c, U entry) {
    CwJit *j = c->kw->j;
    U *code = j->image->code;
    const U *meta = j->image->meta;
    for (U k = 0; k < c->nr; k++) {
        U p = c->reloc[k];
        if (c->words[p] == 0x14000000)
            c->words[p] |= disp(c, entry + p, meta[CW_META_TRAP_EXIT], 26);
        else {
            uintptr_t addr = (uintptr_t)(code + meta[CW_META_FUNCTAB]);
            U pages = (addr >> 12) - ((uintptr_t)(code + entry + p) >> 12);
            c->words[p] |= ((pages & 3) << 29) | (((pages >> 2) & 0x7ffff) << 5);
            c->words[p + 1] |= (addr & 4095) << 10;
        }
    }
    pthread_jit_write_protect_np(0);
    memcpy(code + entry, c->words, c->n * 4);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code + entry, c->n * 4);
}

static void parse(Compiler *c, KwJit *kw, const uint8_t *wasm, U len) {
    c->kw = kw;
    c->p = c->module = wasm;
    c->end = c->module_end = wasm + len;
    c->n = c->ni = c->nlabels = c->nlocal = c->table = c->calls = c->nr = 0;
    c->sp = c->spills = c->frame_patch = c->cache_valid = c->vectors = c->frameless = 0;
    c->npool = c->ncalls = 0;
}

/* Where a region of this tier goes when the next one has no code of this tier. */
static void write_leave(Opt *o, KwJit *kw) {
    Compiler *c = o->c;
    parse(c, kw, NULL, 0);
    sync_flags(c); /* see PENDING */
    guest_args(c);
    literal(c, 16, kw->chain_first);
    emit(c, rr(0x8b000000, 16, 16, 17));
    frame_io(o, 1);
    reloc(c, 0x90000011);
    emit(c, 0x91000231);
    emit(c, rr(0x8b000800, 16, 17, 16));
    emit(c, 0xd61f0200);
    pthread_mutex_lock(&kw->lock);
    U entry = allot(kw, (c->n + 15) & ~15u);
    if (entry && !setjmp(c->fail)) {
        settle(c, entry);
        kw->leave = (W)(uintptr_t)(kw->j->image->code + entry + PENDING);
        for (U i = 0; i < kw->chain_count && kw->chain_count < 4096; i++) kw->fast[i] = kw->leave;
    } else
        kw->no_tier2 = 1;
    pthread_mutex_unlock(&kw->lock);
}

static void improve(Opt *o, Job *job) {
    Compiler *c = o->c;
    KwJit *kw = job->kw;
    W start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    if (!kw->leave && !kw->no_tier2) write_leave(o, kw);
    if (kw->no_tier2) return;
    o->why = 0;
    parse(c, kw, job->wasm, job->len);
    c->canon = job->canon;
    int failed = setjmp(c->fail);
    if (!failed) {
        module(c);
        decode(c);
        optimize(o);
    }
    pthread_mutex_lock(&kw->lock);
    Slot *s = &kw->slots[job->slot];
    if (!failed && s->id == job->id && s->range.size) {
        U size = (c->n + 15) & ~15u, entry = allot(kw, size);
        if (entry && !setjmp(c->fail)) {
            c->words[o->base_entry] |= disp(c, entry + o->base_entry, s->range.start, 26);
            settle(c, entry);
            s->better = (Range){entry, size};
            if (chains(kw, c->canon)) __atomic_store_n(&kw->fast[s->func - kw->chain_first], (W)(uintptr_t)(kw->j->image->code + entry + o->fast_at), __ATOMIC_RELEASE);
            __atomic_store_n(&kw->table.slots[kw->table.index_of[s->func] - 1], (W)(uintptr_t)(kw->j->image->code + entry), __ATOMIC_RELEASE);
            kw->optimized++;
            kw->opt_emitted += c->n;
#ifdef CW_KWEMU_PROFILE
            prof_compiled(kw, job->slot, 1, c->module, (U)(c->module_end - c->module), c->words, c->n);
#endif
        }
    } else if (failed) {
        kw->declined++;
        helpers.why[o->why < 4096 ? o->why : 0]++;
    }
    kw->opt_ns += clock_gettime_nsec_np(CLOCK_MONOTONIC) - start;
#ifdef CW_KWEMU_DUMP
    fprintf(stderr, "SIZE wasm %u ins %u nodes %u blocks %u tier1 %u tier2 %u us %.0f\n", job->len, c->ni, o->nn, o->nbb, s->range.size, c->n,
            (clock_gettime_nsec_np(CLOCK_MONOTONIC) - start) / 1e3);
#endif
    pthread_mutex_unlock(&kw->lock);
}

static void *helper(void *arg) {
    U me = (U)(uintptr_t)arg;
    Opt *o = opt_new();
    pthread_setname_np("kwemu optimizer");
    pthread_mutex_lock(&helpers.lock);
    for (;;) {
        while (!helpers.head) pthread_cond_wait(&helpers.work, &helpers.lock);
        Job *job = helpers.head;
        if (!(helpers.head = job->next)) helpers.tail = &helpers.head;
        KwJit *kw = helpers.busy[me] = job->kw;
        pthread_mutex_unlock(&helpers.lock);
        pthread_mutex_lock(&kw->lock);
        U wanted = kw->slots[job->slot].id == job->id; /* not freed while it waited */
        pthread_mutex_unlock(&kw->lock);
        if (o && wanted) improve(o, job);
        free(job);
        pthread_mutex_lock(&helpers.lock);
        helpers.busy[me] = NULL;
        pthread_cond_broadcast(&helpers.idle);
    }
    return NULL;
}

/* Wait until no helper works for kw. With `drop`, forget what is still waiting. */
static void settle_helpers(KwJit *kw, int drop) {
    pthread_mutex_lock(&helpers.lock);
    for (Job **p = &helpers.head; drop && *p;) {
        Job *job = *p;
        if (job->kw != kw) {
            p = &job->next;
            continue;
        }
        *p = job->next;
        free(job);
    }
    if (drop) {
        helpers.tail = &helpers.head;
        while (*helpers.tail) helpers.tail = &(*helpers.tail)->next;
    }
    for (;;) {
        U busy = 0;
        for (U i = 0; i < MAX_HELPERS; i++) busy |= helpers.busy[i] == kw;
        for (Job *job = helpers.head; job; job = job->next) busy |= job->kw == kw;
        if (!busy) break;
        pthread_cond_wait(&helpers.idle, &helpers.lock);
    }
    pthread_mutex_unlock(&helpers.lock);
}

static void start_helpers(void) {
    const char *mode = getenv("CW_KWEMU_OPT"); /* off, sync (wait for each), or how many threads */
    U n = 2;
    if (mode && (!strcmp(mode, "off") || !strcmp(mode, "0"))) helpers.off = 1;
    else if (mode && !strcmp(mode, "sync")) helpers.sync = 1, n = 1;
    else if (mode && atoi(mode) > 0) n = (U)atoi(mode) < MAX_HELPERS ? (U)atoi(mode) : MAX_HELPERS;
    helpers.tail = &helpers.head;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INITIATED, 0);
    for (U i = 0; i < n && !helpers.off; i++) {
        pthread_t t;
        if (!pthread_create(&t, &attr, helper, (void *)(uintptr_t)i)) helpers.threads++;
    }
    pthread_attr_destroy(&attr);
}

static void enqueue(KwJit *kw, U slot, const uint8_t *wasm, U len, U canon) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_helpers);
    if (!helpers.threads) return;
    Job *job = malloc(sizeof *job + len);
    if (!job) return;
    *job = (Job){NULL, kw, slot, kw->slots[slot].id, len, canon};
    memcpy(job->wasm, wasm, len);
    pthread_mutex_lock(&helpers.lock);
    *helpers.tail = job;
    helpers.tail = &job->next;
    pthread_cond_signal(&helpers.work);
    pthread_mutex_unlock(&helpers.lock);
    if (helpers.sync) settle_helpers(kw, 0);
}
