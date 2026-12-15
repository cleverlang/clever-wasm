/* Native compiler for kwemu's single-function, memory32 Wasm regions.
 * The unkernel runner owns one image on one thread. Its cooperative fibers
 * never switch during compilation. All staging buffers live off fiber stacks.
 * x27 and x28 retain the outer JIT's memory and context throughout. */
#include "unkernel_kwemu_jit.h"
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* vm_layout.clvr offsets in 64-bit words. All offsets into the image are
 * 32-bit instruction indices, including the allocator's half-open ranges. */
enum {
    TABLE_LEN = 8,
    TABLE = 544,
    FUNCS = 16928,
    MAX_TABLE = 16384,
    MAX_BODY = 65536,
    MAX_WORDS = 262144,
    MAX_LOCALS = 1024,
    MAX_STACK = 1024,
    I32 = 0x7f,
    I64 = 0x7e,
    F32 = 0x7d,
    F64 = 0x7c,
    V128 = 0x7b,
    VOID = 0x40
};

enum {
    KW_CAP_AVAILABLE = 1,
    KW_CAP_MEM32 = 2,
    KW_CAP_TABLE = 16,
    KW_CAP_SIMD = 32,
    KW_CAP_TAIL = 128,
    KW_CAP_CHAIN = 512,
    KW_CAP_WIDE_MUL = 1024
};

typedef uint32_t U;
typedef uint64_t W;

typedef struct {
    U start, size;
} Range;

typedef struct {
    Range range;
    U original, func;
} Slot;

typedef struct {
    U op, a;
    W imm;
} Ins;

typedef struct {
    U type, heat, reg, slot, read_before_def, def_at_entry;
} Local;

enum { VK_CONST_I32, VK_CONST_I64, VK_LOCAL, VK_FLAGS, VK_REG, VK_FREG, VK_SPILL, VK_ZERO_BRANCH,
       VK_LOCAL_W32, VK_WRAP_REG, VK_SHIFT, VK_VECTOR };

typedef struct {
    U type, kind;
    W val;
    U shift; /* A64 shifted operand including Rm, val holds the source local */
} Value;

typedef struct {
    U op, height, type, start, links, otherwise, dead, entry_dead;
} Block;

typedef struct {
    jmp_buf fail;
    const uint8_t *p, *end;
    U n, ni, nlabels, nlocal, table, calls;
    U frameless, vectors, cache_valid, cache_local, cache_hi;
    Ins ins[MAX_BODY + 1];
    U labels[MAX_BODY];
    Local local[MAX_LOCALS];
    U words[MAX_WORDS], reloc[MAX_WORDS], nr;
    Value stack[MAX_STACK];
    Block blocks[MAX_STACK];
    U depth, sp, spills, base, saved, temps, frame_patch, canon;
    KwJit *kw;
} Compiler;

struct KwJit {
    CwJit *j;
    const CwJitImage *original_image;
    CwJitImage view;
    Compiler *compiler;
    U caps, limit, nfree, live, peak;
    U chain_first, chain_count, chain_type;
    Range ranges[MAX_TABLE + 2];
    Slot slots[MAX_TABLE];
    uint16_t owner[CW_JIT_MAX_FUNCS]; /* slot + 1, zero for unpatched */
    W compiled, failed, freed, emitted, ns;
};

/* Nothing is published until both decoding and code generation succeed. */
#define CHECK(test)                                                                                     \
    do {                                                                                                \
        if (!(test)) longjmp(c->fail, 1);                                                               \
    } while (0)

static U byte(Compiler *c) {
    CHECK(c->p < c->end);
    return *c->p++;
}

static W leb(Compiler *c, U bits, int sign) {
    W v = 0;
    for (U i = 0;; i += 7) {
        U b = byte(c), left = bits - i;
        if (left <= 7) {
            U mask = 128 - (1u << (left - sign));
            CHECK(b < 128 && (!(b & mask) || (sign && (b & mask) == mask)));
        }
        v |= (W)(b & 127) << i;
        if (b < 128) {
            if (sign && (b & 64) && i + 7 < 64) v |= UINT64_MAX << (i + 7);
            return v;
        }
    }
}

static U u32(Compiler *c) {
    return (U)leb(c, 32, 0);
}

static void expect(Compiler *c, U b) {
    CHECK(byte(c) == b);
}

static void name(Compiler *c, const char *s) {
    CHECK(u32(c) == strlen(s));
    while (*s)
        expect(c, *s++);
}

static U type(Compiler *c) {
    U t = byte(c);
    CHECK(t >= V128 && t <= I32);
    return t;
}

static void module(Compiler *c) {
    static const uint8_t header[] = {0, 97, 115, 109, 1, 0, 0, 0};
    for (U i = 0; i < 8; i++)
        expect(c, header[i]);
    U prev = 0, seen = 0;
    while (c->p < c->end) {
        U id = byte(c), len = u32(c);
        CHECK(id > prev && id <= 10 && len <= c->end - c->p);
        seen |= 1u << id;
        prev = id;
        const uint8_t *end = c->end;
        c->end = c->p + len;
        switch (id) {
        case 1: {
            U count = u32(c);
            CHECK(count == 1 || count == 2);
            for (U i = 0; i < count; i++) {
                expect(c, 0x60);
                CHECK(u32(c) == 4 - i);
                for (U j = 0; j < 4 - i; j++)
                    expect(c, I64);
                CHECK(u32(c) == 1);
                expect(c, I64);
            }
            break;
        }
        case 2: {
            U count = u32(c);
            CHECK(count == 1 || count == 2);
            name(c, "env");
            name(c, "memory");
            expect(c, 2);
            U flags = u32(c);
            CHECK((flags == 0 || flags == 3) && !u32(c));
            if (flags) CHECK(u32(c) == 65536);
            if (count == 2) {
                name(c, "env");
                name(c, "table");
                expect(c, 1);
                expect(c, 0x70);
                CHECK(!u32(c) && !u32(c));
                c->table = 1;
            }
            break;
        }
        case 3:
            CHECK(u32(c) == 1 && !u32(c));
            break;
        case 6:
            CHECK(!u32(c));
            break;
        case 7:
            CHECK(u32(c) == 1);
            name(c, "f");
            expect(c, 0);
            CHECK(!u32(c));
            break;
        case 10: {
            CHECK((seen & 0x8e) == 0x8e && c->end == end && u32(c) == 1);
            U size = u32(c);
            CHECK(size == c->end - c->p);
            for (U i = 0; i < 4; i++)
                c->local[c->nlocal++] = (Local){.type = I64};
            for (U groups = u32(c); groups; groups--) {
                U count = u32(c), t = type(c);
                CHECK(count <= MAX_LOCALS - c->nlocal);
                while (count--)
                    c->local[c->nlocal++] = (Local){.type = t};
            }
            return;
        }
        default:
            CHECK(0);
        }
        CHECK(c->p == c->end);
        c->end = end;
    }
    CHECK(0);
}

/* Binary integer SIMD opcodes supported by this backend. Reject other
 * extensions before emission so kwemu can use its interpreter. */
static const U vector_binary[256] = {
    [14] = 0x4e000000, [35] = 0x6e208c00, [45] = 0x6e608c00, [55] = 0x6ea08c00,
    [78] = 0x4e201c00, [79] = 0x4e601c00, [80] = 0x4ea01c00, [81] = 0x6e201c00,
    [0x6e] = 0x4e208400, [0x8e] = 0x4e608400, [0xae] = 0x4ea08400, [0xce] = 0x4ee08400,
    [0x71] = 0x6e208400, [0x91] = 0x6e608400, [0xb1] = 0x6ea08400, [0xd1] = 0x6ee08400,
    [0x73] = 0x6e202c00, [0x93] = 0x6e602c00, [0x77] = 0x6e206c00, [0x79] = 0x6e206400,
    [0x99] = 0x6e606400, [0xb9] = 0x6ea06400
};

static int vector_extend(U k) {
    return k >= 0x87 && k <= 0xca && (k & 31) >= 7 && (k & 31) <= 10;
}

