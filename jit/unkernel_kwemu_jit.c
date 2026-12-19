/* Native compiler for kwemu's single-function, memory32 Wasm regions.
 * Each instance (a sandbox or a vCPU) runs on one thread and owns one arena and one
 * slot table; the compiled kernel image itself is shared and never written. The
 * cooperative fibers never switch during compilation. Staging buffers live off fiber stacks.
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
    TABLE = 3104,
    FUNCS = 68640,
    MAX_TABLE = 16384,
    MAX_BODY = 65536,
    MAX_WORDS = 262144,
    MAX_LOCALS = 1024,
    MAX_STACK = 1024,
    MAX_POOL = 8192,
    MAX_BLOCKS = 16384,
    MAX_CASES = 64,
    MAX_CALLS = 8192,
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
    KW_CAP_FMA = 64, /* relaxed multiply-adds are fused: FMLA and FMLS */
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
    Range range, better; /* the first tier's code, then the second's: both stay until the slot is freed */
    U func, id;
} Slot;

typedef struct {
    U op, a;
    W imm;
} Ins;

typedef struct {
    U type, heat, reg, slot, read_before_def, def_at_entry;
} Local;

enum { VK_CONST_I32, VK_CONST_I64, VK_LOCAL, VK_FLAGS, VK_REG, VK_FREG, VK_SPILL, VK_ZERO_BRANCH,
       VK_LOCAL_W32, VK_WRAP_REG, VK_SHIFT, VK_SHIFT_REG, VK_VECTOR, VK_VLOCAL };

typedef struct {
    U type, kind;
    W val;
    U shift; /* A64 shifted operand including Rm: a local (val) or the window register */
} Value;

typedef struct {
    U op, height, type, start, links, otherwise, dead, entry_dead, id, reached;
} Block;

/* An arm of an `if` that rarely runs: its code goes behind the rest of the function. */
typedef struct {
    U at, from, to, type, parent, back; /* the branch to it, its instructions, where it rejoins */
} Cold;

/* 16 bytes loaded relative to the pc, stored behind the code. */
typedef struct {
    U at;
    W lo, hi;
} Constant;

typedef struct {
    jmp_buf fail;
    const uint8_t *p, *end, *module, *module_end;
    U n, ni, nlabels, nlocal, table, calls;
    U frameless, vectors, cache_valid, cache_local, cache_hi;
    Ins ins[MAX_BODY + 1];
    U labels[MAX_BODY];
    Local local[MAX_LOCALS];
    U words[MAX_WORDS], reloc[MAX_WORDS], nr;
    Value stack[MAX_STACK];
    Block blocks[MAX_STACK];
    U depth, sp, spills, base, saved, temps, frame_patch, canon;
    U vsaved, vhomes; /* d8, d9... to save; caller-saved or half-saved vector homes */
    Constant pool[MAX_POOL];
    U npool, calls_at[MAX_CALLS], ncalls;
    /* Every block by number, so that cold arms find their labels again: the code address of the
     * label, the operands below it and its parent. */
    struct {
        U label, height, type, parent;
    } label[MAX_BLOCKS];
    U nblocks;
    Cold cold[MAX_BLOCKS];
    U ncold;
    /* kwemu enters a region's blocks through a br_table at the head of a loop. Once a case has
     * its address, a jump to the loop with a constant index goes there at once. */
    U switch_loop, switch_local, switch_depth, switch_cases, switch_table, switch_at[MAX_CASES];
    KwJit *kw;
} Compiler;