/* Decode once into compact records. Branch tables live out of line.
 * Reject unknown instructions even on unreachable paths. */
static void decode(Compiler *c) {
    U depth = 1, loops = 0, seen_block = 0;
    while (c->p < c->end) {
        CHECK(depth && depth < MAX_STACK && c->ni < MAX_BODY);
        Ins *in = &c->ins[c->ni++];
        U op = byte(c);
        *in = (Ins){.op = op};
        if (op >= 2 && op <= 4) {
            in->a = byte(c);
            CHECK(in->a == VOID || (in->a >= F64 && in->a <= I32));
            c->blocks[depth++].op = op;
            loops += op == 3;
            seen_block |= op != 4;
        } else if (op == 11) {
            depth--;
            if (depth && c->blocks[depth].op == 3) loops--;
        } else if (op == 12 || op == 13) {
            in->a = u32(c);
            CHECK(in->a < depth);
        } else if (op == 14) {
            in->a = u32(c);
            CHECK(in->a < MAX_BODY - c->nlabels);
            in->imm = c->nlabels;
            for (U i = 0; i <= in->a; i++) {
                U d = u32(c);
                CHECK(d < depth);
                c->labels[c->nlabels++] = d;
            }
        } else if (op == 17 || op == 19) {
            CHECK(c->table && !u32(c) && !u32(c));
            c->calls |= op == 17;
        } else if (op == 28) {
            CHECK(u32(c) == 1);
            in->a = type(c);
        } else if (op >= 32 && op <= 34) {
            in->a = u32(c);
            CHECK(in->a < c->nlocal);
            Local *l = &c->local[in->a];
            if (!seen_block) {
                if (op == 32) {
                    if (!l->def_at_entry) l->read_before_def = 1;
                } else if (depth == 1 && !l->read_before_def)
                    l->def_at_entry = 1;
            }
            l->heat += 1u << (loops > 3 ? 10 : loops * 3);
        } else if (op >= 0x28 && op <= 0x3e) {
            static const uint8_t align[] = {2, 3, 2, 3, 0, 0, 1, 1, 0, 0, 1, 1,
                                            2, 2, 2, 3, 2, 3, 0, 1, 0, 1, 2};
            CHECK(u32(c) <= align[op - 0x28]);
            in->a = u32(c);
        } else if (op == 65)
            in->imm = (U)leb(c, 32, 1);
        else if (op == 66)
            in->imm = leb(c, 64, 1);
        else if (op == 67 || op == 68) {
            for (U j = 0; j < (op == 67 ? 4u : 8u); j++)
                in->imm |= (W)byte(c) << (8 * j);
        } else if (op == 253) {
            U sub = in->a = u32(c);
            c->vectors = 1;
            if (!sub || sub == 11 || sub == 92 || sub == 93) {
                CHECK(u32(c) <= (sub == 92 ? 2u : sub == 93 ? 3u : 4u));
                in->imm = u32(c);
            } else if (sub == 12 || sub == 13) {
                CHECK(c->end - c->p >= 16);
                in->imm = (uintptr_t)c->p;
                c->p += 16;
            } else if (sub >= 21 && sub <= 30)
                in->imm = byte(c);
            else
                CHECK((sub >= 15 && sub <= 18) || sub == 77 || sub == 82 || sub == 83 ||
                      sub == 98 || vector_extend(sub) || (sub < 256 && vector_binary[sub]));
        } else if (op == 252) {
            in->a = u32(c);
            CHECK(in->a <= 7 || in->a == 21 || in->a == 22);
        } else
            CHECK(op <= 1 || op == 5 || op == 15 || op == 26 || op == 27 || (op >= 69 && op <= 196));
    }
    CHECK(!depth);
    c->ins[c->ni] = (Ins){0};
}

static void emit(Compiler *c, U w) {
    CHECK(c->n < MAX_WORDS);
    c->words[c->n++] = w;
}

static U disp(Compiler *c, U from, U to, U bits) {
    U diff = to - from;
    CHECK(diff + (1u << (bits - 1)) < (1u << bits));
    return diff & ((1u << bits) - 1);
}

static void patch(Compiler *c, U at, U to) {
    U *w = &c->words[at];
    if ((*w >> 26) == 5)
        *w = 0x14000000 | disp(c, at, to, 26);
    else
        *w |= disp(c, at, to, 19) << 5;
}

/* Forward references form an intrusive list in the immediate fields.
 * Even the smaller imm19 can store every index in the staging buffer. */
static void link_branch(Compiler *c, U *head, U word) {
    emit(c, word | (*head << ((word >> 26) == 5 ? 0 : 5)));
    *head = c->n;
}

static void resolve(Compiler *c, U head) {
    while (head) {
        U at = head - 1, w = c->words[at];
        if ((w >> 26) == 5)
            head = w & 0x3ffffff;
        else {
            head = (w >> 5) & 0x7ffff;
            c->words[at] &= ~0xffffe0u;
        }
        patch(c, at, c->n);
    }
}

static void reloc(Compiler *c, U w) {
    CHECK(c->nr < MAX_WORDS);
    c->reloc[c->nr++] = c->n;
    emit(c, w);
}

static void trap(Compiler *c, U code) {
    emit(c, 0x52800000 | (code << 5));
    reloc(c, 0x14000000);
}

static void guard(Compiler *c, U good, U code) {
    emit(c, 0x54000060 | good);
    trap(c, code);
}

static U rr(U op, U d, U a, U b) {
    return op | d | (a << 5) | (b << 16);
}

static void mov(Compiler *c, U d, U a) {
    if (d != a) emit(c, rr(0xaa000000, d, 31, a));
}

static void literal(Compiler *c, U d, W v) {
    int neg = (v >> 48) == 65535;
    if (neg) v = ~v;
    U first = 1;
    for (U i = 0; i < 4; i++, v >>= 16) {
        if (!(v & 65535) && (v || !first)) continue;
        U part = (U)(first || !neg ? v : ~v) & 65535;
        emit(c, (first ? (neg ? 0x92800000 : 0xd2800000) : 0xf2800000) | (i << 21) | (part << 5) | d);
        first = 0;
    }
}

static int immediate(W x) {
    if (x < 4096) return (int)x << 10;
    if (x < 0x1000000 && !(x & 4095)) return (1 << 22) | (int)(x >> 2);
    return -1;
}

/* A logical mask repeats a rotated, nonempty run of ones. Find its
 * smallest period, then rotate the start of that run down to bit zero. */
static int encode_logical_imm(W v, U bits) {
    if (bits == 32) v = (U)v | ((W)(U)v << 32);
    if (!v || v == UINT64_MAX) return -1;
    U size = 64;
    while (size > 2 && ((v >> (size / 2)) | (v << (64 - size / 2))) == v)
        size /= 2;
    W starts = v & ~((v << 1) | (v >> 63));
    if ((U)__builtin_popcountll(starts) != 64 / size) return -1;
    U rot = (-__builtin_ctzll(starts)) & (size - 1);
    U ones = __builtin_popcountll(v) * size / 64;
    return ((size == 64) << 22) | (rot << 16) | (((-2 * size) | (ones - 1)) & 63) << 10;
}

static void cmpimm(Compiler *c, U a, W v, U sf) {
    int imm = immediate(v);
    if (imm >= 0)
        emit(c, sf | 0x7100001f | (a << 5) | imm);
    else {
        literal(c, 17, v);
        emit(c, rr(sf | 0x6b000000, 31, a, 17));
    }
}

static void slot_io(Compiler *c, U reg, U slot, int load) {
    emit(c, (load ? 0xf94003e0 : 0xf90003e0) | (slot << 10) | reg);
}

static void pair(Compiler *c, U reg, U slot, int load) {
    emit(c, (load ? 0xa94003e0 : 0xa90003e0) | (slot << 15) | ((reg + 1) << 10) | reg);
}

/* x0..x6 and d0..d6 are a circular window over stack depths. Before
 * reusing a position we spill its previous occupant. x7 remains available
 * for multi-result operations and control transfers. */
static U scratch(U i) {
    return i % 7;
}

static void push(Compiler *c, U t, U k, W v) {
    CHECK(c->sp < MAX_STACK);
    c->stack[c->sp++] = (Value){t, k, v, 0};
}

static U pop(Compiler *c, U t) {
    CHECK(c->sp > c->blocks[c->depth - 1].height);
    U i = --c->sp;
    CHECK(!t || c->stack[i].type == t);
    return i;
}

static U spill_slot(Compiler *c, U i) {
    return c->base + (i << c->vectors);
}

static void vector_io(Compiler *c, U reg, U slot, int load) {
    emit(c, (load ? 0x3dc003e0 : 0x3d8003e0) | (slot << 9) | reg);
}

static U vector_reg(Compiler *c, U i) {
    U r = 16 + scratch(i);
    if (c->stack[i].kind == VK_SPILL) {
        vector_io(c, r, spill_slot(c, i), 1);
        c->stack[i].kind = VK_VECTOR;
    }
    CHECK(c->stack[i].kind == VK_VECTOR);
    return r;
}

static void vector_move(Compiler *c, U d, U a) {
    if (d != a) emit(c, rr(0x4ea01c00, d, a, a));
}

static int references(Value v, U l) {
    return (v.kind == VK_LOCAL || v.kind == VK_LOCAL_W32 || v.kind == VK_SHIFT) && v.val == l;
}

static void invalidate(Compiler *c, U l) {
    if (c->cache_valid && c->cache_local == l) c->cache_valid = 0;
}

/* Also handles lazy operands outside the circular register window. */
static void materialize(Compiler *c, U i, U r) {
    Value *v = &c->stack[i];
    CHECK(v->type != V128);
    switch (v->kind) {
    case VK_REG:
        mov(c, r, scratch(i));
        break;
    case VK_WRAP_REG:
        emit(c, rr(0x2a000000, r, 31, scratch(i)));
        break;
    case VK_SHIFT:
        emit(c, (v->type == I64 ? 0xaa0003e0 : 0x2a0003e0) | v->shift | r);
        break;
    case VK_FREG:
        emit(c, (v->type == F32 ? 0x1e260000 : 0x9e660000) | (scratch(i) << 5) | r);
        break;
    case VK_LOCAL_W32: {
        Local *l = &c->local[v->val];
        if (l->reg)
            emit(c, rr(0x2a000000, r, 31, l->reg));
        else
            emit(c, 0xb94003e0 | (l->slot << 11) | r);
        break;
    }
    case VK_LOCAL: {
        Local *l = &c->local[v->val];
        if (l->reg)
            mov(c, r, l->reg);
        else
            slot_io(c, r, l->slot, 1);
        break;
    }
    case VK_SPILL:
        slot_io(c, r, spill_slot(c, i), 1);
        break;
    case VK_FLAGS:
        emit(c, 0x1a9f07e0 | ((v->val ^ 1) << 12) | r);
        break;
    default:
        literal(c, r, v->val);
    }
}

static U gp(Compiler *c, U i) {
    Value *v = &c->stack[i];
    U r = scratch(i);
    if (v->kind == VK_LOCAL && c->local[v->val].reg) return c->local[v->val].reg;
    if (v->kind != VK_REG) materialize(c, i, r);
    v->kind = VK_REG;
    return r;
}

static U fp(Compiler *c, U i) {
    Value *v = &c->stack[i];
    U r = scratch(i);
    if (v->kind != VK_FREG) {
        U src = gp(c, i);
        emit(c, (v->type == F32 ? 0x1e270000 : 0x9e670000) | (src << 5) | r);
        v->kind = VK_FREG;
    }
    return r;
}

static void spill(Compiler *c, U i) {
    Value *v = &c->stack[i];
    if (v->kind == VK_SPILL) return;
    if (c->spills <= i) c->spills = i + 1;
    if (v->kind == VK_VECTOR)
        vector_io(c, 16 + scratch(i), spill_slot(c, i), 0);
    else if (v->kind == VK_LOCAL && c->local[v->val].reg)
        slot_io(c, c->local[v->val].reg, spill_slot(c, i), 0);
    else if (v->kind == VK_REG)
        slot_io(c, scratch(i), spill_slot(c, i), 0);
    else if (v->kind == VK_FREG)
        emit(c, 0xfd0003e0 | (spill_slot(c, i) << 10) | scratch(i));
    else {
        materialize(c, i, 17);
        slot_io(c, 17, spill_slot(c, i), 0);
    }
    v->kind = VK_SPILL;
}

static void flush(Compiler *c) {
    for (U i = 0; i < c->sp; i++)
        spill(c, i);
}

static void reserve(Compiler *c, U i) {
    if (i >= 7) {
        U k = c->stack[i - 7].kind;
        if (k == VK_REG || k == VK_WRAP_REG || k == VK_VECTOR || k == VK_FREG) spill(c, i - 7);
    }
}

static void snapshot(Compiler *c, U l) {
    invalidate(c, l);
    for (U i = 0; i < c->sp; i++) {
        Value *v = &c->stack[i];
        if (references(*v, l)) {
            /* A lazy local outside the register window needs a permanent spill. */
            if (i + 7 <= c->sp)
                spill(c, i);
            else {
                U src = gp(c, i);
                mov(c, scratch(i), src);
                v->kind = VK_REG;
            }
        }
    }
}

static void assign(Compiler *c, U l, U src) {
    Local *home = &c->local[l];
    if (home->reg)
        mov(c, home->reg, src);
    else
        slot_io(c, src, home->slot, 0);
}

static void frame(Compiler *c, int restore) {
    if (c->frameless) return;
    U start = 2 * c->calls;
    if (restore) {
        for (U i = 0; i < c->saved; i += 2)
            pair(c, 19 + i, i + start, 1);
        if (c->calls) pair(c, 29, 0, 1);
    }
    /* Thread the frame fixups through the placeholder instructions. */
    emit(c, c->frame_patch | ((U)restore << 31));
    c->frame_patch = c->n;
    if (!restore) {
        if (c->calls) pair(c, 29, 0, 0);
        for (U i = 0; i < c->saved; i += 2)
            pair(c, 19 + i, i + start, 0);
    }
}

/* Frame slots: FP/LR, saved register pairs, caller-save homes, cold
 * locals, then one spill slot per operand depth. */
static void prologue(Compiler *c) {
    U used = 0;
    for (; used < 16 - c->calls; used++) {
        Local *best = NULL;
        for (U i = 0; i < c->nlocal; i++) {
            Local *l = &c->local[i];
            if (l->type != V128 && !l->reg && l->heat && (!best || l->heat > best->heat)) best = l;
        }
        if (!best) break;
        best->reg = used < 8 ? 19 + used : used == 15 ? 8 : used + 1;
    }
    c->saved = used < 8 ? (used + 1) & ~1u : 8;
    c->temps = c->calls && used > 8 ? used - 8 : 0;
    c->base = 2 * c->calls + c->saved + c->temps;
    frame(c, 0);
    U q = 23;
    for (U i = 0; i < c->nlocal; i++) {
        Local *l = &c->local[i];
        if (!l->heat) continue;
        if (l->type == V128) {
            c->vectors = 1;
            if (!c->calls && q < 32)
                l->reg = q++;
            else {
                l->slot = (c->base + 1) & ~1u;
                c->base = l->slot + 2;
            }
            if (!l->def_at_entry) {
                emit(c, 0x4f00e400 | (l->reg ? l->reg : 16));
                if (!l->reg) vector_io(c, 16, l->slot, 0);
            }
            continue;
        }
        if (!l->reg) l->slot = c->base++;
        if (i < 4)
            assign(c, i, i);
        else if (!l->def_at_entry)
            assign(c, i, 31);
    }
    if (c->vectors) c->base = (c->base + 1) & ~1u;
    CHECK(c->base + (MAX_STACK << c->vectors) <= 4096);
}