struct KwJit {
    CwJit *j;
    KwSlots table;
    Compiler *compiler;
    U caps, limit, nfree, live, peak;
    U chain_first, chain_count, chain_type;
    Range ranges[MAX_TABLE + 2];
    Slot slots[MAX_TABLE];
    uint16_t owner[CW_JIT_MAX_FUNCS]; /* slot + 1, zero for unpatched */
    W compiled, failed, freed, emitted, ns;
    pthread_mutex_t lock; /* ranges and slots: the helper threads publish under it */
    W optimized, declined, opt_ns, opt_emitted;
    W fast[4096], leave; /* by function from chain_first: where a region of the second tier continues */
    U no_tier2;
    U ids;
#ifdef CW_KWEMU_PROFILE
    FILE *prof_pack;
    U prof_port, prof_count, prof_start, prof_end, prof_seq[2][MAX_TABLE];
#endif
    U rejects[5][256]; /* compiles that failed at an opcode: plain, 0xFC, 0xFD < 256, 0xFD >= 256, 0xFE */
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

/* The SIMD instructions that are one AArch64 instruction, or two with an inverted result.
 * Everything else is in vector_op(). */
enum { VF_NONE, VF_OTHER, VF_UNARY, VF_BINARY, VF_SWAPPED, VF_INVERTED };
typedef struct {
    U word, form;
} VecOp;
#define UN(w) {w, VF_UNARY}
#define BIN(w) {w, VF_BINARY}
#define SWAP(w) {w, VF_SWAPPED}
#define INV(w) {w, VF_INVERTED}
#define OTHER {0, VF_OTHER}
#define COMPARE(sz) INV(0x6e208c00 | sz), SWAP(0x4e203400 | sz), SWAP(0x6e203400 | sz), BIN(0x4e203400 | sz), \
                    BIN(0x6e203400 | sz), SWAP(0x4e203c00 | sz), SWAP(0x6e203c00 | sz), BIN(0x4e203c00 | sz), \
                    BIN(0x6e203c00 | sz)
#define FCOMPARE(sz) BIN(0x4e20e400 | sz), INV(0x4e20e400 | sz), SWAP(0x6ea0e400 | sz), BIN(0x6ea0e400 | sz), \
                     SWAP(0x6e20e400 | sz), BIN(0x6e20e400 | sz)
#define EXTEND(sz) UN(0x0f00a400 | sz), UN(0x4f00a400 | sz), UN(0x2f00a400 | sz), UN(0x6f00a400 | sz)
#define EXTMUL(sz) BIN(0x0e20c000 | sz), BIN(0x4e20c000 | sz), BIN(0x2e20c000 | sz), BIN(0x6e20c000 | sz)
#define B8 0u
#define H16 (1u << 22)
#define S32 (2u << 22)
#define D64 (3u << 22)
#define FD (1u << 22)
static const VecOp vec_ops[256] = {
    [0x00] = OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, /* loads, store */
    [0x0c] = OTHER, OTHER, BIN(0x4e000000), OTHER, OTHER, OTHER, OTHER, /* const, shuffle, swizzle (tbl), splats */
    [0x13] = UN(0x4e040400), UN(0x4e080400), /* f32x4.splat, f64x2.splat: see vector_op */
    [0x15] = OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER,
    [0x23] = BIN(0x6e208c00), COMPARE(B8),
    [0x2d] = BIN(0x6e608c00), COMPARE(H16),
    [0x37] = BIN(0x6ea08c00), COMPARE(S32),
    [0x41] = FCOMPARE(0u), FCOMPARE(FD),
    [0x4d] = UN(0x6e205800), BIN(0x4e201c00), BIN(0x4e601c00), BIN(0x4ea01c00), BIN(0x6e201c00),
    [0x52] = OTHER, OTHER, /* bitselect, any_true */
    [0x54] = OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, OTHER, /* lane and zero loads, lane stores */
    [0x5e] = UN(0x0e616800), UN(0x0e617800), /* fcvtn, fcvtl */
    [0x60] = UN(0x4e20b800), UN(0x6e20b800), UN(0x4e205800), OTHER, {0, VF_NONE}, OTHER, OTHER,
    [0x67] = UN(0x4ea18800), UN(0x4e219800), UN(0x4ea19800), UN(0x4e218800), /* f32x4 ceil, floor, trunc, nearest */
    [0x6b] = OTHER, OTHER, OTHER, BIN(0x4e208400), BIN(0x4e200c00), BIN(0x6e200c00), BIN(0x6e208400),
             BIN(0x4e202c00), BIN(0x6e202c00),
    [0x74] = UN(0x4ee18800), UN(0x4e619800), /* f64x2 ceil, floor */
    [0x76] = BIN(0x4e206c00), BIN(0x6e206c00), BIN(0x4e206400), BIN(0x6e206400),
    [0x7a] = UN(0x4ee19800), BIN(0x6e201400), /* f64x2 trunc, i8x16 avgr_u */
    [0x7c] = UN(0x4e202800), UN(0x6e202800), UN(0x4e602800), UN(0x6e602800), /* extadd_pairwise */
    [0x80] = UN(0x4e60b800), UN(0x6e60b800), BIN(0x6e60b400), OTHER, {0, VF_NONE}, OTHER, OTHER,
    [0x87] = EXTEND(8u << 16), OTHER, OTHER, OTHER, BIN(0x4e608400), BIN(0x4e600c00), BIN(0x6e600c00),
             BIN(0x6e608400), BIN(0x4e602c00), BIN(0x6e602c00),
    [0x94] = UN(0x4e618800), BIN(0x4e609c00), BIN(0x4e606c00), BIN(0x6e606c00), BIN(0x4e606400), BIN(0x6e606400),
    [0x9b] = BIN(0x6e601400), EXTMUL(B8),
    [0xa0] = UN(0x4ea0b800), UN(0x6ea0b800),
    [0xa3] = OTHER,
    [0xa7] = EXTEND(16u << 16), OTHER, OTHER, OTHER, BIN(0x4ea08400),
    [0xb1] = BIN(0x6ea08400),
    [0xb5] = BIN(0x4ea09c00), BIN(0x4ea06c00), BIN(0x6ea06c00), BIN(0x4ea06400), BIN(0x6ea06400), OTHER,
    [0xbc] = EXTMUL(H16), UN(0x4ee0b800), UN(0x6ee0b800),
    [0xc3] = OTHER,
    [0xc7] = EXTEND(32u << 16), OTHER, OTHER, OTHER, BIN(0x4ee08400),
    [0xd1] = BIN(0x6ee08400),
    [0xd5] = OTHER, BIN(0x6ee08c00), INV(0x6ee08c00), SWAP(0x4ee03400), BIN(0x4ee03400), SWAP(0x4ee03c00), BIN(0x4ee03c00),
    [0xdc] = EXTMUL(S32),
    [0xe0] = UN(0x4ea0f800), UN(0x6ea0f800), {0, VF_NONE}, UN(0x6ea1f800), BIN(0x4e20d400), BIN(0x4ea0d400), BIN(0x6e20dc00),
             BIN(0x6e20fc00), BIN(0x4ea0f400), BIN(0x4e20f400), OTHER, OTHER,
    [0xec] = UN(0x4ee0f800), UN(0x6ee0f800), {0, VF_NONE}, UN(0x6ee1f800), BIN(0x4e60d400), BIN(0x4ee0d400), BIN(0x6e60dc00),
             BIN(0x6e60fc00), BIN(0x4ee0f400), BIN(0x4e60f400), OTHER, OTHER,
    [0xf8] = UN(0x4ea1b800), UN(0x6ea1b800), UN(0x4e21d800), UN(0x6e21d800), OTHER, OTHER, OTHER, OTHER
};

/* Atomics come in runs of i32, i64, i32 8, i32 16, i64 8, i64 16, i64 32: log2 of the bytes. */
static U atomic_size(U sub) {
    static const uint8_t sizes[] = {2, 3, 0, 1, 0, 1, 2};
    return sizes[(sub - 0x10) % 7];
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
            c->blocks[depth].start = c->ni - 1;
            c->blocks[depth++].op = op;
            loops += op == 3;
            seen_block |= op != 4;
        } else if (op == 5) {
            CHECK(depth > 1);
            c->ins[c->blocks[depth - 1].start].imm |= (W)(c->ni - 1) << 32;
        } else if (op == 11) {
            depth--;
            if (depth && c->blocks[depth].op == 3) loops--;
            if (depth) c->ins[c->blocks[depth].start].imm |= c->ni - 1; /* of an if: else << 32 | end */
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
            CHECK(sub < 256 ? vec_ops[sub].form != VF_NONE : sub >= 0x105 && sub <= 0x108);
            if (sub <= 11 || (sub >= 0x54 && sub <= 0x5d)) {
                static const uint8_t align[] = {4, 3, 3, 3, 3, 3, 3, 0, 1, 2, 3, 4};
                CHECK(u32(c) <= (sub <= 11 ? align[sub] : sub >= 0x5c ? sub - 0x5a : (sub - 0x54) & 3));
                in->imm = u32(c);
                if (sub >= 0x54 && sub <= 0x5b) {
                    U lane = byte(c);
                    CHECK(lane < 16u >> ((sub - 0x54) & 3));
                    in->imm |= (W)lane << 32;
                }
            } else if (sub == 12 || sub == 13) {
                CHECK(c->end - c->p >= 16);
                in->imm = (uintptr_t)c->p;
                for (U i = 0; i < 16; i++) CHECK(sub == 12 || c->p[i] < 32);
                c->p += 16;
            } else if (sub >= 21 && sub <= 34) {
                static const uint8_t lanes[] = {16, 16, 16, 8, 8, 8, 4, 4, 2, 2, 4, 4, 2, 2};
                in->imm = byte(c);
                CHECK(in->imm < lanes[sub - 21]);
            }
        } else if (op == 254) {
            U sub = in->a = u32(c);
            CHECK(sub == 3 || (sub >= 0x10 && sub <= 0x4e)); /* no wait or notify: compiled code never blocks */
            if (sub == 3)
                expect(c, 0);
            else {
                CHECK(u32(c) == atomic_size(sub));
                in->imm = u32(c);
            }
        } else if (op == 252) {
            in->a = u32(c);
            CHECK(in->a <= 7 || in->a == 21 || in->a == 22);
        } else
            CHECK(op <= 1 || op == 15 || op == 26 || op == 27 || (op >= 69 && op <= 196));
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

static int encode_logical_imm(W v, U bits);

static void literal(Compiler *c, U d, W v) {
    U parts = 0;
    for (U i = 0; i < 64; i += 16) parts += (v >> i & 65535) != 0 && (v >> i & 65535) != 65535;
    int neg = (v >> 48) == 65535, mask = parts > 1 ? encode_logical_imm(v, 64) : -1;
    if (mask >= 0) {
        emit(c, 0xb20003e0 | mask | d); /* orr d, xzr, #mask */
        return;
    }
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
    Value *v = &c->stack[i];
    if (v->kind == VK_VLOCAL) return c->local[v->val].reg;
    U r = 16 + scratch(i);
    if (v->kind == VK_SPILL) {
        vector_io(c, r, spill_slot(c, i), 1);
        v->kind = VK_VECTOR;
    }
    CHECK(v->kind == VK_VECTOR);
    return r;
}

static void vector_move(Compiler *c, U d, U a) {
    if (d != a) emit(c, rr(0x4ea01c00, d, a, a));
}

static int references(Value v, U l) {
    return (v.kind == VK_LOCAL || v.kind == VK_LOCAL_W32 || v.kind == VK_SHIFT || v.kind == VK_VLOCAL) && v.val == l;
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
    case VK_SHIFT_REG: {
        U by = v->shift >> 10 & 63, src = v->shift >> 16 & 31, kind = v->shift >> 22 & 3;
        U sf = v->type == I64 ? 0x80400000 : 0, bits = sf ? 64 : 32;
        U first = kind ? by : bits - by, last = kind ? bits - 1 : bits - 1 - by;
        emit(c, sf | (kind == 2 ? 0x13000000 : 0x53000000) | first << 16 | last << 10 | src << 5 | r);
        break;
    }
    case VK_FREG:
        emit(c, (v->type == F32 || v->type == I32 ? 0x1e260000 : 0x9e660000) | (scratch(i) << 5) | r);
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
        emit(c, (v->type == F32 || v->type == I32 ? 0x1e270000 : 0x9e670000) | (src << 5) | r);
        v->kind = VK_FREG;
    }
    return r;
}

static void spill(Compiler *c, U i) {
    Value *v = &c->stack[i];
    if (v->kind == VK_SPILL) return;
    if (c->spills <= i) c->spills = i + 1;
    if (v->kind == VK_VECTOR || v->kind == VK_VLOCAL)
        vector_io(c, vector_reg(c, i), spill_slot(c, i), 0);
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
        if (k == VK_REG || k == VK_WRAP_REG || k == VK_SHIFT_REG || k == VK_VECTOR || k == VK_FREG) spill(c, i - 7);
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
            else if (v->kind == VK_VLOCAL) {
                vector_move(c, 16 + scratch(i), c->local[l].reg);
                v->kind = VK_VECTOR;
            } else {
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
        for (U i = 0; i < c->vsaved; i += 2) /* ldp d8, d9... */
            emit(c, 0x6d4003e0 | ((start + c->saved + i) << 15) | ((9 + i) << 10) | (8 + i));
        if (c->calls) pair(c, 29, 0, 1);
    }
    /* Thread the frame fixups through the placeholder instructions. */
    emit(c, c->frame_patch | ((U)restore << 31));
    c->frame_patch = c->n;
    if (!restore) {
        if (c->calls) pair(c, 29, 0, 0);
        for (U i = 0; i < c->saved; i += 2)
            pair(c, 19 + i, i + start, 0);
        for (U i = 0; i < c->vsaved; i += 2)
            emit(c, 0x6d0003e0 | ((start + c->saved + i) << 15) | ((9 + i) << 10) | (8 + i));
    }
}

/* Homes of vector locals, hottest first: q23..q29, then q8..q15, whose low halves the caller
 * wants back. q16..q22 are the operand window, q7, q30 and q31 scratch. */
static void vector_homes(Compiler *c) {
    U used = 0, n = 0;
    for (U i = 0; i < c->nlocal; i++)
        if (c->local[i].type == V128 && c->local[i].reg) used++; /* a second pass over a small function */
    for (n = used; n < 15; n++) {
        Local *best = NULL;
        for (U i = 0; i < c->nlocal; i++) {
            Local *l = &c->local[i];
            if (l->type == V128 && !l->reg && l->heat && (!best || l->heat > best->heat)) best = l;
        }
        if (!best) break;
        best->reg = n < 7 ? 23 + n : n + 1;
    }
    c->vhomes = n;
    c->vsaved = n > 7 ? (n - 7 + 1) & ~1u : 0;
}