static void indirect(Compiler *c, int tail) {
    U index = pop(c, I32);
    for (U i = 0; i < 4; i++)
        pop(c, I64);
    U base = c->sp;
    if (!tail) flush(c);
    materialize(c, index, 16);
    /* The four consecutive window positions are distinct. Save only
     * conflicting sources before writing x0..x3. */
    for (U i = 0; i < 4; i++) {
        U p = base + i;
        if (c->stack[p].kind == VK_REG && scratch(p) < i) spill(c, p);
    }
    for (U i = 0; i < 4; i++)
        materialize(c, base + i, i);
    cmpimm(c, 16, c->kw->limit, 0);
    guard(c, 3, 8);
    emit(c, rr(0x8b204c00, 16, 28, 16));
    emit(c, 0xf9400000 | ((64 + TABLE) << 10) | (16 << 5) | 16);
    U fast = 0;
    if (tail && c->kw->chain_type == c->canon && c->kw->chain_count < 4096) {
        literal(c, 17, c->kw->chain_first);
        emit(c, rr(0xcb000000, 17, 16, 17));
        cmpimm(c, 17, c->kw->chain_count, 0x80000000);
        fast = c->n;
        emit(c, 0x54000003); /* b.lo: known signature, skip metadata lookup */
    }
    emit(c, 0xb100061f);
    guard(c, 1, 9); /* cmn x16,#1: null funcref */
    cmpimm(c, 16, c->kw->j->image->meta[CW_META_NFUNCS], 0x80000000);
    guard(c, 3, 8);
    literal(c, 17, (64 + FUNCS + 1) * 8);
    emit(c, rr(0x8b001000, 17, 17, 16));
    emit(c, rr(0x78606800, 17, 28, 17)); /* ldrh w17,[x28,x17] */
    if (c->canon < 4096)
        cmpimm(c, 17, c->canon, 0);
    else {
        literal(c, 7, c->canon);
        emit(c, rr(0x6b000000, 31, 17, 7));
    }
    guard(c, 0, 10);
    if (fast) patch(c, fast, c->n);
    reloc(c, 0x90000011);
    emit(c, 0x91000231);
    emit(c, rr(0x8b000800, 16, 17, 16));
    if (tail) {
        frame(c, 1);
        emit(c, 0xd61f0200);
        return;
    }
    for (U i = 0; i < c->temps; i++)
        slot_io(c, 9 + i, 2 + c->saved + i, 0);
    emit(c, 0xd63f0200);
    for (U i = 0; i < c->temps; i++)
        slot_io(c, 9 + i, 2 + c->saved + i, 1);
    mov(c, scratch(base), 0);
    push(c, I64, VK_REG, 0);
}

/* Branches carry the result in x0/d0. Live prefixes always occupy the
 * same frame slots across predecessors, including loop back edges. */
static void result(Compiler *c, U t) {
    if (t == VOID) return;
    U i = pop(c, t);
    if (t == F32 || t == F64) {
        U r = fp(c, i);
        if (r) emit(c, 0x1e604000 | (r << 5));
    } else
        mov(c, 0, gp(c, i));
}

static U label_type(Block *b) {
    return b->op == 3 ? VOID : b->type;
}

static void branch(Compiler *c, Block *b) {
    if (b->op == 3)
        emit(c, 0x14000000 | disp(c, c->n, b->start, 26));
    else
        link_branch(c, &b->links, 0x14000000);
}

static void dead(Compiler *c) {
    Block *b = &c->blocks[c->depth - 1];
    b->dead = 1;
    c->sp = b->height;
}

static U condition(Compiler *c, U i, int invert) {
    Value *v = &c->stack[i];
    if (v->kind == VK_ZERO_BRANCH) return v->val ^ (invert << 24);
    if (v->kind == VK_FLAGS) return 0x54000000 | (v->val ^ invert);
    return (invert ? 0x34000000 : 0x35000000) | gp(c, i);
}

static void control(Compiler *c, Ins in) {
    Block *b = &c->blocks[c->depth - 1];
    U op = in.op;
    c->cache_valid = 0;
    if (op >= 2 && op <= 4) {
        U cond = 0;
        if (!b->dead) {
            if (op == 4) cond = condition(c, pop(c, I32), 1);
            flush(c);
        }
        Block *next = &c->blocks[c->depth++];
        *next = (Block){.op = op,
                        .height = c->sp,
                        .type = in.a,
                        .start = c->n,
                        .dead = b->dead,
                        .entry_dead = b->dead};
        if (cond) {
            emit(c, cond);
            next->otherwise = c->n;
        }
        return;
    }
    if (op == 5 || op == 11) {
        if (!b->dead) {
            result(c, b->type);
            CHECK(c->sp == b->height);
        }
        c->sp = b->height;
        if (op == 5) {
            CHECK(b->op == 4);
            if (!b->dead) branch(c, b);
            if (b->otherwise) patch(c, b->otherwise - 1, c->n);
            b->otherwise = 0;
            b->op = 5;
            b->dead = b->entry_dead;
            return;
        }
        CHECK(b->op != 4 || b->type == VOID);
        if (b->otherwise) patch(c, b->otherwise - 1, c->n);
        int reaches = !b->dead || b->links || b->otherwise;
        resolve(c, b->links);
        if (!--c->depth) {
            frame(c, 1);
            emit(c, 0xd65f03c0);
            return;
        }
        if (!reaches) {
            dead(c);
            return;
        }
        if (b->type != VOID) {
            U r = scratch(c->sp);
            if (b->type == F32 || b->type == F64) {
                if (r) emit(c, 0x1e604000 | r);
                push(c, b->type, VK_FREG, 0);
            } else {
                mov(c, r, 0);
                push(c, b->type, VK_REG, 0);
            }
        }
        return;
    }
    if (b->dead) return;
    if (!op) {
        trap(c, 1);
        dead(c);
        return;
    }
    if (op == 1) return;
    if (op == 17 || op == 19) {
        indirect(c, op == 19);
        if (op == 19) dead(c);
        return;
    }
    if (op == 14) {
        U idx = pop(c, I32);
        mov(c, 16, gp(c, idx));
        flush(c);
        U t = label_type(b - c->labels[in.imm]);
        result(c, t);
        literal(c, 17, in.a);
        emit(c, rr(0x6b000000, 31, 16, 17));
        emit(c, rr(0x1a803000, 16, 16, 17)); /* csel w16,w16,w17,lo */
        emit(c, 0x10000071);               /* adr x17, .+12 */
        emit(c, rr(0x8b204800, 16, 17, 16));
        emit(c, 0xd61f0200);
        for (U i = 0; i <= in.a; i++) {
            Block *target = b - c->labels[in.imm + i];
            CHECK(label_type(target) == t);
            branch(c, target);
        }
        dead(c);
        return;
    }
    Block *target = op == 15 ? c->blocks : b - in.a;
    U cond = op == 13 ? condition(c, pop(c, I32), 0) : 0;
    U t = label_type(target);
    if (cond && t == VOID) {
        if (target->op == 3) {
            U at = c->n;
            emit(c, cond);
            patch(c, at, target->start);
        } else
            link_branch(c, &target->links, cond);
        return;
    }
    /* Void br_if keeps the fallthrough window intact. All target
     * prefixes were spilled on entry, and NZCV is only live at top. */
    flush(c);
    if (cond) emit(c, cond ^ ((cond >> 24) == 0x54 ? 1 : 0x1000000));
    U at = c->n;
    result(c, t);
    branch(c, target);
    if (cond) {
        patch(c, at - 1, c->n);
        c->stack[c->sp++].kind = VK_SPILL;
    } else
        dead(c);
}

static int constant(Value v) {
    return v.kind == VK_CONST_I32 || v.kind == VK_CONST_I64;
}

static U destination(Compiler *c, Ins next, U t) {
    if (next.op != 33 && next.op != 34) return 0;
    Local *l = &c->local[next.a];
    if (!l->reg || l->type != t) return 0;
    for (U i = 0; i < c->sp; i++)
        if (references(c->stack[i], next.a)) return 0;
    return l->reg;
}

static int finish(Compiler *c, Ins next, U t, U direct) {
    if (direct) {
        invalidate(c, next.a);
        if (next.op == 34) push(c, t, VK_LOCAL, next.a);
    } else
        push(c, t, VK_REG, 0);
    return direct != 0;
}

static int memory(Compiler *c, Ins in, Ins next) {
    /* Unsigned scaled encodings, indexed by Wasm opcode. FP memory values
     * use their integer bit patterns to share the same addressing paths. */
    static const U ops[] = {0xb9400000, 0xf9400000, 0xb9400000, 0xf9400000, 0x39c00000, 0x39400000,
                            0x79c00000, 0x79400000, 0x39800000, 0x39400000, 0x79800000, 0x79400000,
                            0xb9800000, 0xb9400000, 0xb9000000, 0xf9000000, 0xb9000000, 0xf9000000,
                            0x39000000, 0x79000000, 0x39000000, 0x79000000, 0xb9000000};
    static const uint8_t types[] = {I32, I64, F32, F64, I32, I32, I32, I32, I64, I64, I64, I64,
                                    I64, I64, I32, I64, F32, F64, I32, I32, I64, I64, I64};
    U k = in.op - 40, op = ops[k], t = types[k], shift = op >> 30, off = in.a;
    U data = 0;
    if (k >= 14) {
        U i = pop(c, t);
        data = constant(c->stack[i]) && !c->stack[i].val ? 31 : gp(c, i);
    }
    U idx = pop(c, I32), direct = k < 14 ? destination(c, next, t) : 0;
    if (k < 14) data = direct ? direct : scratch(idx);

    /* UXTW discards the upper half before the 64-bit offset addition.
     * The entire memory32 sum plus access width fits the host guard. */
    Value v = c->stack[idx];
    int scaled = !(off & ((1u << shift) - 1)) && off < 0x1000000;
    U hi = (off >> shift) < 4096 ? 0 : off & ~4095u;
    int cache = off && scaled && v.kind == VK_LOCAL_W32;
    if (!cache || !c->cache_valid || c->cache_local != v.val || c->cache_hi != hi) {
        U a = v.kind == VK_WRAP_REG ? scratch(idx)
              : v.kind == VK_LOCAL_W32 && c->local[v.val].reg ? c->local[v.val].reg
              : gp(c, idx);
        if (!off)
            emit(c, rr((op - 0x1000000) | 0x204800, data, 27, a));
        else {
            c->cache_valid = cache;
            c->cache_local = (U)v.val;
            c->cache_hi = hi;
            emit(c, rr(0x8b204000, 16, 27, a));
            if (!scaled) {
                literal(c, 17, off);
                emit(c, rr(0x8b000000, 16, 16, 17));
            } else if (hi)
                emit(c, 0x91400210 | ((hi >> 12) << 10));
        }
    }
    if (off) {
        U lo = scaled ? off - hi : 0;
        emit(c, op | ((lo >> shift) << 10) | (16 << 5) | data);
    }
    return k < 14 && finish(c, next, t, direct);
}

static void compare(Compiler *c, U op, U next) {
    static const U conds[] = {0, 1, 11, 3, 12, 8, 13, 9, 10, 2};
    static const U fconds[] = {0, 1, 4, 12, 9, 10};
    U cond;
    if (op >= 91) {
        U wide = op >= 97, t = wide ? F64 : F32;
        U b = fp(c, pop(c, t)), a = fp(c, pop(c, t));
        emit(c, rr(0x1e202000 | (wide << 22), 0, a, b));
        cond = fconds[(op - 91) % 6];
    } else {
        U wide = op >= 80, t = wide ? I64 : I32, sf = wide << 31, k = (op - 69) % 11;
        U j = k ? pop(c, t) : 0, i = pop(c, t);
        if (!k && c->stack[i].kind == VK_FLAGS) {
            c->stack[i].val ^= 1;
            c->sp++;
            return;
        }
        if (k && c->stack[i].kind == VK_SHIFT && c->stack[j].kind != VK_SHIFT) {
            U tmp = i;
            i = j;
            j = tmp;
            if (k > 2) k = ((k - 3) ^ 2) + 3;
        }
        U a = gp(c, i);
        if ((next == 4 || next == 13) && (!k || (k <= 2 && constant(c->stack[j]) && !c->stack[j].val))) {
            push(c, I32, VK_ZERO_BRANCH, sf | (k == 2 ? 0x35000000 : 0x34000000) | a);
            return;
        }
        if (!k)
            cmpimm(c, a, 0, sf);
        else if (c->stack[j].kind == VK_SHIFT)
            emit(c, sf | 0x6b00001f | (a << 5) | c->stack[j].shift);
        else if (constant(c->stack[j]))
            cmpimm(c, a, c->stack[j].val, sf);
        else
            emit(c, rr(sf | 0x6b000000, 31, a, gp(c, j)));
        cond = k ? conds[k - 1] : 0;
    }
    push(c, I32, VK_FLAGS, cond);
}

static void select_value(Compiler *c, U t) {
    U idx = pop(c, I32), j = pop(c, t), i = pop(c, c->stack[j].type);
    CHECK(c->stack[j].type != V128);
    U cond;
    if (c->stack[idx].kind == VK_FLAGS)
        cond = c->stack[idx].val;
    else {
        cmpimm(c, gp(c, idx), 0, 0);
        cond = 1;
    }
    U a = gp(c, i), b = gp(c, j);
    emit(c, rr(0x9a800000 | (cond << 12), scratch(i), a, b));
    push(c, c->stack[i].type, VK_REG, 0);
}

static int folded(Compiler *c, U k, U sf, U d, U a, W v) {
    U bits = sf ? 64 : 32;
    if (!v && (k == 3 || k == 4 || k == 11 || k == 12))
        mov(c, d, a);
    else if (k == 12 && v == (sf ? UINT64_MAX : UINT32_MAX))
        emit(c, sf | 0x2a2003e0 | (a << 16) | d);
    else if (k == 3 || k == 4) {
        int imm = immediate(v);
        if (imm < 0) {
            imm = immediate(sf ? -v : (U)-v);
            k = 7 - k;
        }
        if (imm < 0) return 0;
        emit(c, sf | (k == 3 ? 0x11000000 : 0x51000000) | imm | (a << 5) | d);
    } else if (k >= 10 && k <= 12) {
        int mask = encode_logical_imm(v, bits);
        if (mask < 0) return 0;
        emit(c, sf | 0x12000000 | ((k - 10) << 29) | mask | (a << 5) | d);
    } else if (k >= 13) {
        U n = v & (bits - 1), base = sf ? 0x80400000 : 0;
        if (k >= 16) {
            if (k == 16) n = (-n) & (bits - 1);
            emit(c, rr(base | 0x13800000 | (n << 10), d, a, a));
        } else {
            U r = k == 13 ? (-n) & (bits - 1) : n, s = k == 13 ? bits - 1 - n : bits - 1;
            emit(c, base | (k == 14 ? 0x13000000 : 0x53000000) | (r << 16) | (s << 10) | (a << 5) | d);
        }
    } else
        return 0;
    return 1;
}