/* The outer JIT pins two registers across Wasm calls: x25 is the native stack limit and x29 the
 * packed logical depth and value-stack base (src/arm64_inline_call.clvr, src/jit_stack.clvr).
 * A function that calls Wasm code leaves x25 alone, keeping x19..x24 and x26 as callee-saved
 * homes and x9..x15 as caller-saved ones; call sites reload x29 from the frame (indirect()). */
static U gpr_home(const Compiler *c, U used) {
    if (!c->calls) return used < 8 ? 19 + used : used == 15 ? 8 : used + 1;
    return used < 6 ? 19 + used : used == 6 ? 26 : used + 2;
}

/* Frame slots: FP/LR, saved register pairs, saved vector halves, caller-save homes, cold
 * locals, then one spill slot per operand depth. */
static void prologue(Compiler *c) {
    U used = 0;
    for (; used < (c->calls ? 14u : 16u); used++) {
        Local *best = NULL;
        for (U i = 0; i < c->nlocal; i++) {
            Local *l = &c->local[i];
            if (l->type != V128 && !l->reg && l->heat && (!best || l->heat > best->heat)) best = l;
        }
        if (!best) break;
        best->reg = gpr_home(c, used);
    }
    U callee = c->calls ? 7 : 8; /* homes in callee-saved registers */
    c->saved = used < callee ? (used + 1) & ~1u : 8;
    c->temps = c->calls && used > callee ? used - callee : 0;
    vector_homes(c);
    c->base = 2 * c->calls + c->saved + c->vsaved + c->temps;
    if (c->calls && c->vhomes) c->base = ((c->base + 1) & ~1u) + 2 * c->vhomes;
    frame(c, 0);
    for (U i = 0; i < c->nlocal; i++) {
        Local *l = &c->local[i];
        if (!l->heat) continue;
        if (l->type == V128) {
            c->vectors = 1;
            if (!l->reg) {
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
        if ((c->stack[p].kind == VK_REG || c->stack[p].kind == VK_SHIFT_REG) && scratch(p) < i) spill(c, p);
    }
    for (U i = 0; i < 4; i++)
        materialize(c, base + i, i);
    cmpimm(c, 16, c->kw->limit, 0);
    guard(c, 3, 8);
    emit(c, rr(0x8b204c00, 16, 28, 16));
    emit(c, 0xf9400000 | ((CW_JIT_CTX_WORDS + TABLE) << 10) | (16 << 5) | 16);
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
    literal(c, 17, (CW_JIT_CTX_WORDS + FUNCS + 1) * 8);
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
    /* The homes that a call destroys are saved and restored by a subroutine behind the code:
     * calls are many and rarely run. */
    U homes = c->temps || c->vhomes;
    CHECK(c->ncalls < MAX_CALLS);
    if (homes) c->calls_at[c->ncalls++] = c->n;
    else emit(c, 0xf94003fd); /* ldr x29, [sp]: the caller's depth word, saved by the frame */
    emit(c, homes ? 0x94000000 : 0xd63f0200); /* bl, or blr x16 */
    mov(c, scratch(base), 0);
    push(c, I64, VK_REG, 0);
}

/* The subroutine of indirect(): save the homes, call x16, load them again, return. x0..x3 are
 * the arguments. Its return address waits below the frame while x29 carries the caller's depth
 * word (frame slot 0) into the callee, which gives it back unchanged. */
static void call_stub(Compiler *c) {
    if (!c->ncalls) return;
    for (U i = 0; i < c->ncalls; i++)
        c->words[c->calls_at[i]] |= disp(c, c->calls_at[i], c->n, 26);
    U at = 2 + c->saved + c->vsaved, v = (at + c->temps + 1) & ~1u;
    for (int load = 0; load < 2; load++) {
        if (load) emit(c, 0xf84107fe); /* ldr x30, [sp], #16 */
        for (U i = 0; i < c->temps; i++) slot_io(c, 9 + i, at + i, load);
        for (U i = 0; i < c->vhomes; i++) vector_io(c, i < 7 ? 23 + i : i + 1, v + 2 * i, load);
        if (!load) {
            emit(c, 0xf81f0ffe); /* str x30, [sp, #-16]! */
            emit(c, 0xf9400bfd); /* ldr x29, [sp, #16] */
            emit(c, 0xd63f0200); /* blr x16 */
        }
    }
    emit(c, 0xd65f03c0); /* ret */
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

static U new_label(Compiler *c, U at, U height, U type, U parent) {
    CHECK(c->nblocks < MAX_BLOCKS);
    U id = c->nblocks++;
    c->label[id].label = at;
    c->label[id].height = height;
    c->label[id].type = type;
    c->label[id].parent = parent;
    return id;
}

static void control(Compiler *c, U n) {
    const Ins in = c->ins[n];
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
                        .entry_dead = b->dead,
                        .id = new_label(c, c->n, c->sp, op == 3 ? VOID : in.a, b->id)};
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
        int reaches = !b->dead || b->links || b->otherwise || b->reached;
        resolve(c, b->links);
        if (b->op != 3) c->label[b->id].label = c->n;
        U nest = c->depth - 1 - c->switch_depth; /* the cases are the labels of the table's blocks */
        if (c->switch_loop && nest < c->switch_cases && !c->switch_at[nest]) c->switch_at[nest] = c->n;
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
        /* loop, blocks, local.get, i32.wrap_i64, br_table */
        U i = n - 2, blocks = 0;
        if (n > 2 && !c->switch_loop && c->ins[i].op == 32 && c->ins[n - 1].op == 167) {
            while (i && c->ins[i - 1].op == 2) i--, blocks++;
            if (i && c->ins[i - 1].op == 3 && blocks < c->depth && blocks <= MAX_CASES) {
                c->switch_depth = c->depth - blocks;
                c->switch_loop = c->blocks[c->switch_depth - 1].id;
                c->switch_local = c->ins[n - 2].a;
                c->switch_cases = blocks;
                c->switch_table = n;
                memset(c->switch_at, 0, sizeof c->switch_at);
            }
        }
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
    if (op == 12 && c->switch_loop && target->id == c->switch_loop && n > 1 && c->ins[n - 1].op == 33 &&
        c->ins[n - 1].a == c->switch_local && c->ins[n - 2].op == 66) {
        const Ins *table = &c->ins[c->switch_table];
        U k = (U)c->ins[n - 2].imm, label = c->labels[table->imm + (k < table->a ? k : table->a)];
        U to = label < c->switch_cases ? c->switch_at[c->switch_cases - 1 - label] : 0;
        if (to) {
            emit(c, 0x14000000 | disp(c, c->n, to, 26));
            dead(c);
            return;
        }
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

static int shifted_value(Value v) {
    return v.kind == VK_SHIFT || v.kind == VK_SHIFT_REG;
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
        if (t != V128) invalidate(c, next.a);
        if (next.op == 34) push(c, t, t == V128 ? VK_VLOCAL : VK_LOCAL, next.a);
    } else
        push(c, t, t == V128 ? VK_VECTOR : VK_REG, 0);
    return direct != 0;
}

/* The register that holds a memory32 index, for a UXTW operand: the upper half may be anything. */
static U index_reg(Compiler *c, U i) {
    Value v = c->stack[i];
    return v.kind == VK_WRAP_REG ? scratch(i)
           : v.kind == VK_LOCAL_W32 && c->local[v.val].reg ? c->local[v.val].reg
           : gp(c, i);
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
        U a = index_reg(c, idx);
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
        if (k && shifted_value(c->stack[i]) && !shifted_value(c->stack[j]) && !constant(c->stack[j])) {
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
        else if (shifted_value(c->stack[j]))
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
        if ((constant(lhs) && !constant(rhs)) ||
            (shifted && shifted_value(lhs) && !shifted_value(rhs) && !constant(rhs))) {
            U tmp = i;
            i = j;
            j = tmp;
        }
    }
    if (!direct && k >= 13 && k <= 15 && constant(c->stack[j])) {
        Value v = c->stack[i];
        U own = v.kind == VK_REG || (v.kind == VK_WRAP_REG && !wide);
        U reg = own ? scratch(i) : v.kind == VK_LOCAL ? c->local[v.val].reg : 0;
        U amt = c->stack[j].val & (wide ? 63 : 31);
        if ((reg || own) && amt) {
            U kind = k == 13 ? 0 : k == 14 ? 2 : 1;
            push(c, t, own ? VK_SHIFT_REG : VK_SHIFT, v.val);
            c->stack[i].shift = (reg << 16) | (kind << 22) | (amt << 10);
            return 0;
        }
    }
    if (k == 10 && constant(c->stack[j]) && shifted_value(c->stack[i]) && (c->stack[i].shift >> 22 & 3) == 1) {
        /* (x >> by) & (a run of ones): a bit-field extract, with the field's place in the result
         * left as a pending shift. The TLB index of every guest access is one. */
        U bits = wide ? 64 : 32, by = c->stack[i].shift >> 10 & 63, src = c->stack[i].shift >> 16 & 31;
        W v = wide ? c->stack[j].val : (U)c->stack[j].val;
        U low = v ? __builtin_ctzll(v) : 0, len = v ? 64 - __builtin_clzll(v) - low : 0;
        if (v && !(v >> low & (v >> low) + 1) && by + low < bits) {
            U first = by + low, last = first + len > bits ? bits - 1 : first + len - 1;
            emit(c, (wide ? 0xd3400000 : 0x53000000) | first << 16 | last << 10 | src << 5 | d);
            if (low && direct)
                folded(c, 13, sf, d, d, low);
            else if (low) {
                push(c, t, VK_SHIFT_REG, 0);
                c->stack[c->sp - 1].shift = d << 16 | low << 10;
                return 0;
            }
            return finish(c, next, t, direct);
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
        if (shifted && shifted_value(c->stack[j])) {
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
        if (c->stack[i].kind != VK_FREG) gp(c, i); /* a value in an FP register stays there */
        c->stack[i].type = to[op - 188];
        c->sp++;
    } else {
        U t = op >= 194 ? I64 : I32, i = pop(c, t);
        if (op == 173) {
            /* Every i32 in a register or slot has a zero upper half, but for a pending wrap. */
            Value *v = &c->stack[i];
            if (v->kind == VK_CONST_I32)
                *v = (Value){I64, VK_CONST_I64, (U)v->val, 0};
            else if (v->kind != VK_REG && v->kind != VK_LOCAL && v->kind != VK_SPILL) {
                gp(c, i);
            }
            v->type = I64;
            c->sp++;
            return;
        }
        U a = gp(c, i), d = scratch(i), out = op == 192 || op == 193 ? I32 : I64;
        U n = op == 172 || op == 196 ? 31 : op == 192 || op == 194 ? 7 : 15;
        emit(c, (out == I64 ? 0x93400000 : 0x13000000) | (n << 10) | (a << 5) | d);
        push(c, out, VK_REG, 0);
    }
}

/* x17 = the address of operand i plus `off`. Returns what is left of the offset for the
 * instruction's scaled immediate (none with `exact`). x7 is scratch. */
static U address(Compiler *c, U i, U off, U shift, int exact) {
    emit(c, rr(0x8b204000, 17, 27, index_reg(c, i)));
    if (!off || (!exact && !(off & ((1u << shift) - 1)) && (off >> shift) < 4096)) return off;
    if (immediate(off) >= 0)
        emit(c, 0x91000231 | immediate(off));
    else {
        literal(c, 7, off);
        emit(c, rr(0x8b000000, 17, 17, 7));
    }
    return 0;
}

/* One load or store of a vector register; `op` is the unsigned-immediate form. */
static void vector_access(Compiler *c, U op, U shift, U i, U off, U data) {
    if (!off) {
        emit(c, rr((op - 0x1000000) | 0x204800, data, 27, index_reg(c, i)));
        return;
    }
    off = address(c, i, off, shift, 0);
    emit(c, op | ((off >> shift) << 10) | (17 << 5) | data);
}

static void vector_constant(Compiler *c, U d, const uint8_t *p) {
    W v[2];
    memcpy(v, p, sizeof v);
    if (!(v[0] | v[1]))
        emit(c, 0x4f000400 | d); /* movi #0 */
    else if ((v[0] & v[1]) == UINT64_MAX)
        emit(c, 0x6f07e7e0 | d); /* movi #-1 */
    else {
        CHECK(c->npool < MAX_POOL);
        c->pool[c->npool++] = (Constant){c->n, v[0], v[1]};
        emit(c, 0x9c000000 | d);
    }
}

static U element(U lane, U size) {
    return (2 * lane + 1) << (16 + size);
}

/* A shuffle that one instruction does. With a == b only the low 4 bits of an index count. */
static int permute(Compiler *c, U d, U a, U b, const uint8_t *p) {
    static const U ops[] = {0x4e003800, 0x4e007800, 0x4e001800, 0x4e005800, 0x4e002800, 0x4e006800};
    U mask = a == b ? 15 : 31, run = 1, one = 1, two = 1;
    for (U i = 0; i < 16; i++) {
        run &= (p[i] & mask) == ((p[0] + i) & mask);
        one &= p[i] < 16;
        two &= p[i] >= 16;
    }
    if (run) {
        U s = p[0] & mask;
        if (!(s & 15))
            vector_move(c, d, s ? b : a);
        else
            emit(c, rr(0x6e000000, d, s < 16 ? a : b, s < 16 ? b : a) | (s & 15) << 11); /* ext */
        return 1;
    }
    for (U size = 4; size--;) {
        U n = 16u >> size, lane[16], whole = 1;
        for (U i = 0; i < n; i++) {
            lane[i] = (p[i << size] & mask) >> size;
            for (U j = 0; j < 1u << size; j++) whole &= (p[(i << size) + j] & mask) == (lane[i] << size) + j;
        }
        if (!whole) continue;
        U m = mask >> size;
        for (U k = 0; k < 6; k++) { /* zip1, zip2, uzp1, uzp2, trn1, trn2 */
            U ok = 1, odd = k & 1;
            for (U i = 0; i < n; i++) {
                U want = k < 2   ? (i >> 1) + (odd ? n / 2 : 0) + (i & 1 ? n : 0)
                         : k < 4 ? 2 * i + odd
                                 : (i & ~1u) + odd + (i & 1 ? n : 0);
                ok &= lane[i] == (want & m);
            }
            if (ok) {
                emit(c, rr(ops[k] | size << 22, d, a, b));
                return 1;
            }
        }
        U same = 1, differ = 0, at = 0;
        for (U i = 0; i < n; i++) {
            same &= lane[i] == lane[0];
            if (lane[i] != i) differ++, at = i;
        }
        if (same) { /* dup */
            U src = lane[0] < n ? a : b;
            emit(c, 0x4e000400 | element(lane[0] & (n - 1), size) | src << 5 | d);
            return 1;
        }
        if (differ == 1) { /* ins */
            U src = lane[at] < n ? a : b;
            if (src == d && d != a) {
                vector_move(c, 7, src);
                src = 7;
            } /* with d == a an element of a is read before it is written */
            vector_move(c, d, a);
            emit(c, 0x6e000400 | element(at, size) | (lane[at] & (n - 1)) << (11 + size) | src << 5 | d);
            return 1;
        }
        if (size < 3 && (one || two || a == b))
            for (U r = 8u >> size; r > 1; r >>= 1) { /* rev64, rev32, rev16 */
                U ok = 1;
                for (U i = 0; i < n; i++) ok &= (lane[i] & (n - 1)) == (i ^ (r - 1));
                if (!ok) continue;
                U bytes = r << size;
                emit(c, (bytes == 8 ? 0x4e200800 : bytes == 4 ? 0x6e200800 : 0x4e201800) | size << 22 |
                            (one || a == b ? a : b) << 5 | d);
                return 1;
            }
    }
    return 0;
}

static void shuffle(Compiler *c, U d, U a, U b, const uint8_t *p) {
    U one = 1, two = 1;
    if (permute(c, d, a, b, p)) return;
    for (U i = 0; i < 16; i++) {
        one &= p[i] < 16;
        two &= p[i] >= 16;
    }
    if (one || two || a == b) {
        uint8_t q[16];
        for (U i = 0; i < 16; i++) q[i] = p[i] & 15;
        vector_constant(c, 7, q);
        emit(c, rr(0x4e000000, d, two ? b : a, 7));
        return;
    }
    U first = a;
    if (b != a + 1) {
        first = 30;
        vector_move(c, 30, a);
        vector_move(c, 31, b);
    }
    vector_constant(c, 7, p);
    emit(c, rr(0x4e002000, d, first, 7));
}

/* Where a vector result goes: straight into the local of a following set or tee, else into the
 * operand window. An operand may live in the same register. */
static U vector_target(Compiler *c, Ins next, U *direct) {
    *direct = destination(c, next, V128);
    return *direct ? *direct : 16 + scratch(c->sp);
}

/* SIMD instruction n. q16..q22 mirror the operand window, q0..q6 are the scalar FP window, q7,
 * q30 and q31 scratch; locals have the others. Returns how many of the following instructions
 * it did as well. */
static U vector_op(Compiler *c, U n) {
    const Ins in = c->ins[n];
    Ins next = c->ins[n + 1];
    U k = in.a, off = (U)in.imm, d, direct, used = 0;
    VecOp op = k < 256 ? vec_ops[k] : (VecOp)OTHER;
    if (k == 0x13 || k == 0x14) op.form = VF_OTHER; /* their operand is a scalar */

    if (op.form == VF_UNARY) {
        U a = vector_reg(c, pop(c, V128));
        d = vector_target(c, next, &direct);
        emit(c, op.word | a << 5 | d);
        return finish(c, next, V128, direct);
    }
    if (op.form >= VF_BINARY) {
        U b = vector_reg(c, pop(c, V128)), a = vector_reg(c, pop(c, V128));
        d = vector_target(c, next, &direct);
        emit(c, op.form == VF_SWAPPED ? rr(op.word, d, b, a) : rr(op.word, d, a, b));
        if (op.form == VF_INVERTED) emit(c, 0x6e205800 | d << 5 | d);
        return finish(c, next, V128, direct);
    }

    if (k <= 10 || k == 0x5c || k == 0x5d) { /* loads */
        U i = pop(c, I32);
        d = vector_target(c, next, &direct);
        if (k >= 7 && k <= 10) { /* ld1r */
            address(c, i, off, 0, 1);
            emit(c, 0x4d40c220 | (k - 7) << 10 | d);
        } else {
            U shift = !k ? 4 : k == 0x5c ? 2 : 3;
            vector_access(c, !k ? 0x3dc00000 : k == 0x5c ? 0xbd400000 : 0xfd400000, shift, i, off, d);
            if (k && k < 7) /* sshll, ushll #0 */
                emit(c, 0x0f00a400 | (k & 1 ? 0 : 1u << 29) | 8u << (16 + (k - 1) / 2) | d << 5 | d);
        }
        return finish(c, next, V128, direct);
    }
    if (k == 11) {
        U data = vector_reg(c, pop(c, V128));
        vector_access(c, 0x3d800000, 4, pop(c, I32), off, data);
        return 0;
    }
    if (k >= 0x54 && k <= 0x5b) { /* one lane from or to memory */
        static const U forms[] = {0x0d000220, 0x0d004220, 0x0d008220, 0x0d008620};
        U size = (k - 0x54) & 3, at = (U)(in.imm >> 32) << size;
        U form = forms[size] | (at >> 3) << 30 | (at & 7) << 10;
        U a = vector_reg(c, pop(c, V128)), i = pop(c, I32);
        address(c, i, off, 0, 1);
        if (k >= 0x58) {
            emit(c, form | a);
            return 0;
        }
        d = vector_target(c, next, &direct);
        vector_move(c, d, a);
        emit(c, form | 1u << 22 | d);
        return finish(c, next, V128, direct);
    }
    if (k == 12) {
        d = vector_target(c, next, &direct);
        vector_constant(c, d, (const uint8_t *)(uintptr_t)in.imm);
        return finish(c, next, V128, direct);
    }
    if (k == 13) {
        U b = vector_reg(c, pop(c, V128)), a = vector_reg(c, pop(c, V128));
        d = vector_target(c, next, &direct);
        shuffle(c, d, a, b, (const uint8_t *)(uintptr_t)in.imm);
        return finish(c, next, V128, direct);
    }
    if (k >= 15 && k <= 20) { /* splats */
        static const uint8_t types[] = {I32, I32, I32, I64, F32, F64}, sizes[] = {0, 1, 2, 3, 2, 3};
        U size = sizes[k - 15], i = pop(c, types[k - 15]);
        int float_reg = k >= 19 || (size >= 2 && c->stack[i].kind == VK_FREG);
        U a = float_reg ? fp(c, i) : gp(c, i);
        /* splat and a zero into lane 1: how the guest writes a D register */
        if (size == 3 && next.op == 66 && !next.imm && c->ins[n + 2].op == 253 && c->ins[n + 2].a == 0x1e &&
            c->ins[n + 2].imm == 1) {
            next = c->ins[n + 3];
            d = vector_target(c, next, &direct);
            emit(c, (float_reg ? 0x1e604000 : 0x9e670000) | a << 5 | d); /* fmov */
            return 2 + finish(c, next, V128, direct);
        }
        d = vector_target(c, next, &direct);
        emit(c, (float_reg ? 0x4e000400 : 0x4e000c00) | element(0, size) | a << 5 | d);
        return finish(c, next, V128, direct);
    }
    if (k >= 21 && k <= 34) { /* extract_lane, replace_lane */
        static const uint8_t sizes[] = {0, 0, 0, 1, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3};
        U size = sizes[k - 21], lane = element((U)in.imm, size), real = k >= 31;
        U t = real ? (size == 3 ? F64 : F32) : size == 3 ? I64 : I32;
        if (k == 23 || k == 26 || k == 28 || k == 30 || k == 32 || k == 34) {
            U i = pop(c, t);
            if (k == 30 && in.imm && constant(c->stack[i]) && !c->stack[i].val) {
                U a = vector_reg(c, pop(c, V128)); /* zero the upper half: fmov d, d */
                d = vector_target(c, next, &direct);
                emit(c, 0x1e604000 | a << 5 | d);
                return finish(c, next, V128, direct);
            }
            real |= size >= 2 && c->stack[i].kind == VK_FREG;
            U from = real ? fp(c, i) : gp(c, i), a = vector_reg(c, pop(c, V128));
            d = vector_target(c, next, &direct);
            vector_move(c, d, a);
            emit(c, (real ? 0x6e000400 : 0x4e001c00) | lane | from << 5 | d);
            return finish(c, next, V128, direct);
        }
        U a = vector_reg(c, pop(c, V128));
        if (size == 3 && next.op == 167 && c->ins[n + 2].op == 190) { /* the low word, as a float */
            size = 2;
            lane = element(2 * (U)in.imm, 2);
            t = I32;
            real = used = 1;
        } else if (size >= 2 && (next.op == 190 || next.op == 191))
            real = 1;
        if (real) {
            emit(c, 0x5e000400 | lane | a << 5 | scratch(c->sp)); /* dup (scalar) */
            push(c, t, VK_FREG, 0);
            return used;
        }
        direct = destination(c, next, t);
        d = direct ? direct : scratch(c->sp);
        U form = k == 21 || k == 24 ? 0x0e002c00 : size == 3 ? 0x4e003c00 : 0x0e003c00;
        emit(c, form | lane | a << 5 | d);
        return finish(c, next, t, direct);
    }
    if (k == 0x53 || k == 0x63 || k == 0x83 || k == 0xa3 || k == 0xc3) { /* any_true, all_true */
        U a = vector_reg(c, pop(c, V128)), all = k != 0x53;
        if (all) {
            emit(c, 0x4e209800 | ((k - 0x63) >> 5) << 22 | a << 5 | 7); /* cmeq #0 */
            a = 7;
        }
        emit(c, rr(0x6ea0a400, 7, a, a)); /* umaxp */
        emit(c, 0x9e6600f1);              /* fmov x17, d7 */
        cmpimm(c, 17, 0, 0x80000000);
        push(c, I32, VK_FLAGS, !all);
        return 0;
    }
    if (k == 0x6b || k == 0x6c || k == 0x6d || k == 0x8b || k == 0x8c || k == 0x8d || k == 0xab ||
        k == 0xac || k == 0xad || k == 0xcb || k == 0xcc || k == 0xcd) {
        U size = (k - 0x6b) >> 5, kind = (k - 0x6b) & 31, bits = 8u << size, i = pop(c, I32);
        U by = constant(c->stack[i]) ? (U)c->stack[i].val & (bits - 1) : bits;
        if (by == bits) {
            emit(c, 0x12000011 | (2 + size) << 10 | gp(c, i) << 5); /* and w17, w, #bits-1 */
            if (kind) emit(c, 0x4b1103f1);                          /* neg */
            emit(c, 0x4e000c00 | element(0, size) | 17 << 5 | 7);
        }
        U a = vector_reg(c, pop(c, V128));
        d = vector_target(c, next, &direct);
        if (by == bits)
            emit(c, rr((kind == 2 ? 0x6e204400 : 0x4e204400) | size << 22, d, a, 7)); /* sshl, ushl */
        else if (!by)
            vector_move(c, d, a);
        else if (!kind)
            emit(c, 0x4f005400 | (bits + by) << 16 | a << 5 | d); /* shl */
        else
            emit(c, (kind == 1 ? 0x4f000400 : 0x6f000400) | (2 * bits - by) << 16 | a << 5 | d);
        return finish(c, next, V128, direct);
    }
    if (k >= 0xfc && k < 256) { /* between two doubles and two words */
        U a = vector_reg(c, pop(c, V128)), uns = (k & 1) << 29;
        d = vector_target(c, next, &direct);
        if (k < 0xfe) {
            emit(c, 0x4ee1b800 | uns | a << 5 | d);          /* fcvtzs, fcvtzu */
            emit(c, (uns ? 0x2ea14800 : 0x0ea14800) | d << 5 | d); /* sqxtn, uqxtn */
        } else {
            emit(c, 0x0f20a400 | uns | a << 5 | d);
            emit(c, 0x4e61d800 | uns | d << 5 | d);
        }
        return finish(c, next, V128, direct);
    }

    if (k == 0x52 || k > 255) { /* three operands */
        U z = vector_reg(c, pop(c, V128)), b = vector_reg(c, pop(c, V128)), a = vector_reg(c, pop(c, V128));
        d = vector_target(c, next, &direct);
        if (k > 255) { /* fmla, fmls: z + a * b, z - a * b */
            U to = z != d && (a == d || b == d) ? 7 : d, word = k & 1 ? 0x4e20cc00 : 0x4ea0cc00;
            vector_move(c, to, z);
            emit(c, rr(word | (k >= 0x107) << 22, to, a, b));
            vector_move(c, d, to);
        } else if (d == z)
            emit(c, rr(0x6e601c00, d, a, b)); /* bsl */
        else if (d == b)
            emit(c, rr(0x6ea01c00, d, a, z)); /* bit */
        else {
            vector_move(c, d, a);
            emit(c, rr(0x6ee01c00, d, b, z)); /* bif */
        }
        return finish(c, next, V128, direct);
    }
    U b = vector_reg(c, pop(c, V128)), a = vector_reg(c, pop(c, V128));
    d = vector_target(c, next, &direct);
    if (k == 0x65 || k == 0x66 || k == 0x85 || k == 0x86) { /* sqxtn, sqxtun and their upper halves */
        U word = (k & 1 ? 0x0e214800 : 0x2e212800) | (k >> 7) << 22, to = d == b ? 7 : d;
        emit(c, word | a << 5 | to);
        emit(c, word | 1u << 30 | b << 5 | to);
        vector_move(c, d, to);
    } else if (k == 0xba) { /* dot_i16x8_s */
        emit(c, rr(0x0e60c000, 30, a, b));
        emit(c, rr(0x4e60c000, 31, a, b));
        emit(c, rr(0x4ea0bc00, d, 30, 31));
    } else if (k == 0xd5) { /* i64x2.mul: the cross products, then the low one */
        emit(c, 0x4ea00800 | b << 5 | 7);  /* rev64 */
        emit(c, rr(0x4ea09c00, 7, 7, a));  /* mul */
        emit(c, 0x6ea02800 | 7 << 5 | 7);  /* uaddlp */
        emit(c, 0x4f605400 | 7 << 5 | 7);  /* shl #32 */
        emit(c, 0x0ea12800 | a << 5 | 30); /* xtn */
        emit(c, 0x0ea12800 | b << 5 | 31);
        emit(c, rr(0x2ea08000, 7, 30, 31)); /* umlal */
        vector_move(c, d, 7);
    } else {
        CHECK(k == 0xea || k == 0xeb || k == 0xf6 || k == 0xf7); /* pmin: b < a ? b : a, pmax: a < b ? b : a */
        U word = 0x6ea0e400 | (k >= 0xf6) << 22;
        emit(c, k & 1 ? rr(word, 7, b, a) : rr(word, 7, a, b));
        emit(c, rr(0x6e601c00, 7, b, a));
        vector_move(c, d, 7);
    }
    return finish(c, next, V128, direct);
}

/* The atomics of the threads proposal that kwemu emits, for a guest with more than one CPU. */
static int atomic_op(Compiler *c, Ins in, Ins next) {
    if (in.a == 3) {
        emit(c, 0xd5033bbf); /* dmb ish */
        return 0;
    }
    U form = (in.a - 0x10) % 7, kind = (in.a - 0x10) / 7, size = atomic_size(in.a);
    U t = form == 0 || form == 2 || form == 3 ? I32 : I64, word = size << 30 | 17 << 5;
    U v = 31, old = 31;
    if (kind) {
        U i = pop(c, t);
        if (!constant(c->stack[i]) || c->stack[i].val) v = gp(c, i);
    }
    if (kind == 8) old = gp(c, pop(c, t));
    U i = pop(c, I32);
    address(c, i, (U)in.imm, 0, 1);
    if (size) {
        emit(c, 0xf240023f | (size - 1) << 10); /* tst x17, #size-1 */
        guard(c, 0, 4);
    }
    if (kind == 1) {
        emit(c, 0x089ffc00 | word | v); /* stlr */
        return 0;
    }
    U direct = destination(c, next, t), d = direct ? direct : scratch(i);
    if (!kind)
        emit(c, 0x08dffc00 | word | d); /* ldar */
    else if (kind == 8) {
        U skip = 0;
        if (form > 1) { /* an expected value wider than the cell never matches */
            c->cache_valid = 0;
            emit(c, 0xd3400010 | ((8u << size) - 1) << 10 | old << 5); /* ubfx x16 */
            emit(c, rr((U)(t == I64) << 31 | 0x6b00001f, 31, 16, old));
            emit(c, 0x54000060); /* b.eq */
            emit(c, 0x08dffc00 | word | 7);
            skip = c->n;
            emit(c, 0x14000000);
        }
        mov(c, 7, old);
        emit(c, 0x08e0fc00 | word | 7 << 16 | v); /* casal */
        if (skip) patch(c, skip, c->n);
        mov(c, d, 7);
    } else {
        static const U ops[] = {0x38e00000, 0x38e00000, 0x38e01000, 0x38e03000, 0x38e02000, 0x38e08000};
        if (kind == 3) emit(c, rr(0xcb000000, 7, 31, v)), v = 7; /* sub: add the negated value */
        if (kind == 4) emit(c, rr(0xaa200000, 7, 31, v)), v = 7; /* and: clear the inverted one */
        emit(c, ops[kind - 2] | word | v << 16 | d);
    }
    return finish(c, next, t, direct);
}

/* Whether ins[from..to) is plain code; `far` says if it may have branches, and to where: labels of
 * void blocks with no operands below them. Reports a call, and an end that is not reached. */
static int plain(const Compiler *c, U from, U to, int far, U *call, U *leaves) {
    U depth = 0;
    *call = *leaves = 0;
    for (U n = from; n < to; n++) {
        const Ins *in = &c->ins[n];
        U op = in->op;
        if (op == 17) *call = 1;
        if (op == 3 || op == 14 || op == 15 || op == 19) return 0;
        if (op == 2 || op == 4) depth++;
        if (op == 11) depth--;
        if ((op <= 13 && op != 1) && !far) return 0;
        if ((op == 12 || op == 13) && in->a > depth) {
            U up = in->a - depth - 1; /* 0: the block around the if */
            if (up >= c->depth) return 0;
            const Block *b = &c->blocks[c->depth - 1 - up];
            if (c->label[b->id].type != VOID || b->height || !(c->depth - 1 - up)) return 0;
            if (n + 1 == to && op == 12) *leaves = c->depth - 1 - up; /* the block's depth */
        }
    }
    return 1;
}

static void code(Compiler *c, U from, U to);

/* An `if` with an arm that rarely runs: one that leaves through the exit block (the outermost: a
 * TLB miss, an event) or that calls the kernel. The other arm, if any, must be straight. The
 * operands under an arm that comes back must be gone, since it uses their registers. Returns
 * the instruction to go on after, or 0. */
static U cold_if(Compiler *c, U n) {
    const Ins in = c->ins[n];
    U end = (U)in.imm, other = (U)(in.imm >> 32), call, leaves, call2 = 0, leaves2 = 0, invert = 0;
    U from = n + 1, to = other ? other : end, height = c->sp - 1;
    if (!other) {
        if (in.a != VOID || !plain(c, from, to, 1, &call, &leaves)) return 0;
        if (leaves != 1 && (!call || height)) return 0;
    } else {
        U a = plain(c, from, to, 1, &call, &leaves), b = plain(c, other + 1, end, 1, &call2, &leaves2);
        if (!a || !b || height || call == call2) return 0;
        invert = call2;
        if (invert) from = other + 1, to = end;
        U hot = invert ? n + 1 : other + 1, hot_end = invert ? other : end;
        if (!plain(c, hot, hot_end, 0, &call, &leaves2)) return 0;
    }
    U cond = condition(c, pop(c, I32), invert), at = c->n, k = c->ncold++;
    CHECK(k < MAX_BLOCKS);
    emit(c, cond);
    c->cold[k] = (Cold){at, from, to, in.a, c->blocks[c->depth - 1].id, 0};
    for (U i = from, depth = 0; i < to; i++) { /* the labels it jumps to have code behind them */
        U op = c->ins[i].op, l = c->ins[i].a;
        depth += (op == 2 || op == 4) - (U)(op == 11);
        if ((op == 12 || op == 13) && l > depth) c->blocks[c->depth - (l - depth)].reached = 1;
    }
    if (other) {
        code(c, invert ? n + 1 : other + 1, invert ? other : end);
        if (in.a != VOID) { /* the result meets the other arm's in x0 or d0 */
            U i = c->sp - 1;
            CHECK(c->sp == height + 1 && c->stack[i].type == in.a);
            if (in.a == F32 || in.a == F64)
                fp(c, i);
            else {
                U r = gp(c, i);
                mov(c, 0, r);
                c->stack[i].kind = VK_REG;
            }
        }
    }
    if (other || leaves != 1) c->cache_valid = 0;
    c->cold[k].back = c->n;
    return end;
}

/* The arms that cold_if() put off, each as a block of its own among labels that are all known. */
static void cold_arms(Compiler *c) {
    for (U k = 0; k < c->ncold; k++) { /* an arm may add more */
        Cold arm = c->cold[k];
        U depth = 1;
        for (U id = arm.parent; id; id = c->label[id].parent) depth++;
        CHECK(depth + 1 < MAX_STACK);
        c->depth = depth;
        for (U id = arm.parent;; id = c->label[id].parent) {
            c->blocks[--depth] = (Block){.op = 3, .start = c->label[id].label, .id = id,
                                         .height = c->label[id].height, .type = c->label[id].type};
            if (!depth) break;
        }
        c->sp = c->cache_valid = 0;
        U id = new_label(c, 0, 0, arm.type, arm.parent);
        c->blocks[c->depth++] = (Block){.op = 2, .type = arm.type, .id = id};
        patch(c, arm.at, c->n);
        code(c, arm.from, arm.to);
        Block *b = &c->blocks[c->depth - 1];
        CHECK(b->id == id);
        if (!b->dead) result(c, b->type);
        resolve(c, b->links);
        c->label[id].label = c->n;
        if (!b->dead || b->links) emit(c, 0x14000000 | disp(c, c->n, arm.back, 26));
    }
}

static int same_swap(const Compiler *c, U n, U local, U by, W mask) {
    const Ins *in = &c->ins[n];
    return n + 11 < c->ni && in[0].op == 32 && in[0].a == local && in[1].op == 66 && in[1].imm == by &&
           in[2].op == 136 && in[3].op == 66 && in[3].imm == mask && in[4].op == 131 && in[5].op == 32 &&
           in[5].a == local && in[6].op == 66 && in[6].imm == mask && in[7].op == 131 && in[8].op == 66 &&
           in[8].imm == by && in[9].op == 134 && in[10].op == 132 && in[11].op == 33 && in[11].a == local;
}

/* kwemu spells out RBIT, REV and REV16 as swaps of neighbouring fields of a local. Returns how
 * many instructions it did, or 0. */
static U bit_reverse(Compiler *c, U n) {
    static const W masks[] = {0x5555555555555555, 0x3333333333333333, 0x0f0f0f0f0f0f0f0f,
                              0x00ff00ff00ff00ff, 0x0000ffff0000ffff};
    U l = c->ins[n].a, first = 0, k;
    while (first < 4 && !same_swap(c, n, l, 1u << first, masks[first])) first += 3;
    if (first > 3) return 0;
    for (k = first; k < 5 && same_swap(c, n + 12 * (k - first), l, 1u << k, masks[k]);) k++;
    if (k < 4 || (!first && k < 5)) return 0;
    U used = 12 * (k - first), i = c->sp;
    snapshot(c, l);
    push(c, I64, VK_LOCAL, l);
    U a = gp(c, i), home = c->local[l].reg, d = home ? home : scratch(i);
    emit(c, (first ? k == 4 ? 0xdac00400 : 0xdac00800 : 0xdac00000) | a << 5 | d); /* rev16, rev32, rbit */
    if (!first) emit(c, 0x93c00000 | d << 16 | 32 << 10 | d << 5 | d); /* the words stay in place */
    if (!home) slot_io(c, d, c->local[l].slot, 0);
    c->sp--;
    return used;
}

/* Pass two handles unreachable arms structurally, without reading
 * operands from the polymorphic part of the Wasm value stack. */
static void code(Compiler *c, U from, U to) {
    for (U n = from; n < to; n++) {
        Ins in = c->ins[n], next = c->ins[n + 1];
        U op = in.op;
        if (c->blocks[c->depth - 1].dead && op != 2 && op != 3 && op != 4 && op != 5 && op != 11)
            continue;
        reserve(c, c->sp);
        /* NZCV can only be pending at the top, for one of these consumers. */
        if (c->sp && c->stack[c->sp - 1].kind == VK_FLAGS && op != 4 && op != 13 && op != 27 &&
            op != 28 && op != 69)
            gp(c, c->sp - 1);
        if (op == 4 && !c->blocks[c->depth - 1].dead) {
            U end = cold_if(c, n);
            if (end) {
                n = end;
                continue;
            }
        }
        if (op == 32 && next.op == 66) {
            U used = bit_reverse(c, n);
            if (used) {
                n += used - 1;
                continue;
            }
        }
        if (op <= 19)
            control(c, n);
        else if (op == 26)
            pop(c, 0);
        else if (op == 27 || op == 28)
            select_value(c, in.a);
        else if (op >= 32 && op <= 34) {
            U t = c->local[in.a].type;
            if (t == V128) {
                Local *l = &c->local[in.a];
                if (op == 32) {
                    if (!l->reg) vector_io(c, 16 + scratch(c->sp), l->slot, 1);
                    push(c, t, l->reg ? VK_VLOCAL : VK_VECTOR, in.a);
                } else {
                    U i = pop(c, t);
                    if (l->reg) snapshot(c, in.a);
                    U a = vector_reg(c, i);
                    if (l->reg) vector_move(c, l->reg, a);
                    else vector_io(c, a, l->slot, 0);
                    if (op == 34) {
                        c->sp++;
                        if (l->reg) c->stack[i] = (Value){V128, VK_VLOCAL, in.a, 0};
                    }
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
                else {
                    U r = constant(v) && !v.val ? 31 : gp(c, i);
                    assign(c, in.a, r);
                    if (op == 34 && r == scratch(i)) { /* still in its register: no reload */
                        c->sp++;
                        continue;
                    }
                }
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
            n += vector_op(c, n);
        else if (op == 254)
            n += atomic_op(c, in, next);
        else if (op == 252 && in.a >= 21)
            wide_mul(c, in.a);
        else
            convert(c, in);
    }
}

static void place_pool(Compiler *c) {
    if (!c->npool) return;
    /* The code starts on a 64-byte boundary. */
    while (c->n & 3) emit(c, 0);
    for (U i = 0; i < c->npool; i++) {
        Constant *k = &c->pool[i];
        U same = 0;
        while (same < i && (c->pool[same].lo != k->lo || c->pool[same].hi != k->hi)) same++;
        U to = same < i ? c->pool[same].at : c->n; /* `at` of a placed constant is its place */
        c->words[k->at] |= disp(c, k->at, to, 19) << 5;
        k->at = to;
        if (same < i) continue;
        for (U j = 0; j < 4; j++) emit(c, (U)((j < 2 ? k->lo : k->hi) >> (j % 2 * 32)));
    }
}

static void generate(Compiler *c) {
    c->nblocks = c->ncold = c->switch_loop = 0;
    prologue(c);
    c->blocks[0] = (Block){.type = I64, .id = new_label(c, 0, 0, I64, 0)};
    c->depth = 1;
    code(c, 0, c->ni);
    CHECK(!c->depth);
    cold_arms(c);
    call_stub(c);
    place_pool(c);
    U bytes = ((spill_slot(c, c->spills) + 1) & ~1u) * 8;
    /* A function with no saved registers, slots or spills needs no
     * adjustments. Re-emit this rare case to keep branch offsets exact. */
    if (!bytes && !c->frameless) {
        c->frameless = 1;
        c->n = c->nr = c->frame_patch = c->cache_valid = c->npool = c->ncalls = 0;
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

/* ---- profiler, only in a build with -DCW_KWEMU_PROFILE ----
 * $CW_KWEMU_PROFILE names a folder. It receives every module with its code (cpuN.pack) and, once a
 * millisecond, where each vCPU was (samples.bin). tools/kwemu_profile.py reads them. */
#ifdef CW_KWEMU_PROFILE
#include <mach/mach.h>
#include <unistd.h>
static struct {
    pthread_mutex_t lock;
    pthread_t thread;
    KwJit *cpu[64];
    U n;
    const char *dir;
    FILE *samples;
} prof = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void *prof_thread(void *arg) {
    (void)arg;
    for (;;) {
        usleep(1000);
        pthread_mutex_lock(&prof.lock);
        U now = (U)(clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000);
        for (U i = 0; i < prof.n; i++) {
            KwJit *kw = prof.cpu[i];
            if (!kw || !kw->prof_port) continue;
            struct thread_basic_info info;
            mach_msg_type_number_t k = THREAD_BASIC_INFO_COUNT, m = ARM_THREAD_STATE64_COUNT;
            arm_thread_state64_t st;
            if (thread_info(kw->prof_port, THREAD_BASIC_INFO, (thread_info_t)&info, &k) ||
                info.run_state != TH_STATE_RUNNING || thread_suspend(kw->prof_port))
                continue;
            int bad = thread_get_state(kw->prof_port, ARM_THREAD_STATE64, (thread_state_t)&st, &m);
            W at = (arm_thread_state64_get_pc(st) - (W)(uintptr_t)kw->j->image->code) / 4;
            U rec[4] = {now, i, 0, (U)at}; /* seq 0: the kernel's own code; ~0: the host */
            if (at >= kw->prof_end) rec[2] = ~0u;
            else if (at >= kw->prof_start) {
                rec[2] = ~1u;
                for (U s = 0; s < kw->limit; s++) {
                    Range r = kw->slots[s].range, t = kw->slots[s].better;
                    if (r.size && at - r.start < r.size) rec[2] = kw->prof_seq[0][s], rec[3] = (U)at - r.start;
                    if (t.size && at - t.start < t.size) rec[2] = kw->prof_seq[1][s], rec[3] = (U)at - t.start;
                }
            }
            thread_resume(kw->prof_port);
            if (!bad) fwrite(rec, sizeof rec, 1, prof.samples);
        }
        pthread_mutex_unlock(&prof.lock);
    }
    return NULL;
}

static void prof_create(KwJit *kw, U start, U end) {
    pthread_mutex_lock(&prof.lock);
    if (!prof.dir && (prof.dir = getenv("CW_KWEMU_PROFILE"))) {
        char path[1024];
        snprintf(path, sizeof path, "%s/samples.bin", prof.dir);
        prof.samples = fopen(path, "wb");
        pthread_create(&prof.thread, NULL, prof_thread, NULL);
    }
    if (prof.dir && prof.n < 64) {
        char path[1024];
        snprintf(path, sizeof path, "%s/cpu%u.pack", prof.dir, prof.n);
        kw->prof_pack = fopen(path, "wb");
        kw->prof_start = start;
        kw->prof_end = end;
        prof.cpu[prof.n++] = kw;
    }
    pthread_mutex_unlock(&prof.lock);
}

static void prof_compiled(KwJit *kw, U slot, U tier, const uint8_t *wasm, U len, const U *words, U n) {
    if (!kw->prof_pack) return;
    if (!tier && !kw->prof_port) kw->prof_port = pthread_mach_thread_np(pthread_self());
    U head[4] = {++kw->prof_count, len, n, (U)(clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000)};
    kw->prof_seq[tier][slot] = head[0];
    fwrite(head, sizeof head, 1, kw->prof_pack);
    fwrite(wasm, 1, len, kw->prof_pack);
    fwrite(words, 4, n, kw->prof_pack);
}

static void prof_destroy(KwJit *kw) {
    pthread_mutex_lock(&prof.lock);
    for (U i = 0; i < prof.n; i++)
        if (prof.cpu[i] == kw) prof.cpu[i] = NULL;
    if (kw->prof_pack) fclose(kw->prof_pack);
    if (prof.samples) fflush(prof.samples);
    pthread_mutex_unlock(&prof.lock);
}
#endif

static int chains(const KwJit *kw, U canon) { /* a tail call to this type goes to kwemu's stubs, as a rule */
    return kw->chain_type == canon && kw->chain_count && kw->chain_count < 4096;
}

static void forget_fast(KwJit *kw, U func) {
    if (kw->leave && func - kw->chain_first < kw->chain_count && kw->chain_count < 4096)
        __atomic_store_n(&kw->fast[func - kw->chain_first], kw->leave, __ATOMIC_RELEASE);
}

#include "unkernel_kwemu_opt.c"

KwJit *kw_jit_create(CwJit *j, int disabled, KwSlots table, U arena_start, U arena_words) {
    KwJit *kw = calloc(1, sizeof(*kw));
    if (!kw) return NULL;
    kw->j = j;
    kw->table = table;
    pthread_mutex_init(&kw->lock, NULL);
    const U *meta = j->image->meta, base = (arena_start + 15) & ~15u, end = arena_start + arena_words;
    if (disabled || !table.count || base >= end || end > 1u << 25 || j->vm[TABLE_LEN] > MAX_TABLE ||
        meta[CW_META_FUNCTAB] + meta[CW_META_NFUNCS] > base)
        return kw;
    kw->limit = j->vm[TABLE_LEN];
    kw->ranges[0] = (Range){base, end - base};
    kw->nfree = 1;
    kw->compiler = malloc(sizeof(Compiler));
    if (!kw->compiler) return kw;
#ifdef CW_KWEMU_PROFILE
    prof_create(kw, base, end);
#endif
    const char *caps = getenv("CW_KWEMU_JIT_CAPS");
    kw->caps = caps ? (U)strtoul(caps, NULL, 0)
                    : KW_CAP_AVAILABLE | KW_CAP_MEM32 | KW_CAP_TABLE | KW_CAP_SIMD | KW_CAP_FMA | KW_CAP_TAIL | KW_CAP_CHAIN |
                          KW_CAP_WIDE_MUL;
    return kw;
}

U kw_host_jit_caps(const KwJit *kw) {
    return kw ? kw->caps : 0;
}

/* Publishing is one store to the
 * instance's slot table; only the instance's own thread calls through it. */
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
    U thunk = kw->table.index_of[func];
    Slot *s = &kw->slots[slot];
    CHECK(thunk && (!s->range.size || s->func == func));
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
    U size = (c->n + 15) & ~15u;
    pthread_mutex_lock(&kw->lock);
    if (setjmp(c->fail)) {
        pthread_mutex_unlock(&kw->lock);
        return -1;
    }
    U entry = allot(kw, size);
    CHECK(entry);
    settle(c, entry);
    s->func = func;
    s->id = ++kw->ids;
    kw->owner[func] = slot + 1;
    __atomic_store_n(&kw->table.slots[thunk - 1], (W)(uintptr_t)(code + entry), __ATOMIC_RELEASE);
    forget_fast(kw, func);
    if (s->range.size) release(kw, s->range);
    if (s->better.size) release(kw, s->better);
    s->range = (Range){entry, size};
    s->better = (Range){0, 0};
    kw->emitted += c->n;
#ifdef CW_KWEMU_PROFILE
    prof_compiled(kw, slot, 0, c->module, (U)(c->module_end - c->module), c->words, c->n);
#endif
    pthread_mutex_unlock(&kw->lock);
    enqueue(kw, slot, c->module, (U)(c->module_end - c->module), c->canon);
    return 0;
}

int kw_host_jit_compile(KwJit *kw, W ptr, W len, U slot, U flags) {
    (void)flags;
    if (!kw || !kw->caps) return -1;
    W start = clock_gettime_nsec_np(CLOCK_MONOTONIC), limit = kw->j->ctx->reserved[0];
    int rc = -1;
    if (ptr <= limit && len <= limit - ptr && len <= MAX_BODY) {
        Compiler *c = kw->compiler;
        parse(c, kw, kw->j->mem + ptr, (U)len);
        rc = install(c, slot);
    }
    kw->ns += clock_gettime_nsec_np(CLOCK_MONOTONIC) - start;
    if (rc) {
        Ins *in = kw->compiler->ni ? &kw->compiler->ins[kw->compiler->ni - 1] : NULL;
        U page = !in ? 0 : in->op == 252 ? 1 : in->op == 253 ? 2 + (in->a > 255) : in->op == 254 ? 4 : 0;
        if (in) kw->rejects[page][(page ? in->a : in->op) & 255]++;
        kw->failed++;
    } else
        kw->compiled++;
    return rc;
}

void kw_host_jit_free(KwJit *kw, U slot) {
    if (!kw || slot >= kw->limit) return;
    Slot *s = &kw->slots[slot];
    if (!s->range.size) return;
    const CwJitImage *im = kw->j->image;
    pthread_mutex_lock(&kw->lock);
    kw->table.slots[kw->table.index_of[s->func] - 1] =
        (W)(uintptr_t)(im->code + im->meta[CW_META_ENTRY(s->func)]);
    forget_fast(kw, s->func);
    release(kw, s->range);
    if (s->better.size) release(kw, s->better);
    kw->owner[s->func] = 0;
    *s = (Slot){0};
    kw->freed++;
    pthread_mutex_unlock(&kw->lock);
}

void kw_jit_stats(const KwJit *kw, W *compiled, W *failed, double *ms) {
    *compiled = kw ? kw->compiled : 0;
    *failed = kw ? kw->failed : 0;
    *ms = kw ? (double)kw->ns / 1e6 : 0.0;
}

void kw_jit_destroy(KwJit *kw, int report) {
    if (!kw) return;
    settle_helpers(kw, 1);
#ifdef CW_KWEMU_PROFILE
    prof_destroy(kw);
#endif
    if (report)
        fprintf(stderr,
                "  kwemu JIT:      caps=%u, %llu compiled, %llu failures, %llu freed, %.2f ms, %.2f MiB "
                "emitted, %.2f MiB peak\n",
                kw->caps, kw->compiled, kw->failed, kw->freed, kw->ns / 1e6, kw->emitted / 262144.,
                kw->peak / 262144.);
    if (report && (kw->optimized || kw->declined))
        fprintf(stderr, "  kwemu JIT tier 2: %llu optimized, %llu declined, %.2f ms on helper threads, %.2f MiB emitted\n", kw->optimized,
                kw->declined, kw->opt_ns / 1e6, kw->opt_emitted / 262144.);
    for (U i = 0; report && kw->declined && i < 4096; i++)
        if (helpers.why[i]) fprintf(stderr, "    declined at unkernel_kwemu_opt.c:%u: %u\n", i, helpers.why[i]);
    static const char *const prefix[] = {"", "FC ", "FD ", "FD 1", "FE "};
    for (U page = 0; report && kw->failed && page < 5; page++)
        for (U op = 0; op < 256; op++)
            if (kw->rejects[page][op])
                fprintf(stderr, "    rejected at opcode %s%02x: %u\n", prefix[page], op, kw->rejects[page][op]);
    free(kw->compiler);
    pthread_mutex_destroy(&kw->lock);
    free(kw);
}