static int integer(Compiler *c, U op, Ins next) {
    U wide = op >= 121, t = wide ? I64 : I32, sf = wide << 31, k = (op - 103) % 18;
    U j = k >= 3 ? pop(c, t) : 0, i = pop(c, t);
    U direct = destination(c, next, t), d = direct ? direct : scratch(i);
    int logical = k >= 10 && k <= 12;
    int shifted = k == 3 || k == 4 || logical;
    if (k == 3 || k == 5 || logical) {
        Value lhs = c->stack[i], rhs = c->stack[j];
        if ((constant(lhs) && !constant(rhs) && !(shifted && rhs.kind == VK_SHIFT)) ||
            (shifted && lhs.kind == VK_SHIFT && rhs.kind != VK_SHIFT)) {
            U tmp = i;
            i = j;
            j = tmp;
        }
    }
    if (!direct && k >= 13 && k <= 15 && constant(c->stack[j]) && c->stack[i].kind == VK_LOCAL) {
        U l = c->stack[i].val, reg = c->local[l].reg;
        U amt = c->stack[j].val & (wide ? 63 : 31);
        if (reg && amt) {
            U kind = k == 13 ? 0 : k == 14 ? 2 : 1;
            push(c, t, VK_SHIFT, l);
            c->stack[i].shift = (reg << 16) | (kind << 22) | (amt << 10);
            return 0;
        }
    }
    U a = gp(c, i);
    if (k <= 1) {
        if (k) {
            emit(c, sf | 0x5ac00000 | (a << 5) | d);
            a = d;
        }
        emit(c, sf | 0x5ac01000 | (a << 5) | d);
    } else if (k == 2) {
        emit(c, (wide ? 0x9e670007 : 0x1e270007) | (a << 5));
        emit(c, 0x0e2058e7);
        emit(c, 0x0e31b8e7);
        emit(c, 0x0e013ce0 | d);
    } else if (!constant(c->stack[j]) || !folded(c, k, sf, d, a, c->stack[j].val)) {
        static const U ops[] = {0,          0,          0,          0x0b000000, 0x4b000000, 0x1b007c00,
                                0x1ac00c00, 0x1ac00800, 0x1ac00c00, 0x1ac00800, 0x0a000000, 0x2a000000,
                                0x4a000000, 0x1ac02000, 0x1ac02800, 0x1ac02400, 0x1ac02c00, 0x1ac02c00};
        if (shifted && c->stack[j].kind == VK_SHIFT) {
            emit(c, sf | ops[k] | d | (a << 5) | c->stack[j].shift);
            return finish(c, next, t, direct);
        }
        U b = gp(c, j);
        if (k >= 6 && k <= 9) {
            cmpimm(c, b, 0, sf);
            guard(c, 1, 2);
            if (k == 6) {
                emit(c, sf | 0x3100041f | (b << 5)); /* cmn divisor,#1 */
                U skip = c->n;
                emit(c, 0x54000001); /* Only INT_MIN / -1 overflows. */
                cmpimm(c, a, 1ull << (wide ? 63 : 31), sf);
                guard(c, 1, 3);
                patch(c, skip, c->n);
            }
        }
        if (k == 16) {
            emit(c, rr(sf | 0x4b000000, 17, 31, b));
            b = 17;
        }
        if (k == 8 || k == 9) {
            c->cache_valid = 0;
            emit(c, rr(sf | ops[k], 16, a, b));
            emit(c, rr(sf | 0x1b008000 | (a << 10), d, 16, b));
        } else
            emit(c, rr(sf | ops[k], d, a, b));
    }
    return finish(c, next, t, direct);
}

static void wide_mul(Compiler *c, U sub) {
    U b = gp(c, pop(c, I64)), i = pop(c, I64), a = gp(c, i);
    emit(c, rr(sub == 21 ? 0x9b407c00 : 0x9bc07c00, 7, a, b));
    emit(c, rr(0x9b007c00, scratch(i), a, b));
    mov(c, scratch(i + 1), 7);
    push(c, I64, VK_REG, 0);
    push(c, I64, VK_REG, 0);
}

static void floating(Compiler *c, U op) {
    U wide = op >= 153, t = wide ? F64 : F32, k = (op - 139) % 14;
    U j = k >= 7 ? pop(c, t) : 0, i = pop(c, t), d = scratch(i);
    if (k == 13) {
        c->cache_valid = 0;
        U a = gp(c, i), b = gp(c, j), sf = wide << 31;
        int sign = encode_logical_imm(1ull << (wide ? 63 : 31), wide ? 64 : 32);
        emit(c, rr(sf | 0x4a000000, 16, a, b));
        emit(c, sf | 0x12000210 | sign);
        emit(c, rr(sf | 0x4a000000, d, a, 16));
        push(c, t, VK_REG, 0);
        return;
    }
    static const U ops[] = {0x1e20c000, 0x1e214000, 0x1e24c000, 0x1e254000, 0x1e25c000,
                            0x1e244000, 0x1e21c000, 0x1e202800, 0x1e203800, 0x1e200800,
                            0x1e201800, 0x1e205800, 0x1e204800};
    U a = fp(c, i), b = k >= 7 ? fp(c, j) : 0;
    emit(c, rr(ops[k] | (wide << 22), d, a, b));
    push(c, t, VK_FREG, 0);
}

static void convert(Compiler *c, Ins in) {
    U op = in.op;
    if (op == 167) {
        U i = pop(c, I64);
        Value *v = &c->stack[i];
        if (v->kind == VK_LOCAL)
            v->kind = VK_LOCAL_W32;
        else if (v->kind == VK_CONST_I64) {
            v->kind = VK_CONST_I32;
            v->val = (U)v->val;
        } else {
            gp(c, i);
            v->kind = VK_WRAP_REG;
        }
        v->type = I32;
        c->sp++;
        return;
    }
    if (op == 252 || (op >= 168 && op <= 171) || (op >= 174 && op <= 177)) {
        U k = op == 252 ? in.a : op >= 174 ? op - 170 : op - 168;
        U wide = k >> 2, src = (k >> 1) & 1, uns = k & 1;
        U i = pop(c, src ? F64 : F32), a = fp(c, i), d = scratch(i);
        if (op != 252) {
            c->cache_valid = 0;
            /* Compare the truncated value against the exact half-open range.
             * Ordered comparisons reject NaNs and both infinities. */
            U exponent = (wide ? 64 : 32) - !uns, shift = src ? 52 : 23;
            W power = (W)(exponent + (src ? 1023 : 127)) << shift;
            emit(c, 0x1e25c007 | (src << 22) | (a << 5));
            literal(c, 16, uns ? 0 : power | (1ull << (src ? 63 : 31)));
            U move = src ? 0x9e670200 : 0x1e270200;
            emit(c, 0x9e6600c7); /* save d6 in x7 */
            emit(c, move | 6);
            emit(c, rr(0x1e202000 | (src << 22), 0, 7, 6));
            guard(c, 10, 3);
            literal(c, 16, power);
            emit(c, move | 6);
            emit(c, rr(0x1e202000 | (src << 22), 0, 7, 6));
            guard(c, 4, 3);
            emit(c, 0x9e6700e6);
        }
        emit(c, 0x1e380000 | (wide << 31) | (src << 22) | (uns << 16) | (a << 5) | d);
        push(c, wide ? I64 : I32, VK_REG, 0);
    } else if ((op >= 178 && op <= 181) || (op >= 183 && op <= 186)) {
        U wide = op >= 183, k = op - (wide ? 183 : 178);
        U i = pop(c, k >= 2 ? I64 : I32), a = gp(c, i);
        emit(c, 0x1e220000 | ((k >> 1) << 31) | (wide << 22) | ((k & 1) << 16) | (a << 5) | scratch(i));
        push(c, wide ? F64 : F32, VK_FREG, 0);
    } else if (op == 182 || op == 187) {
        U i = pop(c, op == 182 ? F64 : F32), a = fp(c, i);
        emit(c, (op == 182 ? 0x1e624000 : 0x1e22c000) | (a << 5) | scratch(i));
        push(c, op == 182 ? F32 : F64, VK_FREG, 0);
    } else if (op >= 188 && op <= 191) {
        static const U from[] = {F32, F64, I32, I64}, to[] = {I32, I64, F32, F64};
        U i = pop(c, from[op - 188]);
        gp(c, i);
        c->stack[i].type = to[op - 188];
        c->sp++;
    } else {
        U t = op >= 194 ? I64 : I32, i = pop(c, t), a = gp(c, i), d = scratch(i);
        U out = op == 192 || op == 193 ? I32 : I64;
        if (op == 173)
            emit(c, rr(0x2a000000, d, 31, a));
        else {
            U n = op == 172 || op == 196 ? 31 : op == 192 || op == 194 ? 7 : 15;
            emit(c, (out == I64 ? 0x93400000 : 0x13000000) | (n << 10) | (a << 5) | d);
        }
        push(c, out, VK_REG, 0);
    }
}

/* Integer SIMD emitted by kwemu. q16..q22 mirror the operand window,
 * q23..q31 are leaf locals. q0..q6 are reserved for scalar FP. */
static void vector_literal(Compiler *c, U d, const uint8_t *p) {
    W v[2];
    memcpy(v, p, sizeof v);
    literal(c, 17, v[0]);
    emit(c, 0x9e670220 | d);
    literal(c, 17, v[1]);
    emit(c, 0x4e181e20 | d);
}

static void vector_op(Compiler *c, Ins in) {
    U k = in.a;
    if (!k || k == 11 || k == 92 || k == 93) {
        U data = k == 11 ? vector_reg(c, pop(c, V128)) : 0;
        U i = pop(c, I32), a = gp(c, i), off = in.imm;
        U scale = k == 92 ? 2 : k == 93 ? 3 : 4;
        U op = k == 11 ? 0x3d800000 : k == 92 ? 0xbd400000 : k == 93 ? 0xfd400000 : 0x3dc00000;
        emit(c, rr(0x8b204000, 17, 27, a));
        if (off & ((1u << scale) - 1) || (off >> scale) >= 4096) {
            literal(c, 7, off);
            emit(c, rr(0x8b000000, 17, 17, 7));
            off = 0;
        }
        if (k != 11) data = 16 + scratch(i);
        emit(c, op | ((off >> scale) << 10) | (17 << 5) | data);
        if (k == 11) return;
    } else if (k == 12)
        vector_literal(c, 16 + scratch(c->sp), (const uint8_t *)(uintptr_t)in.imm);
    else if (k >= 15 && k <= 18) {
        U a = gp(c, pop(c, k == 18 ? I64 : I32));
        emit(c, 0x4e000c00 | (1u << (16 + k - 15)) | (a << 5) | (16 + scratch(c->sp)));
    } else if (k >= 21 && k <= 30) {
        U size = k <= 23 ? 0 : k <= 26 ? 1 : k <= 28 ? 2 : 3;
        CHECK(in.imm < (16u >> size));
        U lane = (2 * in.imm + 1) << (16 + size);
        U t = size == 3 ? I64 : I32;
        if (k == 23 || k == 26 || k == 28 || k == 30) {
            U a = gp(c, pop(c, t)), d = vector_reg(c, pop(c, V128));
            emit(c, 0x4e001c00 | lane | (a << 5) | d);
        } else {
            U a = vector_reg(c, pop(c, V128));
            U op = k == 21 || k == 24 ? 0x0e002c00 : k == 29 ? 0x4e003c00 : 0x0e003c00;
            emit(c, op | lane | (a << 5) | scratch(c->sp));
            push(c, t, VK_REG, 0);
            return;
        }
    } else if (k == 83) {
        U a = vector_reg(c, pop(c, V128)), d = scratch(c->sp);
        emit(c, 0x6e30a800 | (a << 5) | a); /* umaxv */
        emit(c, 0x0e013c00 | (a << 5) | d);
        cmpimm(c, d, 0, 0);
        push(c, I32, VK_FLAGS, 1);
        return;
    } else if (vector_extend(k)) {
        /* extend_{low,high}: SSHLL/USHLL with a zero shift. */
        U a = vector_reg(c, pop(c, V128)), variant = (k & 31) - 7;
        U size = (k - 0x87) >> 5;
        emit(c, 0x0f00a400 | ((variant & 1) << 30) | ((variant >> 1) << 29) |
                    (8u << (16 + size)) | (a << 5) | a);
    } else if (k == 77 || k == 98) {
        U a = vector_reg(c, pop(c, V128));
        emit(c, (k == 77 ? 0x6e205800 : 0x4e205800) | (a << 5) | a);
    } else {
        U mask = k == 82 ? vector_reg(c, pop(c, V128)) : 0;
        U b = vector_reg(c, pop(c, V128)), a = vector_reg(c, pop(c, V128));
        if (k == 13) {
            const uint8_t *p = (const uint8_t *)(uintptr_t)in.imm;
            for (U i = 0; i < 16; i++) CHECK(p[i] < 32);
            /* TBL needs consecutive registers even at window wrap. */
            if (b != a + 1) {
                vector_move(c, 7, a + 1);
                vector_move(c, a + 1, b);
                vector_literal(c, b, p);
                emit(c, rr(0x4e002000, a, a, b));
                vector_move(c, a + 1, 7);
            } else {
                vector_literal(c, 7, p);
                emit(c, rr(0x4e002000, a, a, 7));
            }
        } else if (k == 82)
            emit(c, rr(0x6ee01c00, a, b, mask)); /* bif */
        else {
            emit(c, rr(vector_binary[k], a, a, b));
        }
    }
    push(c, V128, VK_VECTOR, 0);
}

/* Pass two handles unreachable arms structurally, without reading
 * operands from the polymorphic part of the Wasm value stack. */
static void generate(Compiler *c) {
    prologue(c);
    c->blocks[0] = (Block){.type = I64};
    c->depth = 1;
    for (U n = 0; n < c->ni; n++) {
        Ins in = c->ins[n], next = c->ins[n + 1];
        U op = in.op;
        if (c->blocks[c->depth - 1].dead && op != 2 && op != 3 && op != 4 && op != 5 && op != 11)
            continue;
        reserve(c, c->sp);
        /* NZCV can only be pending at the top, for one of these consumers. */
        if (c->sp && c->stack[c->sp - 1].kind == VK_FLAGS && op != 4 && op != 13 && op != 27 &&
            op != 28 && op != 69)
            gp(c, c->sp - 1);
        if (op <= 19)
            control(c, in);
        else if (op == 26)
            pop(c, 0);
        else if (op == 27 || op == 28)
            select_value(c, in.a);
        else if (op >= 32 && op <= 34) {
            U t = c->local[in.a].type;
            if (t == V128) {
                Local *l = &c->local[in.a];
                if (op == 32) {
                    U d = 16 + scratch(c->sp);
                    if (l->reg) vector_move(c, d, l->reg);
                    else vector_io(c, d, l->slot, 1);
                    push(c, t, VK_VECTOR, 0);
                } else {
                    U a = vector_reg(c, pop(c, t));
                    if (l->reg) vector_move(c, l->reg, a);
                    else vector_io(c, a, l->slot, 0);
                    if (op == 34) c->sp++;
                }
                continue;
            }
            if (op != 32) {
                U i = pop(c, t);
                snapshot(c, in.a);
                Local *l = &c->local[in.a];
                Value v = c->stack[i];
                if (l->reg)
                    materialize(c, i, l->reg);
                else
                    assign(c, in.a, constant(v) && !v.val ? 31 : gp(c, i));
            }
            if (op != 33) push(c, t, VK_LOCAL, in.a);
        } else if (op <= 62)
            n += memory(c, in, next);
        else if (op <= 68)
            push(c, I32 - (op - 65), op & 1 ? VK_CONST_I32 : VK_CONST_I64, in.imm);
        else if (op <= 102)
            compare(c, op, next.op);
        else if (op <= 138)
            n += integer(c, op, next);
        else if (op <= 166)
            floating(c, op);
        else if (op == 253)
            vector_op(c, in);
        else if (op == 252 && in.a >= 21)
            wide_mul(c, in.a);
        else
            convert(c, in);
    }
    CHECK(!c->depth);
    U bytes = ((spill_slot(c, c->spills) + 1) & ~1u) * 8;
    /* A function with no saved registers, slots or spills needs no
     * adjustments. Re-emit this rare case to keep branch offsets exact. */
    if (!bytes && !c->frameless) {
        c->frameless = 1;
        c->n = c->nr = c->frame_patch = c->cache_valid = 0;
        generate(c);
        return;
    }
    /* Large frames use the shifted imm12 form, leaving x8 available. */
    if (bytes >= 4096) bytes = (bytes + 4095) & ~4095u;
    while (c->frame_patch) {
        U at = c->frame_patch - 1, link = c->words[at];
        c->frame_patch = link & 0x7fffffff;
        c->words[at] = (link >> 31 ? 0x910003ff : 0xd10003ff) | immediate(bytes);
    }
}

/* Sorted, coalescing free ranges. There can be at most one more hole
 * than live slots. A replacement is staged before releasing the old code. */
static void release(KwJit *kw, Range r) {
    U i = 0;
    Range *p = kw->ranges;
    while (i < kw->nfree && p[i].start < r.start)
        i++;
    if (i && p[i - 1].start + p[i - 1].size == r.start) {
        i--;
        p[i].size += r.size;
    } else {
        memmove(p + i + 1, p + i, (kw->nfree - i) * sizeof(*p));
        kw->nfree++;
        p[i] = r;
    }
    if (i + 1 < kw->nfree && p[i].start + p[i].size == p[i + 1].start) {
        p[i].size += p[i + 1].size;
        kw->nfree--;
        memmove(p + i + 1, p + i + 2, (kw->nfree - i - 1) * sizeof(*p));
    }
    kw->live -= r.size;
}

KwJit *kw_jit_create(CwJit *j, int disabled) {
    KwJit *kw = calloc(1, sizeof(*kw));
    if (!kw) return NULL;
    kw->j = j;
    if (disabled) return kw;
    const U *meta = j->image->meta, base = (meta[CW_META_WORDS] + 15) & ~15u;
    size_t end = j->image->code_bytes / 4;
    if (base >= end || end > 1u << 25 || j->vm[TABLE_LEN] > MAX_TABLE ||
        meta[CW_META_FUNCTAB] + meta[CW_META_NFUNCS] > base)
        return kw;
    kw->limit = j->vm[TABLE_LEN];
    kw->ranges[0] = (Range){base, end - base};
    kw->nfree = 1;
    kw->compiler = malloc(sizeof(Compiler));
    if (!kw->compiler) return kw;
    /* arm_trap uses META_WORDS as its PC limit. Include the dynamic arena
     * for this runner without changing the shared cache descriptor. */
    kw->original_image = j->image;
    kw->view = *j->image;
    kw->view.meta[CW_META_WORDS] = (U)end;
    j->image = &kw->view;
    const char *caps = getenv("CW_KWEMU_JIT_CAPS");
    kw->caps = caps ? (U)strtoul(caps, NULL, 0)
                    : KW_CAP_AVAILABLE | KW_CAP_MEM32 | KW_CAP_TABLE | KW_CAP_SIMD | KW_CAP_TAIL | KW_CAP_CHAIN |
                          KW_CAP_WIDE_MUL;
    return kw;
}

U kw_host_jit_caps(const KwJit *kw) {
    return kw ? kw->caps : 0;
}

/* The original functab branch is saved across replacements. Resolve the
 * image-relative trap exits and ADRP instructions before changing either
 * the allocator or executable memory. */
static int install(Compiler *c, U slot) {
    if (setjmp(c->fail)) return -1;
    KwJit *kw = c->kw;
    CwJit *j = kw->j;
    U *code = j->image->code;
    const U *meta = j->image->meta;
    CHECK(slot < kw->limit);
    W func = j->vm[TABLE + slot];
    CHECK(func < meta[CW_META_NFUNCS] && func < CW_JIT_MAX_FUNCS);
    CHECK(!kw->owner[func] || kw->owner[func] == slot + 1);
    U tab = meta[CW_META_FUNCTAB], at = tab + func;
    Slot *s = &kw->slots[slot];
    CHECK((code[at] >> 26) == 5 && (!s->range.size || s->func == func));
    W sig = j->vm[FUNCS + 2 * func + 1];
    CHECK(((sig >> 16) & 65535) == 4 && (sig >> 48) == 1);
    c->canon = sig & 65535;
    /* kwemu's stubs have a contiguous run of immutable function types.
     * Check the loaded function number, so table changes remain safe. */
    if (!kw->chain_count) {
        U lo = func, hi = func + 1;
        while (lo && (j->vm[FUNCS + 2 * (lo - 1) + 1] & 65535) == c->canon) lo--;
        while (hi < meta[CW_META_NFUNCS] && (j->vm[FUNCS + 2 * hi + 1] & 65535) == c->canon) hi++;
        kw->chain_first = lo;
        kw->chain_count = hi - lo;
        kw->chain_type = c->canon;
    }
    module(c);
    decode(c);
    generate(c);
    U size = (c->n + 15) & ~15u, i = 0;
    while (i < kw->nfree && kw->ranges[i].size < size)
        i++;
    CHECK(i < kw->nfree);
    Range *r = &kw->ranges[i];
    U entry = r->start;
    U jump = 0x14000000 | disp(c, at, entry, 26);
    for (U k = 0; k < c->nr; k++) {
        U p = c->reloc[k];
        if (c->words[p] == 0x14000000)
            c->words[p] |= disp(c, entry + p, meta[CW_META_TRAP_EXIT], 26);
        else {
            uintptr_t addr = (uintptr_t)(code + tab);
            U pages = (addr >> 12) - ((uintptr_t)(code + entry + p) >> 12);
            c->words[p] |= ((pages & 3) << 29) | (((pages >> 2) & 0x7ffff) << 5);
            c->words[p + 1] |= (addr & 4095) << 10;
        }
    }
    r->start += size;
    r->size -= size;
    if (!r->size) {
        kw->nfree--;
        memmove(r, r + 1, (kw->nfree - i) * sizeof(*r));
    }
    if (!s->range.size) {
        s->original = code[at];
        s->func = func;
        kw->owner[func] = slot + 1;
    }
    pthread_jit_write_protect_np(0);
    memcpy(code + entry, c->words, c->n * 4);
    code[at] = jump;
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code + entry, c->n * 4);
    sys_icache_invalidate(code + at, 4);
    if (s->range.size) release(kw, s->range);
    s->range = (Range){entry, size};
    kw->live += size;
    if (kw->peak < kw->live) kw->peak = kw->live;
    kw->emitted += c->n;
    return 0;
}

int kw_host_jit_compile(KwJit *kw, W ptr, W len, U slot, U flags) {
    (void)flags;
    if (!kw || !kw->caps) return -1;
    W start = clock_gettime_nsec_np(CLOCK_MONOTONIC), limit = kw->j->ctx->reserved[0];
    int rc = -1;
    if (ptr <= limit && len <= limit - ptr && len <= MAX_BODY) {
        Compiler *c = kw->compiler;
        c->kw = kw;
        c->p = kw->j->mem + ptr;
        c->end = c->p + len;
        c->n = c->ni = c->nlabels = c->nlocal = c->table = c->calls = c->nr = 0;
        c->sp = c->spills = c->frame_patch = c->cache_valid = c->vectors = c->frameless = 0;
        rc = install(c, slot);
    }
    kw->ns += clock_gettime_nsec_np(CLOCK_MONOTONIC) - start;
    if (rc)
        kw->failed++;
    else
        kw->compiled++;
    return rc;
}

void kw_host_jit_free(KwJit *kw, U slot) {
    if (!kw || slot >= kw->limit) return;
    Slot *s = &kw->slots[slot];
    if (!s->range.size) return;
    const CwJitImage *im = kw->j->image;
    U *at = im->code + im->meta[CW_META_FUNCTAB] + s->func;
    pthread_jit_write_protect_np(0);
    *at = s->original;
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(at, 4);
    release(kw, s->range);
    kw->owner[s->func] = 0;
    *s = (Slot){0};
    kw->freed++;
}

void kw_jit_destroy(KwJit *kw) {
    if (!kw) return;
    fprintf(stderr,
            "  kwemu JIT:      caps=%u, %llu compiled, %llu failures, %llu freed, %.2f ms, %.2f MiB "
            "emitted, %.2f MiB peak\n",
            kw->caps, kw->compiled, kw->failed, kw->freed, kw->ns / 1e6, kw->emitted / 262144.,
            kw->peak / 262144.);
    for (U i = 0; i < kw->limit; i++)
        kw_host_jit_free(kw, i);
    if (kw->original_image) kw->j->image = kw->original_image;
    free(kw->compiler);
    free(kw);
}
