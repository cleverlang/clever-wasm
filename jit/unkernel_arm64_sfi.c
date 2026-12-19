/* Direct ARM64 -> ARM64 execution of guest user code (software fault isolation).
 *
 * unkernel.wasm runs Linux; its guest CPU, kwemu, runs AArch64 user programs. kwemu offers its
 * host one hook: "compile this hot block and put it into table slot n". In this mode every slot
 * leads to one native entry point. It takes the guest pc from kwemu's current block, loads the
 * guest registers into host registers and runs the guest's own instructions, translated one to
 * one, until something needs the kernel or kwemu: a system call, a page fault, an interrupt, the
 * end of the time slice or an instruction outside the whitelist. Then it stores the registers
 * back and returns to kwemu, whose state is exact at that instruction.
 *
 * Isolation: only whitelisted encodings are ever emitted, and every guest load and store goes
 * through kwemu's software TLB and then to [linear memory base + zero-extended 32-bit offset].
 * The 8 GiB behind the base are reserved, so no TLB content can reach host memory.
 *
 * Host registers: x27 linear memory, x28 kwemu's data TLBs, x29 instructions left, x16/x17/x30
 * temporaries, sp this vCPU's SfiFrame, x18 never. See gmap for the guest's. V0-V31 and NZCV are
 * the guest's own; no emitted sequence changes NZCV except the guest's instructions. */
#include "unkernel_arm64_sfi.h"
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* ---- kwemu's struct kw_cpu (ABI 7), checked at run time by layout_ok() -------------------- */
enum {
    CPU_PHYS = 0, CPU_PGD = 8, CPU_BUDGET = 24, CPU_ICOUNT = 32, CPU_EVENT = 40, EV_KINDS = 7,
    HART_RESV = 72, HART_RESV_VAL = 96,
    PRIV_GEN = 128,
    TLB_R = 1800, TLB_W = 263944, TLB_BITS = 14,
    DLOG = 526088, DLOG_LEN = 256,
    WR_HEAD = 526608, WR_NEXT = 526608 + 32768,
    TLB_X = 592144, XSETS = 256, /* 2 ways of {page, add, generation, -} per set */
    MARKS = 608528,
    BLOCKS = 674064, BLOCK_SIZE = 56, NBLOCKS = 32768,
    JSTATE = 9292112, SPLIT = JSTATE - 64,
    J_THRESHOLD = JSTATE + 4, J_REGION_MAX = JSTATE + 24, J_GROW = JSTATE + 28, J_CUR = JSTATE + 2096,
    J_SBOX = JSTATE + 85136, J_BUF = JSTATE + 103056,
    A64 = J_BUF + 32768, A64_ISA = A64, A64_EXCL_SIZE = A64 + 8, A64_EXCL_VAL2 = A64 + 16,
    A64_EPOCH_PTR = A64 + 32,
    CPU_USED = A64 + 40,
    R_PC = 256, R_NZCV = 264, R_FPCR = 268, R_FPSR = 272, R_TP = 280, R_V = 288, R_SIZE = 800,
    ISA_ALL = 1023,
};
#define CODE_FLAG (1ull << 63)
#define NO_RESV (~0ull)
#define EV_OURS 0x4946532eu /* in kw_cpu.ev.kind, which kwemu only writes: no kw_run() has returned */
#define FPCR_GUEST 0x07c00000u
#define FPSR_GUEST 0x0800009fu
/* What the compiled code tells kwemu (jitcore.zig). */
enum { RC_HAND_BACK = 0, RC_STOP = 66, RC_SYSCALL = 67, RC_REASON = 0xff, RC_TRAPPED = 0x100 };
/* Function table, as in unkernel_kwemu_jit.c. */
enum { SFI_TABLE_LEN = 8, SFI_TABLE = 3104 };

/* ---- engine state -------------------------------------------------------------------------- */
enum {
    MEM = 27, TLB = 28, JL = 29, T0 = 16, T1 = 17, T2 = 30, ZR = 31, SP_ = 31,
    JC_BITS = 16, JC_LOG = 2048, NCELL = 1 << 19, NPAGE = 16384, NHASH = 16384, NVC = 4096,
    NKEPT = 4, FAR_SPAN = 160, MAX_TRACE = 128, MAX_CHAIN = 64, MAX_SPAN = 240, CHUNK = 4096,
    STACK_BYTES = 256 << 10, GUARD_BYTES = 16 << 10,
};
/* Host register of each guest register (31 = SP); -1: lives in the frame. */
static const int8_t gmap[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, -1,
                                -1, -1, -1, 19, 20, 21, 22, 23, 24, 25, -1, -1, -1, 26, -1, 15};

typedef struct {
    uint64_t x[32]; /* registers without a host register, and all of them while C code runs */
    uint64_t tp;
    uint64_t resv, resv_val, resv_val2, resv_size; /* the exclusive monitor */
    uint64_t nzcv, t0, link, t2, jladj;
    uint64_t reserve; /* instructions of the slice beyond the current chunk */
    uint64_t irqp, epochp, epoch; /* epochp: kwemu's code epoch, or `zero` in a one-CPU kernel */
    uint64_t regs; /* host address of struct kw_regs */
    uint64_t host_sp;
    uint64_t exit_pc, exit_code, jl, tmp;
    uint64_t fpcr, fpsr, host_fpcr;
    uint64_t kept[NKEPT]; /* checked host addresses, for later accesses off the same base */
    Sfi *s;
    struct { uint64_t pc, code; } jc[1 << JC_BITS]; /* virtual pc -> host code */
    uint64_t cell[NCELL];                           /* targets of cross-page branches */
    uint64_t v[64];
    uint64_t zero;
} SfiFrame;
#define F(field) ((uint32_t)offsetof(SfiFrame, field))
_Static_assert(offsetof(SfiFrame, jc) <= 496 && !(offsetof(SfiFrame, jc) & 15), "jump cache within ldp range");

/* One guest page of code at one virtual address. */
typedef struct {
    uint64_t vpn, used; /* used: 64-byte lines translated so far; `copy` holds their words */
    uint32_t lin, rep, next;
    uint32_t cells; /* 1 + the first cell that leads here */
    uint32_t *nc;         /* translations that do not cluster accesses, by word */
    uint32_t entry[1024]; /* word offset of the host code << 1 | starts with an unsupported op */
    uint32_t copy[1024];
} SfiPage;

typedef struct { uint64_t next, adj; } Ret2;

struct Sfi {
    SfiFrame *f;
    CwJit *j;
    KwSlots table;
    uint8_t *mem, *cpu; /* linear memory; struct kw_cpu in it */
    uint32_t cpu_off;
    int state; /* 0 not checked, 1 good, -1 layout not recognised */
    uint32_t *code, *cp, *code_end, *code_start;
    uint32_t *st_entry, *st_exit, *st_exit_f, *st_miss, *st_ind, *st_link, *st_cell, *st_ncl, *st_emu, *st_budget, *st_split;
    uint32_t rep; /* generation of what is known about the address space */
    uint64_t pgd;
    /* Live pages (see unlink_cells). One CPU: a list with the exec-TLB generation of each. Several:
     * by read-TLB entry, with the entries that we took away and have to put back. */
    struct { uint64_t gen; uint32_t page, set; } live[2 * XSETS];
    uint32_t nlive, njc, ntaken;
    uint64_t live_map[(1 << TLB_BITS) / 64], live_vpn[1 << TLB_BITS];
    uint32_t live_page[1 << TLB_BITS];
    uint16_t taken[256];
    uint32_t unvouched[256], nunvouched; /* live until the next kw_run() only */
    uint16_t jc_log[JC_LOG]; /* jump-cache entries in use */
    int smp;                 /* the kernel has a code epoch */
    int compiled;            /* kwemu called us to compile since the last entry, at generation ... */
    uint64_t compiled_gen;
    uint64_t before; /* kwemu's instruction count when it entered the block it called us for */
    uint64_t icount; /* what it will be if nothing but us runs until the next kw_run() */
    uint64_t entry_pc, allowed;
    uint32_t ninsn;
    uint8_t *split[2]; /* where the two halves of a page-crossing store go */
    uint32_t split_n[2];
    SfiPage *vc[NVC];
    uint32_t hash[NHASH], npages, ncells;
    SfiPage *pages;
    uint32_t cell_stub[NCELL], cell_next[NCELL];
    uint32_t start[SFI_CODE_BYTES / 4 / 32]; /* bit per word: a verified translation is entered here */
    uint32_t hold[2];
    int fresh;
    uint32_t threshold;
    uint64_t insns;
    uint64_t n_entries, n_syscalls, n_stops, n_handbacks, n_traps, n_miss, n_split, n_bumps, n_flush, n_drops, n_traces, n_ind, n_emu,
        n_dirty, n_guest, n_flagged, n_ncl, n_runs, n_late;
    uint64_t unsup[64]; /* unsupported words met, for the report */
    uint64_t unsup_n[64];
    void *map;
    size_t map_bytes;
};

static inline uint64_t ld64(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline uint32_t ld32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void st64(void *p, uint64_t v) { memcpy(p, &v, 8); }
static inline void st32(void *p, uint32_t v) { memcpy(p, &v, 4); }
static inline uint32_t bits(uint32_t w, int hi, int lo) { return (w >> lo) & ((2u << (hi - lo)) - 1); }
static inline uint64_t mem_bytes(const Sfi *s) { return s->j->ctx->reserved[0]; }

/* ---- encoder ------------------------------------------------------------------------------- */
static inline void E(Sfi *s, uint32_t w) { *s->cp++ = w; }
static void e_mov(Sfi *s, int d, int n) { if (d != n) E(s, 0xAA0003E0u | (uint32_t)n << 16 | (uint32_t)d); }
static void e_imm(Sfi *s, int d, uint64_t v) {
    int first = 1, inv = 0;
    for (int i = 0, z = 0, o = 0; i < 4; i++) {
        uint32_t h = (uint32_t)(v >> 16 * i) & 0xffff;
        z += h == 0;
        o += h == 0xffff;
        if (i == 3) inv = o > z;
    }
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t h = (uint32_t)(v >> 16 * i) & 0xffff;
        if (h == (inv ? 0xffffu : 0u)) continue;
        if (first) E(s, (inv ? 0x92800000u : 0xD2800000u) | i << 21 | (inv ? h ^ 0xffff : h) << 5 | (uint32_t)d);
        else E(s, 0xF2800000u | i << 21 | h << 5 | (uint32_t)d);
        first = 0;
    }
    if (first) E(s, (inv ? 0x92800000u : 0xD2800000u) | (uint32_t)d);
}
/* d = n + v; register 31 means sp. */
static void e_addi(Sfi *s, int d, int n, int64_t v) {
    uint32_t op = v < 0 ? 0xD1000000u : 0x91000000u;
    uint64_t a = (uint64_t)(v < 0 ? -v : v);
    if (a >> 12) {
        E(s, op | 1u << 22 | (uint32_t)(a >> 12 & 4095) << 10 | (uint32_t)n << 5 | (uint32_t)d);
        n = d;
        if (!(a & 4095)) return;
    }
    if (a & 4095 || n != d) E(s, op | (uint32_t)(a & 4095) << 10 | (uint32_t)n << 5 | (uint32_t)d);
}
static void e_add(Sfi *s, int d, int n, int m, int lsl) {
    E(s, 0x8B000000u | (uint32_t)m << 16 | (uint32_t)lsl << 10 | (uint32_t)n << 5 | (uint32_t)d);
}
static void e_sub(Sfi *s, int d, int n, int m) { E(s, 0xCB000000u | (uint32_t)m << 16 | (uint32_t)n << 5 | (uint32_t)d); }
static void e_addx(Sfi *s, int d, int n, int m, int opt, int sh) {
    E(s, 0x8B200000u | (uint32_t)m << 16 | (uint32_t)opt << 13 | (uint32_t)sh << 10 | (uint32_t)n << 5 | (uint32_t)d);
}
static void e_ubfx(Sfi *s, int d, int n, int lsb, int w) {
    E(s, 0xD3400000u | (uint32_t)lsb << 16 | (uint32_t)(lsb + w - 1) << 10 | (uint32_t)n << 5 | (uint32_t)d);
}
static void e_eor(Sfi *s, int d, int n, int m, int lsr) {
    E(s, 0xCA400000u | (uint32_t)m << 16 | (uint32_t)lsr << 10 | (uint32_t)n << 5 | (uint32_t)d);
}
static void e_ldp(Sfi *s, int a, int b, int n, uint32_t off) {
    E(s, 0xA9400000u | (off / 8 & 127) << 15 | (uint32_t)b << 10 | (uint32_t)n << 5 | (uint32_t)a);
}
static void e_stp(Sfi *s, int a, int b, int n, uint32_t off) {
    E(s, 0xA9000000u | (off / 8 & 127) << 15 | (uint32_t)b << 10 | (uint32_t)n << 5 | (uint32_t)a);
}
static void e_ldr(Sfi *s, int t, int n, uint32_t off) { E(s, 0xF9400000u | off / 8 << 10 | (uint32_t)n << 5 | (uint32_t)t); }
static void e_str(Sfi *s, int t, int n, uint32_t off) { E(s, 0xF9000000u | off / 8 << 10 | (uint32_t)n << 5 | (uint32_t)t); }
static void e_br(Sfi *s, int n) { E(s, 0xD61F0000u | (uint32_t)n << 5); }
static void e_blr(Sfi *s, int n) { E(s, 0xD63F0000u | (uint32_t)n << 5); }
static void e_ret(Sfi *s, int n) { E(s, 0xD65F0000u | (uint32_t)n << 5); }
static void e_b(Sfi *s, const uint32_t *to) { E(s, 0x14000000u | ((uint32_t)(to - s->cp) & 0x3ffffff)); }
static void e_bl(Sfi *s, const uint32_t *to) { E(s, 0x94000000u | ((uint32_t)(to - s->cp) & 0x3ffffff)); }
/* Conditional branches with the offset left open; returns the site. */
static uint32_t *e_cbnz(Sfi *s, int t) { E(s, 0xB5000000u | (uint32_t)t); return s->cp - 1; }
static uint32_t *e_cbnzw(Sfi *s, int t) { E(s, 0x35000000u | (uint32_t)t); return s->cp - 1; }
static uint32_t *e_cbz(Sfi *s, int t) { E(s, 0xB4000000u | (uint32_t)t); return s->cp - 1; }
static uint32_t *e_tbnz63(Sfi *s, int t) { E(s, 0xB7F80000u | (uint32_t)t); return s->cp - 1; }
/* Point the branch at `site` to `to`; 0 if it does not reach. */
static int set_branch(uint32_t *site, const uint32_t *to) {
    int64_t d = to - site;
    uint32_t w = *site;
    if ((w & 0x7c000000u) == 0x14000000u) { /* b, bl */
        if (d < -(1 << 25) || d >= 1 << 25) return 0;
        *site = (w & 0xfc000000u) | ((uint32_t)d & 0x3ffffff);
    } else if ((w & 0x7e000000u) == 0x36000000u) { /* tbz, tbnz */
        if (d < -(1 << 13) || d >= 1 << 13) return 0;
        *site = (w & 0xfff8001fu) | ((uint32_t)d & 0x3fff) << 5;
    } else { /* b.cond, cbz, cbnz */
        if (d < -(1 << 18) || d >= 1 << 18) return 0;
        *site = (w & 0xff00001fu) | ((uint32_t)d & 0x7ffff) << 5;
    }
    return 1;
}
static void here(Sfi *s, uint32_t *site) {
    if (set_branch(site, s->cp)) return;
    fputs("unkernel: arm64-sfi: a branch does not reach its stub\n", stderr); /* traces are too short for this */
    abort();
}

/* ---- C side: address translation ------------------------------------------------------------- */
static uint64_t untag(uint64_t pc) { return pc & (uint64_t)((int64_t)(pc << 8) >> 8); }

/* The linear address `va` maps to with permission `need` (kwemu.zig translate), or -1. */
static int64_t walk(const Sfi *s, uint64_t va, uint64_t need) {
    const uint64_t phys = ld64(s->cpu + CPU_PHYS), limit = mem_bytes(s);
    uint64_t table = ld64(s->cpu + CPU_PGD), e;
    if (va >> 48) return -1;
    for (int level = 3;; level--) {
        uint64_t at = phys + table + ((va >> (12 + 9 * level)) & 511) * 8;
        if (at & 7 || at > limit - 8) return -1;
        e = __atomic_load_n((const uint64_t *)(const void *)(s->mem + at), __ATOMIC_RELAXED);
        if (!(e & 1)) return -1;
        if (e & 14) {
            if (level) return -1;
            break;
        }
        if (!level) return -1;
        table = (e >> 10 & ((1ull << 44) - 1)) << 12;
    }
    if ((e & need) != need || (e & 6) == 4) return -1;
    uint64_t page = phys + ((e >> 10 & ((1ull << 44) - 1)) << 12);
    if (page > limit - 4096 || page & 4095) return -1;
    return (int64_t)(page | (va & 4095));
}
#define PTE_READ (2ull | 16 | 64)
#define PTE_WRITE (4ull | 16 | 64 | 128)
#define PTE_EXEC (8ull | 16 | 64)

/* Chunks of the page that hold code kwemu has decoded. */
static uint64_t code_marks(const Sfi *s, uint64_t page) {
    const uint8_t *set = s->cpu + MARKS + ((page >> 12 & 511) * 8) * 16;
    for (int i = 0; i < 8; i++)
        if ((ld64(set + 16 * i) & ~0xff0ull) == (page | 1)) return ld64(set + 16 * i + 8);
    return 0;
}

static void log_fill(Sfi *s, uint32_t x) {
    uint8_t *d = s->cpu + DLOG;
    uint64_t n = ld64(d);
    uint16_t h = (uint16_t)x;
    if (n < DLOG_LEN) memcpy(d + 8 + 2 * n, &h, 2);
    if (n <= DLOG_LEN) st64(d, n + 1);
}

static inline uint16_t ld16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline void st16(void *p, uint16_t v) { memcpy(p, &v, 2); }

static void tlb_fill_write(Sfi *s, uint64_t vpn, uint64_t page, int flagged) {
    const uint32_t mask = (1u << TLB_BITS) - 1, d = (uint32_t)vpn & mask;
    uint8_t *e = s->cpu + TLB_W + 16 * d, *head = s->cpu + WR_HEAD, *next = s->cpu + WR_NEXT;
    uint64_t tag = ld64(e);
    if (tag != ~0ull) { /* kwemu's reverse map of write entries: leave the old page's chain */
        uint8_t *p = head + 2 * (((tag << 12) + ld64(e + 8)) >> 12 & mask);
        for (uint32_t k = 0; ld16(p) && k <= mask; k++) {
            uint32_t i = (uint32_t)ld16(p) - 1;
            if (i == d) { st16(p, ld16(next + 2 * d)); break; }
            p = next + 2 * (i & mask);
        }
    }
    st64(e, vpn | (flagged ? CODE_FLAG : 0));
    st64(e + 8, page - (vpn << 12));
    uint8_t *b = head + 2 * (page >> 12 & mask);
    st16(next + 2 * d, ld16(b));
    st16(b, (uint16_t)(d + 1));
    log_fill(s, d | 0x8000);
}

/* Linear address for an access of `n` bytes at `va` inside one page, or -1 if only kwemu can do
 * it (a fault, or a store into decoded code). *flagged: a store that must not use the TLB. */
static int64_t xlate(Sfi *s, uint64_t va, uint32_t n, int write, int *flagged) {
    int64_t lin = walk(s, va, write ? PTE_WRITE : PTE_READ);
    uint64_t vpn = va >> 12, page = (uint64_t)lin & ~4095ull;
    if (flagged) *flagged = 0;
    if (lin < 0) return -1;
    if (!write) {
        uint8_t *e = s->cpu + TLB_R + 16 * (vpn & ((1u << TLB_BITS) - 1));
        if (ld64(e) == vpn) return lin;
        const uint32_t d = (uint32_t)vpn & ((1u << TLB_BITS) - 1);
        if (s->live_map[d >> 6] >> (d & 63) & 1 && s->ntaken < 256) s->taken[s->ntaken++] = (uint16_t)d;
        st64(e, vpn);
        st64(e + 8, page - (vpn << 12));
        log_fill(s, (uint32_t)vpn & ((1u << TLB_BITS) - 1));
        return lin;
    }
    uint64_t marks = code_marks(s, page);
    if (marks) {
        uint32_t a = (uint32_t)va & 4095, first = a >> 6, last = (a + n - 1) >> 6;
        s->n_flagged++;
        if (marks >> first & ((2ull << (last - first)) - 1)) return -1;
        if (flagged) *flagged = 1;
        return lin;
    }
    uint8_t *e = s->cpu + TLB_W + 16 * (vpn & ((1u << TLB_BITS) - 1));
    if (ld64(e) != vpn) tlb_fill_write(s, vpn, page, 0);
    return lin;
}

/* ---- decoder: the whitelist -------------------------------------------------------------------- */
enum {
    K_UNSUP, K_NOP, K_ALU, K_CONST, K_MEM, K_EMU,
    K_MRS_TP, K_MSR_TP, K_MSR_FPCR, K_MSR_FPSR, K_ISB, K_CLREX,
    /* control flow; from K_B on they end a trace */
    K_BCOND, K_CBZ, K_TBZ, K_B, K_BL, K_BR, K_BLR, K_RET, K_SVC,
};
enum { RD_R = 1, RD_W = 2, RN_R = 4, RM_R = 8, RA_R = 16, RD_SP = 32, RN_SP = 64 };
enum { M_ONE, M_PAIR, M_STRUCT, M_ORDERED, M_LSE, M_CAS, M_ZVA, M_PROBE };

typedef struct {
    uint32_t raw, wr; /* wr: guest registers written (bit 31: SP), writeback not included */
    uint8_t k, f;
    uint8_t mk, rn, store, size, wb, lit, regoff; /* wb: 1 immediate, 2 register */
    int32_t off, wbimm;
    uint64_t value; /* constant or branch target */
} Dec;

static int logical_imm_ok(uint32_t w) {
    uint32_t sf = w >> 31, n = bits(w, 22, 22), imms = bits(w, 15, 10), v = n << 6 | (~imms & 63);
    if (!sf && n) return 0;
    int len = 31 - (v ? __builtin_clz(v) : 32);
    if (len < 1) return 0;
    uint32_t levels = (1u << len) - 1;
    return (imms & levels) != levels;
}

static int dp_flags(uint32_t w) {
    const uint32_t sf = w >> 31, opc = bits(w, 30, 29);
    if ((w >> 25 & 15) == 8 || (w >> 25 & 15) == 9) {
        switch (bits(w, 25, 23)) {
        case 2: return RN_R | RN_SP | RD_W | (opc & 1 ? 0 : RD_SP);
        case 4: return logical_imm_ok(w) ? RN_R | RD_W | (opc == 3 ? 0 : RD_SP) : -1;
        case 5:
            if (opc == 1 || (!sf && bits(w, 22, 21) >= 2)) return -1;
            return RD_W | (opc == 3 ? RD_R : 0);
        case 6:
            if (opc == 3 || sf != bits(w, 22, 22) || (!sf && (bits(w, 21, 16) > 31 || bits(w, 15, 10) > 31))) return -1;
            return RN_R | RD_W | (opc == 1 ? RD_R : 0);
        case 7:
            if (opc || bits(w, 21, 21) || bits(w, 22, 22) != sf || (!sf && bits(w, 15, 10) > 31)) return -1;
            return RN_R | RM_R | RD_W;
        default: return -1;
        }
    }
    const uint32_t op2 = bits(w, 24, 21), low6 = bits(w, 15, 10);
    if (!bits(w, 28, 28)) {
        if (!(op2 & 8)) return !sf && low6 > 31 ? -1 : RN_R | RM_R | RD_W;
        if (!(op2 & 1)) return bits(w, 23, 22) == 3 || (!sf && low6 > 31) ? -1 : RN_R | RM_R | RD_W;
        if (bits(w, 23, 22) || bits(w, 12, 10) > 4) return -1;
        return RN_R | RN_SP | RM_R | RD_W | (opc & 1 ? 0 : RD_SP);
    }
    if (op2 & 8) {
        if (opc) return -1;
        switch (bits(w, 23, 21)) {
        case 0: break;
        case 1: case 5: if (!sf) return -1; break;
        case 2: case 6: if (!sf || bits(w, 15, 15)) return -1; break;
        default: return -1;
        }
        return RN_R | RM_R | RA_R | RD_W;
    }
    switch (op2) {
    case 0: return low6 ? -1 : RN_R | RM_R | RD_W;
    case 2:
        if (!(opc & 1) || bits(w, 10, 10) || bits(w, 4, 4)) return -1;
        return bits(w, 11, 11) ? RN_R : RN_R | RM_R;
    case 4: return opc & 1 || bits(w, 11, 11) ? -1 : RN_R | RM_R | RD_W;
    case 6:
        if (opc & 1) return -1;
        if (opc) {
            if (bits(w, 20, 16) || low6 > 5 || (low6 == 3 && !sf)) return -1;
            return RN_R | RD_W;
        }
        if (low6 == 2 || low6 == 3 || (low6 >= 8 && low6 <= 11)) return RN_R | RM_R | RD_W;
        if (low6 >= 16 && low6 <= 23) return sf == ((low6 & 3) == 3) ? RN_R | RM_R | RD_W : -1;
        return -1;
    default: return -1;
    }
}

/* Scalar floating point: the general registers it uses, or -1. */
static int fp_flags(uint32_t w) {
    const uint32_t sf = w >> 31, type = bits(w, 23, 22), rm = bits(w, 20, 19), op = bits(w, 18, 16);
    if (bits(w, 29, 29)) return -1;
    if (!bits(w, 24, 24) && !bits(w, 21, 21)) { /* fixed point */
        if ((!sf && bits(w, 15, 10) < 32) || type > 1) return -1;
        uint32_t k = bits(w, 20, 16);
        return k == 2 || k == 3 ? RN_R : k == 24 || k == 25 ? RD_W : -1;
    }
    if (!bits(w, 24, 24) && !bits(w, 15, 10)) {
        if (op >= 6) {
            uint32_t k = sf << 4 | type << 2 | rm;
            if (k == 7) return op == 6 ? RD_W : -1; /* FJCVTZS */
            return k == 0 || k == 20 || k == 25 ? op == 6 ? RD_W : RN_R : -1;
        }
        if (type > 1) return -1;
        if (op < 2) return RD_W;
        if (rm) return -1;
        return op < 4 ? RN_R : RD_W;
    }
    if (sf) return -1;
    if (bits(w, 24, 24)) return type <= 1 ? 0 : -1;
    if (bits(w, 14, 10) == 16) {
        uint32_t o = bits(w, 20, 15);
        if ((o & 0x3c) == 4) {
            uint32_t to = o & 3;
            return to == type || to == 2 || type == 2 ? -1 : 0;
        }
        if (type > 1) return -1;
        return o <= 3 || (o >= 8 && o <= 12) || o == 14 || o == 15 ? 0 : -1;
    }
    if (bits(w, 13, 10) == 8) {
        if (bits(w, 15, 14) || bits(w, 2, 0) || type > 1) return -1;
        return bits(w, 3, 3) && bits(w, 20, 16) ? -1 : 0;
    }
    if (bits(w, 12, 10) == 4) return bits(w, 9, 5) || type > 1 ? -1 : 0;
    if (type > 1) return -1;
    if (bits(w, 11, 10) == 2) return bits(w, 15, 12) > 8 ? -1 : 0;
    return bits(w, 11, 10) ? 0 : -1; /* conditional compare and select */
}

static int three_same_fp(uint32_t w, int scalar) {
    /* U : size<1> : opcode<2:0> -> 1 vector, 2 scalar too */
    static const uint8_t t[4][8] = {
        {1, 1, 1, 2, 2, 0, 1, 2}, {1, 1, 1, 0, 0, 0, 1, 2}, {1, 0, 1, 1, 2, 2, 1, 1}, {1, 0, 2, 0, 2, 2, 1, 0}};
    int v = t[bits(w, 29, 29) << 1 | bits(w, 23, 23)][bits(w, 13, 11)];
    if (!v || (scalar && v < 2)) return -1;
    return !scalar && bits(w, 22, 22) && !bits(w, 30, 30) ? -1 : 0;
}

static int three_same(uint32_t w, int scalar) {
    enum { ALL = 15, ND = 7, HS = 6, BB = 1, DD = 8 };
    static const uint8_t vec[24] = {ND, ALL, ND, 0, ND, ALL, ALL, ALL, ALL, ALL, ALL, ALL,
                                    ND, ND, ND, ND, ALL, ALL, ND, 255, ND, ND, HS, 254};
    static const uint8_t sca[24] = {0, ALL, 0, 0, 0, ALL, DD, DD, DD, ALL, DD, ALL, 0, 0, 0, 0, DD, DD, 0, 0, 0, 0, HS, 0};
    const uint32_t op = bits(w, 15, 11), size = bits(w, 23, 22), u = bits(w, 29, 29);
    if (op >= 24) return three_same_fp(w, scalar);
    uint32_t ok = scalar ? sca[op] : vec[op];
    if (ok == 255) ok = u ? BB : ND;
    if (ok == 254) ok = u ? 0 : ALL;
    if (!(ok >> size & 1) || (!scalar && size == 3 && !bits(w, 30, 30))) return -1;
    return 0;
}

static int two_misc_fp(uint32_t w, int scalar) {
    const uint32_t u = bits(w, 29, 29), a = bits(w, 23, 23), sz = bits(w, 22, 22), op = bits(w, 16, 12), q = bits(w, 30, 30);
    if (!a && op == 0x16) return u ? (sz ? 0 : -1) : scalar ? -1 : 0;
    if (!a && op == 0x17) return u || scalar ? -1 : 0;
    /* 1 both, 2 vector only, 3 scalar only; index op - 12 */
    static const uint8_t t[4][20] = {
        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 2, 1, 1, 1, 1, 0, 0},
        {1, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 2, 2, 1, 1, 0, 1, 0, 3},
        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 2, 1, 1, 1, 1, 0, 0},
        {1, 1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 1, 1, 0, 1, 0, 2}};
    if (op < 12) return -1;
    int v = t[u << 1 | a][op - 12];
    if (!v || v == (scalar ? 2 : 3)) return -1;
    return !scalar && sz && !q ? -1 : 0;
}

static int two_misc(uint32_t w, int scalar) {
    const uint32_t q = bits(w, 30, 30), u = bits(w, 29, 29), size = bits(w, 23, 22), op = bits(w, 16, 12);
    if (op == 3 || op == 7 || op == 8 || op == 9 || (op == 10 && !u) || op == 11) {
        if (scalar) return op == 3 || op == 7 || size == 3 ? 0 : -1;
        return size == 3 && !q ? -1 : 0;
    }
    if (scalar) {
        if (op == 0x12 || op == 0x14) return size == 3 || (op == 0x12 && !u) ? -1 : 0;
        return (op >= 12 && op <= 15) || (op >= 0x16 && op <= 0x1f) ? two_misc_fp(w, 1) : -1;
    }
    switch (op) {
    case 0: case 1: return (op == 1 && u) || size >= (op == 1 ? 1u : u ? 2u : 3u) ? -1 : 0;
    case 2: case 4: case 6: return size == 3 ? -1 : 0;
    case 5: return size == 0 || (u && size == 1) ? 0 : -1;
    case 0x12: case 0x14: return size == 3 ? -1 : 0;
    case 0x13: return !u || size == 3 ? -1 : 0;
    case 0x1c: if (size >= 2) return size == 3 ? -1 : 0; return two_misc_fp(w, 0);
    default: return (op >= 12 && op <= 15) || op >= 0x16 ? two_misc_fp(w, 0) : -1;
    }
}

static int across(uint32_t w) {
    const uint32_t q = bits(w, 30, 30), u = bits(w, 29, 29), size = bits(w, 23, 22), op = bits(w, 16, 12);
    if (op == 12 || op == 15) return u && q && !(size & 1) ? 0 : -1;
    if (op != 3 && op != 10 && op != 26 && !(op == 27 && !u)) return -1;
    return size == 3 || (size == 2 && !q) ? -1 : 0;
}

static int three_diff(uint32_t w, int scalar) {
    const uint32_t u = bits(w, 29, 29), size = bits(w, 23, 22), op = bits(w, 15, 12);
    if (op == 15) return -1;
    if (op == 9 || op == 11 || op == 13) return u || size == 0 || size == 3 ? -1 : 0;
    if (scalar) return -1;
    if (op == 14) return u || (size != 0 && size != 3) ? -1 : 0;
    return size == 3 ? -1 : 0;
}

static int shift_imm(uint32_t w, int scalar) {
    const uint32_t q = bits(w, 30, 30), u = bits(w, 29, 29), immh = bits(w, 22, 19), op = bits(w, 15, 11);
    if (!immh) return -1;
    const uint32_t size = 31 - (uint32_t)__builtin_clz(immh);
    if (op == 28 || op == 31) return size < 2 || (size == 3 && !scalar && !q) ? -1 : 0;
    switch (op) {
    case 0: case 2: case 4: case 6: case 10: break;
    case 8: case 12: if (!u) return -1; break;
    case 14: break;
    case 16: case 17: if (!u && scalar) return -1; return size == 3 ? -1 : 0;
    case 18: case 19: return size == 3 ? -1 : 0;
    case 20: return scalar || size == 3 ? -1 : 0;
    default: return -1;
    }
    if (scalar) return op < 12 && size != 3 ? -1 : 0;
    return size == 3 && !q ? -1 : 0;
}

static int by_element(uint32_t w, int scalar) {
    const uint32_t q = bits(w, 30, 30), u = bits(w, 29, 29), size = bits(w, 23, 22), op = bits(w, 15, 12);
    if (op == 1 || op == 5 || op == 9) {
        if ((op != 9 && u) || !(size & 2)) return -1;
        return (size & 1) && (bits(w, 21, 21) || (!scalar && !q)) ? -1 : 0;
    }
    if (op == 14) return scalar || size != 2 ? -1 : 0;
    switch (op) {
    case 0: case 4: if (!u || scalar) return -1; break;
    case 8: if (u || scalar) return -1; break;
    case 2: case 6: case 10: if (scalar) return -1; break;
    case 3: case 7: case 11: case 12: case 13: if (u) return -1; break;
    default: return -1;
    }
    return size == 1 || size == 2 ? 0 : -1;
}

static int crypto_ok(uint32_t w) {
    if ((w & 0xff3e0c00u) == 0x4e280800u) return bits(w, 23, 22) == 0 && bits(w, 16, 12) >= 4 && bits(w, 16, 12) <= 7;
    if ((w & 0xff208c00u) == 0x5e000000u) return bits(w, 23, 22) == 0 && bits(w, 14, 12) != 7;
    if ((w & 0xff3e0c00u) == 0x5e280800u) return bits(w, 23, 22) == 0 && bits(w, 16, 12) <= 2;
    if ((w & 0xffe0b000u) == 0xce608000u) return !bits(w, 14, 14);
    if ((w & 0xfffff000u) == 0xcec08000u) return !bits(w, 11, 10);
    if ((w & 0xff808000u) == 0xce000000u) return bits(w, 22, 21) < 2;
    return (w & 0xffe00000u) == 0xce800000u;
}

/* AdvSIMD moves and logic: general registers used, or -1. */
static int simd_move_flags(uint32_t w) {
    const uint32_t q = bits(w, 30, 30), u = bits(w, 29, 29);
    if ((w & 0xdfe08400u) == 0x5e000400u) return u || bits(w, 14, 11) || !bits(w, 19, 16) ? -1 : 0;
    if ((w & 0x9fe08400u) == 0x0e000400u) {
        const uint32_t imm5 = bits(w, 20, 16), imm4 = bits(w, 14, 11);
        if (!(imm5 & 15)) return -1;
        const uint32_t size = (uint32_t)__builtin_ctz(imm5);
        if (u) return q ? 0 : -1;
        switch (imm4) {
        case 0: return size == 3 && !q ? -1 : 0;
        case 1: return size == 3 && !q ? -1 : RN_R;
        case 3: return q ? RN_R : -1;
        case 5: return size == 3 || (size == 2 && !q) ? -1 : RD_W;
        case 7: return q != (size == 3) ? -1 : RD_W;
        default: return -1;
        }
    }
    if ((w & 0xbf208c00u) == 0x0e000000u) return bits(w, 23, 22) ? -1 : 0;
    if ((w & 0xbf208c00u) == 0x0e000800u) return !bits(w, 13, 12) || (bits(w, 23, 22) == 3 && !q) ? -1 : 0;
    if ((w & 0xbf208400u) == 0x2e000000u) return bits(w, 23, 22) || (!q && bits(w, 14, 14)) ? -1 : 0;
    if ((w & 0x9ff80400u) == 0x0f000400u) return bits(w, 11, 11) || (bits(w, 15, 12) == 15 && u && !q) ? -1 : 0;
    if ((w & 0x9f20fc00u) == 0x0e201c00u) return 0;
    return -2; /* not this class */
}

static int simd_flags(uint32_t w) {
    const uint32_t top = w >> 28;
    if ((top & 5) == 1) return fp_flags(w);
    if (top == 12) return crypto_ok(w) ? 0 : -1;
    if (top & 8) return -1;
    if ((w & 0xff3e0c00u) == 0x4e280800u || (w & 0xff208c00u) == 0x5e000000u || (w & 0xff3e0c00u) == 0x5e280800u)
        return crypto_ok(w) ? 0 : -1;
    int f = simd_move_flags(w);
    if (f != -2) return f;
    if (top & 1) {
        if ((w & 0xdf200400u) == 0x5e200400u) return three_same(w, 1);
        if ((w & 0xdf3e0c00u) == 0x5e300800u) {
            const uint32_t op = bits(w, 16, 12), u = bits(w, 29, 29);
            if (op == 27) return u || bits(w, 23, 22) != 3 ? -1 : 0;
            return u && (op == 12 || op == 15 || (op == 13 && !bits(w, 23, 23))) ? 0 : -1;
        }
        if ((w & 0xdf3e0c00u) == 0x5e200800u) return two_misc(w, 1);
        if ((w & 0xdf200c00u) == 0x5e200000u) return three_diff(w, 1);
        if ((w & 0xdf800400u) == 0x5f000400u) return shift_imm(w, 1);
        if ((w & 0xdf000400u) == 0x5f000000u) return by_element(w, 1);
        return -1;
    }
    if ((w & 0x9f200400u) == 0x0e200400u) return three_same(w, 0);
    if ((w & 0x9f3e0c00u) == 0x0e300800u) return across(w);
    if ((w & 0x9f3e0c00u) == 0x0e200800u) return two_misc(w, 0);
    if ((w & 0x9f200c00u) == 0x0e200000u) return three_diff(w, 0);
    if ((w & 0x9f800400u) == 0x0f000400u) return shift_imm(w, 0);
    if ((w & 0x9f000400u) == 0x0f000000u) return by_element(w, 0);
    if ((w & 0x9f208400u) == 0x0e008400u) return bits(w, 14, 11) == 2 && bits(w, 23, 22) == 2 ? 0 : -1;
    return -1;
}

static int64_t sx(uint64_t v, int n) { return (int64_t)(v << (64 - n)) >> (64 - n); }
static uint32_t gbit(uint32_t r) { return r == 31 ? 0 : 1u << r; }

static void dec_struct(Dec *d, uint32_t w) {
    const uint32_t q = bits(w, 30, 30), load = bits(w, 22, 22), post = bits(w, 23, 23), size = bits(w, 11, 10);
    uint32_t bytes;
    if (!bits(w, 24, 24)) {
        uint32_t n, selem = 1;
        if (bits(w, 21, 21) || (!post && bits(w, 20, 16))) return;
        switch (bits(w, 15, 12)) {
        case 0: n = selem = 4; break;
        case 2: n = 4; break;
        case 4: n = selem = 3; break;
        case 6: n = 3; break;
        case 7: n = 1; break;
        case 8: n = selem = 2; break;
        case 10: n = 2; break;
        default: return;
        }
        if (size == 3 && !q && selem != 1) return;
        bytes = n * (q ? 16 : 8);
    } else {
        const uint32_t op = bits(w, 15, 13), sb = bits(w, 12, 12), selem = ((op & 1) << 1 | bits(w, 21, 21)) + 1;
        uint32_t scale = 0;
        if (!post && bits(w, 20, 16)) return;
        switch (op >> 1) {
        case 0: break;
        case 1: if (size & 1) return; scale = 1; break;
        case 2:
            if (!size) scale = 2;
            else if (size == 1 && !sb) scale = 3;
            else return;
            break;
        default: if (!load || sb) return; scale = size;
        }
        bytes = selem << scale;
    }
    d->k = K_MEM;
    d->mk = M_STRUCT;
    d->store = !load;
    d->size = (uint8_t)bytes;
    d->rn = (uint8_t)bits(w, 9, 5);
    if (post) {
        d->wb = bits(w, 20, 16) == 31 ? 1 : 2;
        d->wbimm = (int32_t)bytes;
    }
}

static void dec_ldst(Dec *d, uint32_t w, uint64_t pc) {
    const uint32_t size = bits(w, 31, 30), rt = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16), simd = bits(w, 26, 26),
                   rt2 = bits(w, 14, 10);
    d->rn = (uint8_t)rn;
    if ((w & 0xbe000000u) == 0x0c000000u) { dec_struct(d, w); return; }
    if ((w & 0x3f000000u) == 0x08000000u) { /* exclusive, ordered, compare and swap */
        const uint32_t o2 = bits(w, 23, 23), load = bits(w, 22, 22), o1 = bits(w, 21, 21), o0 = bits(w, 15, 15);
        if (o2 && !o1) {
            if (!o0 || rm != 31 || rt2 != 31) return;
            *d = (Dec){.raw = w, .k = K_MEM, .mk = M_ORDERED, .rn = (uint8_t)rn, .store = !load, .size = (uint8_t)(1 << size),
                       .wr = load ? gbit(rt) : 0};
        } else if (o2) {
            if (rt2 != 31) return;
            *d = (Dec){.raw = w, .k = K_MEM, .mk = M_CAS, .rn = (uint8_t)rn, .store = 1, .size = (uint8_t)(1 << size), .wr = gbit(rm)};
        } else if (o1 && size < 2) { /* CASP */
            if (rt2 != 31 || rm & 1 || rt & 1) return;
            d->k = K_EMU;
            d->wr = gbit(rm) | gbit(rm + 1);
        } else {
            if (!o1 && rt2 != 31) return;
            if (load && rm != 31) return;
            d->k = K_EMU;
            d->wr = load ? gbit(rt) | (o1 ? gbit(rt2) : 0) : gbit(rm);
        }
        return;
    }
    if ((w & 0x3b000000u) == 0x18000000u) {
        if (simd && size == 3) return;
        if (!simd && size == 3) { d->k = K_NOP; return; }
        d->k = K_MEM;
        d->mk = M_ONE;
        d->lit = 1;
        d->value = pc + (uint64_t)sx((uint64_t)bits(w, 23, 5) << 2, 21);
        d->size = (uint8_t)(simd ? 4 << size : size == 1 ? 8 : 4);
        /* as a register load: size, V, opc */
        d->raw = simd ? (size == 0 ? 0xBC400000u : size == 1 ? 0xFC400000u : 0x3CC00000u)
                      : (size == 0 ? 0xB8400000u : size == 1 ? 0xF8400000u : 0xB8800000u);
        d->raw |= rt;
        d->wr = simd ? 0 : gbit(rt);
        return;
    }
    if ((w & 0x38000000u) == 0x28000000u) {
        const uint32_t idx = bits(w, 25, 23), load = bits(w, 22, 22);
        if (idx > 3 || size == 3 || (!simd && size == 1 && (!load || !idx))) return;
        const int scale = simd ? 2 + (int)size : size == 2 ? 3 : 2;
        const int32_t off = (int32_t)sx(bits(w, 21, 15), 7) * (1 << scale);
        d->k = K_MEM;
        d->mk = M_PAIR;
        d->store = !load;
        d->size = (uint8_t)(2 << scale);
        d->off = idx == 1 ? 0 : off;
        d->wb = idx & 1;
        d->wbimm = off;
        d->wr = load && !simd ? gbit(rt) | gbit(rt2) : 0;
        return;
    }
    if ((w & 0x38000000u) != 0x38000000u) return;
    if ((w & 0x01200c00u) == 0x00200000u) { /* atomic memory operations */
        if ((w & 0x3ffffc00u) == 0x38bfc000u) {
            *d = (Dec){.raw = w, .k = K_MEM, .mk = M_ORDERED, .rn = (uint8_t)rn, .size = (uint8_t)(1 << size), .wr = gbit(rt)};
            return;
        }
        if (simd || bits(w, 25, 25) || (bits(w, 15, 15) && bits(w, 14, 12))) return;
        *d = (Dec){.raw = w, .k = K_MEM, .mk = M_LSE, .rn = (uint8_t)rn, .store = 1, .size = (uint8_t)(1 << size), .wr = gbit(rt)};
        return;
    }
    const uint32_t opc = bits(w, 23, 22), low = bits(w, 11, 10);
    const int uimm = (int)bits(w, 24, 24), reg = !uimm && bits(w, 21, 21);
    if ((reg && low != 2) || bits(w, 25, 25)) return;
    uint32_t scale = size;
    if (simd) {
        if (opc >= 2) { if (size) return; scale = 4; }
        if (!uimm && !reg && low == 2) return;
    } else if (opc == 3 && size > 1) return;
    const int prfm = !simd && opc == 2 && size == 3;
    if (reg && !(bits(w, 15, 13) & 2)) return;
    if (prfm) {
        if (uimm || reg || !low) d->k = K_NOP;
        return;
    }
    d->k = K_MEM;
    d->mk = M_ONE;
    d->store = simd ? !(opc & 1) : !opc;
    d->size = (uint8_t)(1 << scale);
    d->wr = d->store || simd ? 0 : gbit(rt);
    if (uimm) d->off = (int32_t)(bits(w, 21, 10) << scale);
    else if (reg) d->regoff = 1;
    else {
        const int32_t off = (int32_t)sx(bits(w, 20, 12), 9);
        d->off = low == 1 ? 0 : off;
        d->wb = low == 1 || low == 3;
        d->wbimm = off;
    }
}

static void dec_system(Dec *d, uint32_t w) {
    const uint32_t l = bits(w, 21, 21), op0 = bits(w, 20, 19), op1 = bits(w, 18, 16), crn = bits(w, 15, 12), crm = bits(w, 11, 8),
                   op2 = bits(w, 7, 5), rt = bits(w, 4, 0);
    if (op0 == 0) {
        if (l || op1 != 3 || rt != 31) return;
        if (crn == 2) d->k = K_NOP; /* hints, BTI and the PAC hints: no pointer authentication here */
        if (crn != 3) return;
        if (op2 == 2) d->k = K_CLREX;
        if (op2 == 4 || op2 == 5) { d->k = K_ALU; d->raw = 0xd5033bbfu; } /* dmb ish */
        if (op2 == 6) d->k = K_ISB;
        return;
    }
    if (op0 == 1) {
        if (l || op1 != 3 || crn != 7 || op2 != 1) return;
        if (crm == 4 || crm == 10 || crm == 11 || crm == 14) {
            d->k = K_MEM;
            d->mk = crm == 4 ? M_ZVA : M_PROBE;
            d->store = crm == 4;
            d->size = 1;
            d->rn = (uint8_t)rt; /* 31 is XZR: address 0 faults in kwemu */
            if (rt == 31) d->k = K_UNSUP;
        }
        return; /* IC IVAU: kwemu tells every CPU */
    }
    switch (op0 << 14 | op1 << 11 | crn << 7 | crm << 3 | op2) {
#define SYSREG(a, b, c, e, g) ((a) << 14 | (b) << 11 | (c) << 7 | (e) << 3 | (g))
    case SYSREG(3, 3, 13, 0, 2): d->k = l ? K_MRS_TP : K_MSR_TP; d->wr = l ? gbit(rt) : 0; return;
    case SYSREG(3, 3, 4, 2, 0): d->k = K_ALU; d->f = l ? RD_W : RD_R; break;
    case SYSREG(3, 3, 4, 4, 0):
    case SYSREG(3, 3, 4, 4, 1):
        if (l) { d->k = K_ALU; d->f = RD_W; }
        else d->k = op2 ? K_MSR_FPSR : K_MSR_FPCR;
        break;
    case SYSREG(3, 3, 13, 0, 3): if (l) { d->k = K_CONST; d->value = 0; } break;
    case SYSREG(3, 3, 0, 0, 7): if (l) { d->k = K_CONST; d->value = 4; } break;
    case SYSREG(3, 3, 0, 0, 1): if (l) { d->k = K_CONST; d->value = 0x8444c004u; } break;
    case SYSREG(3, 3, 14, 0, 0): if (l) { d->k = K_CONST; d->value = 1000000000u; } break;
    default: return; /* the virtual counter counts retired instructions: kwemu's */
    }
    if (l && d->k != K_UNSUP) d->wr = gbit(rt);
}

static Dec decode(uint32_t w, uint64_t pc) {
    Dec d = {.raw = w};
    const uint32_t op0 = bits(w, 28, 25), rd = bits(w, 4, 0);
    int f;
    switch (op0) {
    case 8: case 9:
        if (bits(w, 25, 24) == 0) {
            uint64_t imm = (uint64_t)sx((uint64_t)bits(w, 23, 5) << 2 | bits(w, 30, 29), 21);
            d.k = K_CONST;
            d.value = w >> 31 ? (pc & ~4095ull) + (imm << 12) : pc + imm;
            d.wr = gbit(rd);
            return d;
        } /* fall through */
    case 5: case 13:
        if ((f = dp_flags(w)) < 0) return d;
        d.k = K_ALU;
        d.f = (uint8_t)f;
        if (f & RD_W) d.wr = rd == 31 ? (f & RD_SP ? 1u << 31 : 0) : 1u << rd;
        return d;
    case 7: case 15:
        if ((f = simd_flags(w)) < 0) return d;
        d.k = K_ALU;
        d.f = (uint8_t)f;
        if (f & RD_W) d.wr = gbit(rd);
        return d;
    case 4: case 6: case 12: case 14: dec_ldst(&d, w, pc); return d;
    case 10: case 11: break;
    default: return d;
    }
    if ((w & 0x7c000000u) == 0x14000000u) {
        d.k = w >> 31 ? K_BL : K_B;
        d.value = pc + (uint64_t)sx((uint64_t)bits(w, 25, 0) << 2, 28);
    } else if ((w & 0x7e000000u) == 0x34000000u) {
        d.k = K_CBZ;
        d.value = pc + (uint64_t)sx((uint64_t)bits(w, 23, 5) << 2, 21);
    } else if ((w & 0x7e000000u) == 0x36000000u) {
        d.k = K_TBZ;
        d.value = pc + (uint64_t)sx((uint64_t)bits(w, 18, 5) << 2, 16);
    } else if ((w & 0xff000010u) == 0x54000000u) {
        d.k = K_BCOND;
        d.value = pc + (uint64_t)sx((uint64_t)bits(w, 23, 5) << 2, 21);
    } else if ((w & 0xff9ffc1fu) == 0xd61f0000u && bits(w, 22, 21) != 3) {
        d.k = (uint8_t)(K_BR + bits(w, 22, 21));
        d.rn = (uint8_t)bits(w, 9, 5);
    } else if ((w & 0xffe0001fu) == 0xd4000001u)
        d.k = K_SVC;
    else if ((w & 0xffc00000u) == 0xd5000000u)
        dec_system(&d, w);
    return d;
}

/* ---- translator ---------------------------------------------------------------------------------- */
enum { S_MISS, S_EXIT, S_LINK, S_CELL, S_BUDGET, S_IND, S_DONE };
typedef struct {
    uint8_t kind, write, cluster, mova, span;
    uint8_t ncl;      /* length of the non-clustered trace */
    uint32_t *site, *resume, *after;
    uint64_t pc;
    uint32_t pend, code, cell;
    Dec d; /* the store, for its copy on the page-crossing path */
} Stub;

/* Checked addresses base + lo .. base + hi; the base register has since moved by adj. */
typedef struct { int on, base, write, adj, lo, hi; } Range;

typedef struct {
    Sfi *s;
    SfiPage *pg;
    uint64_t pc0;
    int n, nc, pend, nstubs;
    Range cl;            /* x30 is the host address of base + lo, checked up to hi */
    Range kept[NKEPT];   /* ... and so are these words of the frame */
    uint32_t next_kept;
    Dec d[MAX_TRACE + 1];
    uint8_t label[MAX_TRACE + 1];
    Stub st[6 * MAX_TRACE];
} Tr;

static Stub *stub(Tr *t, int kind, uint32_t *site) {
    Stub *q = &t->st[t->nstubs++];
    *q = (Stub){.kind = (uint8_t)kind, .site = site};
    return q;
}

static void charge(Tr *t, int extra) {
    if (t->pend + extra) e_addi(t->s, JL, JL, -(t->pend + extra));
    t->pend = 0;
}

/* Host register holding guest register g (`sp`: 31 is SP, else XZR), loaded into `tmp` if need be. */
static int use(Sfi *s, uint32_t g, int sp, int tmp) {
    if (g == 31 && !sp) return ZR;
    if (gmap[g] >= 0) return gmap[g];
    e_ldr(s, tmp, SP_, 8 * g);
    return tmp;
}
static int def(uint32_t g, int sp, int tmp) {
    if (g == 31 && !sp) return ZR;
    return gmap[g] >= 0 ? gmap[g] : tmp;
}
static void done(Sfi *s, uint32_t g, int sp, int h) {
    if ((g != 31 || sp) && gmap[g] < 0) e_str(s, h, SP_, 8 * g);
}

/* Guest registers that live in the frame may still be in x16 or x17: s->hold[] names them (+1).
 * Every user of those two registers clears or updates it; code that others enter starts without. */
static void forget(Sfi *s) { s->hold[0] = s->hold[1] = 0; }
static int held(const Sfi *s, uint32_t g) { return s->hold[0] == g + 1 ? T0 : s->hold[1] == g + 1 ? T1 : -1; }
static void holds(Sfi *s, int h, uint32_t g) {
    if (s->hold[h == T0] == g + 1) s->hold[h == T0] = 0;
    s->hold[h == T1] = g + 1;
    s->fresh = h;
}
/* Where a new value of guest register g goes: the one of x16 and x17 that is older. */
static int dest(Sfi *s, uint32_t g, int sp) {
    if ((g == 31 && !sp) || gmap[g] >= 0) return def(g, sp, 0);
    int h = held(s, g);
    if (h < 0) h = s->fresh == T0 ? T1 : T0;
    holds(s, h, g);
    return h;
}

static void emit_alu(Sfi *s, const Dec *d) {
    uint32_t w = d->raw;
    const uint32_t f = d->f, rd = bits(w, 4, 0);
    static const uint8_t at[4] = {5, 16, 10, 0};
    static const uint32_t reads[4] = {RN_R, RM_R, RA_R, RD_R};
    int in[4], busy = 0;
    for (int i = 0; i < 4; i++) { /* operands that are in a register already */
        const uint32_t g = bits(d->raw, at[i] + 4u, at[i]);
        if (!(f & reads[i])) continue;
        in[i] = (g == 31 && !(i == 0 && f & RN_SP)) ? ZR : gmap[g] >= 0 ? gmap[g] : held(s, g);
        if (in[i] >= 0) busy |= in[i] == T0 ? 1 : in[i] == T1 ? 2 : 0;
    }
    for (int i = 0; i < 4; i++) {
        if (!(f & reads[i])) continue;
        const uint32_t g = bits(d->raw, at[i] + 4u, at[i]);
        if (in[i] < 0 && (in[i] = held(s, g)) < 0) {
            in[i] = !(busy & 1) && (busy & 2 || s->fresh != T0) ? T0 : !(busy & 2) ? T1 : !(busy & 1) ? T0 : T2;
            busy |= in[i] == T0 ? 1 : in[i] == T1 ? 2 : 0;
            e_ldr(s, in[i], SP_, 8 * g);
            if (in[i] != T2) holds(s, in[i], g);
        }
        w = (w & ~(31u << at[i])) | (uint32_t)in[i] << at[i];
    }
    int hd = 0;
    if (f & RD_R) hd = in[3];
    else if (f & RD_W) hd = dest(s, rd, f & RD_SP);
    if (f & (RD_R | RD_W)) w = (w & ~31u) | (uint32_t)hd;
    E(s, w);
    if (f & RD_W) done(s, rd, f & RD_SP, hd);
}

/* A load or store of one register: at [x27, w30, uxtw], or at x30 + delta. */
static void one(Sfi *s, uint32_t w, int host, int delta) {
    const uint32_t simd = bits(w, 26, 26), opc = bits(w, 23, 22), scale = simd && opc >= 2 ? 4 : bits(w, 31, 30);
    const uint32_t k = w & 0xC4C0001Fu;
    if (!host) E(s, k | 0x38204800u | (uint32_t)T2 << 16 | (uint32_t)MEM << 5);
    else if (delta >= 0 && !(delta & ((1 << scale) - 1)))
        E(s, k | 0x39000000u | (uint32_t)(delta >> scale) << 10 | (uint32_t)T2 << 5);
    else E(s, k | 0x38000000u | ((uint32_t)delta & 511) << 12 | (uint32_t)T2 << 5);
}
static void one_gpr(Sfi *s, uint32_t w, int store, int host, int delta, int tmp) {
    const uint32_t rt = bits(w, 4, 0);
    if (bits(w, 26, 26)) { one(s, w, host, delta); return; }
    int h = store ? use(s, rt, 0, tmp) : def(rt, 0, tmp);
    one(s, (w & ~31u) | (uint32_t)h, host, delta);
    if (!store) done(s, rt, 0, h);
}

/* The access itself. x30 is the linear address (host = 0) or a host address inside the sandbox. */
static void emit_access(Sfi *s, const Dec *d, int host, int delta) {
    uint32_t w = d->raw;
    const uint32_t rt = bits(w, 4, 0), rt2 = bits(w, 14, 10), rs = bits(w, 20, 16);
    if (d->mk == M_ONE) { one_gpr(s, w, d->store, host, delta, T0); return; }
    if (!host) e_addx(s, T2, MEM, T2, 2, 0);
    switch (d->mk) {
    case M_PAIR: {
        const int simd = (int)bits(w, 26, 26), size = d->size / 2;
        if (delta & (size - 1) || delta / size > 63) { /* not encodable as a pair */
            const uint32_t opc = bits(w, 31, 30);
            uint32_t k = simd ? (opc == 0 ? 0xBC000000u : opc == 1 ? 0xFC000000u : 0x3C800000u) : opc == 2 ? 0xF8000000u : 0xB8000000u;
            if (!d->store) k |= !simd && opc == 1 ? 0x00800000u : 0x00400000u;
            one_gpr(s, k | rt, d->store, 1, delta, T0);
            one_gpr(s, k | rt2, d->store, 1, delta + size, T0);
            return;
        }
        int a = (int)rt, b = (int)rt2;
        if (!simd) {
            a = d->store ? use(s, rt, 0, T0) : def(rt, 0, T0);
            b = d->store ? use(s, rt2, 0, T1) : def(rt2, 0, T1);
        }
        E(s, (w & 0xC4400000u) | 0x29000000u | (uint32_t)(delta / size) << 15 | (uint32_t)b << 10 | (uint32_t)T2 << 5 | (uint32_t)a);
        if (!simd && !d->store) { done(s, rt, 0, a); done(s, rt2, 0, b); }
        return;
    }
    case M_STRUCT:
        if (delta) e_addi(s, T0, T2, delta);
        E(s, (w & ~(1u << 23 | 31u << 16 | 31u << 5)) | (uint32_t)(delta ? T0 : T2) << 5);
        return;
    case M_ORDERED: {
        int h = d->store ? use(s, rt, 0, T0) : def(rt, 0, T0);
        E(s, (w & ~(31u << 5 | 31u)) | (uint32_t)T2 << 5 | (uint32_t)h);
        if (!d->store) done(s, rt, 0, h);
        return;
    }
    case M_LSE: {
        int a = use(s, rs, 0, T0), h = def(rt, 0, T1);
        E(s, (w & ~(31u << 16 | 31u << 5 | 31u)) | (uint32_t)a << 16 | (uint32_t)T2 << 5 | (uint32_t)h);
        done(s, rt, 0, h);
        return;
    }
    case M_CAS: {
        int a = use(s, rs, 0, T0), h = use(s, rt, 0, T1);
        E(s, (w & ~(31u << 16 | 31u << 5 | 31u)) | (uint32_t)a << 16 | (uint32_t)T2 << 5 | (uint32_t)h);
        done(s, rs, 0, a);
        return;
    }
    case M_ZVA:
        for (uint32_t i = 0; i < 64; i += 16) e_stp(s, ZR, ZR, T2, i);
        return;
    default: return;
    }
}

static void writeback(Sfi *s, const Dec *d) {
    if (!d->wb) return;
    int h = use(s, d->rn, 1, T0);
    if (d->wb == 1) e_addi(s, h, h, d->wbimm);
    else e_add(s, h, h, use(s, bits(d->raw, 20, 16), 0, T1), 0);
    done(s, d->rn, 1, h);
}

/* Does the translation of d leave x30 alone? */
static int keeps_t2(const Dec *d, uint64_t pc) {
    switch (d->k) {
    case K_NOP: case K_CONST: case K_MRS_TP: case K_MSR_TP: case K_MSR_FPCR: case K_MSR_FPSR: case K_CLREX: return 1;
    case K_ALU: return !(d->f & RA_R) || bits(d->raw, 14, 10) == 31 || gmap[bits(d->raw, 14, 10)] >= 0;
    case K_BCOND: case K_CBZ: case K_TBZ: return d->value > pc;
    default: return 0;
    }
}

static void reset(Tr *t) {
    t->cl.on = 0;
    for (int k = 0; k < NKEPT; k++) t->kept[k].on = 0;
}

/* Does d add a constant to its own register g, and nothing else? */
static int moves(const Dec *d, uint32_t g, int *by) {
    const uint32_t w = d->raw;
    if (d->k != K_ALU || (w & 0xbf800000u) != 0x91000000u || bits(w, 4, 0) != g || bits(w, 9, 5) != g) return 0;
    *by = (int)(bits(w, 21, 10) << (bits(w, 22, 22) ? 12 : 0));
    if (bits(w, 30, 30)) *by = -*by;
    return *by > -65536 && *by < 65536;
}

/* Instruction d is translated: what it does to the checked addresses. */
static void track(Tr *t, const Dec *d, int keeps_x30) {
    if (!keeps_x30) t->cl.on = 0;
    for (int k = -1; k < NKEPT; k++) {
        Range *g = k < 0 ? &t->cl : &t->kept[k];
        int by = 0;
        if (!g->on) continue;
        if (moves(d, (uint32_t)g->base, &by)) g->adj += by;
        else if (d->wr >> g->base & 1) g->on = 0;
        else if (d->k == K_MEM && d->wb && d->rn == g->base) {
            if (d->wb == 2) g->on = 0;
            g->adj += d->wbimm;
        }
        if (g->adj < -65536 || g->adj > 65536) g->on = 0;
    }
}

static int covers(const Range *g, const Dec *d) {
    const int lo = g->adj + d->off;
    return g->on && d->rn == g->base && (!d->store || g->write) && lo >= g->lo && lo + d->size <= g->hi;
}

static void emit_mem(Tr *t, int i) {
    Sfi *s = t->s;
    const Dec *d = &t->d[i];
    const uint64_t pc = t->pc0 + 4ull * (uint32_t)i;
    const int clusterable = d->mk <= M_STRUCT && !d->lit && !d->regoff;
    const uint32_t gb = 1u << d->rn, rt = bits(d->raw, 4, 0);
    const int loaded = !d->store && d->mk == M_ONE && !bits(d->raw, 26, 26) && rt != 31 && gmap[rt] < 0; /* into x16 */

    if (clusterable) { /* checked together with an earlier access? */
        int hit = covers(&t->cl, d);
        for (int k = 0; k < NKEPT && !hit; k++)
            if (covers(&t->kept[k], d)) {
                e_ldr(s, T2, SP_, F(kept) + 8 * (uint32_t)k);
                t->cl = t->kept[k];
                hit = 1;
            }
        if (hit) {
            if (!d->store) writeback(s, d); /* a load into its base wins over the writeback */
            emit_access(s, d, 1, t->cl.adj + d->off - t->cl.lo);
            if (d->store) writeback(s, d);
            if (d->wb || d->mk != M_ONE || (!bits(d->raw, 26, 26) && rt != 31 && gmap[rt] < 0)) forget(s);
            if (loaded) holds(s, T0, rt);
            return;
        }
    }
    t->cl.on = 0;

    /* Take in the following accesses off the same base: those that still find x30, and in a
     * smaller range those that need the address kept in the frame. */
    int lo = d->off, hi = d->off + d->size, last = i, far = 0;
    if (clusterable && !t->nc && d->wb != 2 && !(d->wr & gb)) {
        int adj = d->wb == 1 ? d->wbimm : 0, near = 1;
        for (int k = i + 1; k < t->n && !t->label[k]; k++) {
            const Dec *e = &t->d[k];
            int by = 0;
            if (moves(e, d->rn, &by)) { adj += by; continue; }
            if (e->k != K_MEM) {
                if (e->wr & gb) break;
                near &= keeps_t2(e, t->pc0 + 4ull * (uint32_t)k);
                continue;
            }
            if (e->rn == d->rn && e->mk <= M_STRUCT && !e->lit && !e->regoff && (!e->store || d->store)) {
                int a = adj + e->off, b = a + e->size, l = a < lo ? a : lo, h = b > hi ? b : hi;
                if (h - l <= (near ? MAX_SPAN : FAR_SPAN)) {
                    lo = l;
                    hi = h;
                    if (near) last = k;
                    else far = 1;
                } else near = 0;
            } else near = 0;
            if (e->wr & gb || (e->wb == 2 && e->rn == d->rn)) break;
            if (e->wb && e->rn == d->rn) adj += e->wbimm;
        }
    }
    const int cluster = last > i || far, aligned = d->mk >= M_ORDERED;
    uint32_t slot = 0;
    if (far) {
        while (slot < NKEPT && t->kept[slot].on && t->kept[slot].base != d->rn) slot++;
        if (slot == NKEPT) slot = t->next_kept++ % NKEPT;
    }
    int a;
    if (d->lit) e_imm(s, a = T0, d->value);
    else {
        if ((a = held(s, d->rn)) < 0) a = use(s, d->rn, 1, T0);
        else if (a == T1) e_mov(s, a = T0, T1);
        if (d->regoff) {
            int m = use(s, bits(d->raw, 20, 16), 0, T1);
            uint32_t scale = bits(d->raw, 26, 26) && bits(d->raw, 23, 23) ? 4 : bits(d->raw, 31, 30);
            e_addx(s, T0, a, m, (int)bits(d->raw, 15, 13), bits(d->raw, 12, 12) ? (int)scale : 0);
            a = T0;
        } else if (lo) {
            e_addi(s, T0, a, lo);
            a = T0;
        } else if (d->mk == M_ZVA) {
            E(s, 0x92400000u | 58u << 16 | 57u << 10 | (uint32_t)a << 5 | T0);
            a = T0;
        }
    }
    forget(s);
    if (aligned && d->size > 1) {
        E(s, 0x92400000u | (uint32_t)(__builtin_ctz(d->size) - 1) << 10 | (uint32_t)a << 5 | T1);
        Stub *q = stub(t, S_EXIT, e_cbnz(s, T1));
        q->pc = pc;
        q->pend = (uint32_t)t->pend;
        q->code = RC_STOP | RC_TRAPPED;
    }
    const int span = aligned ? 1 : hi - lo;
    e_ubfx(s, T1, a, 12, TLB_BITS);
    e_add(s, T1, TLB, T1, 4);
    if (d->store) E(s, 0x91000000u | 1u << 22 | (TLB_W - TLB_R) >> 12 << 10 | T1 << 5 | T1);
    e_ldp(s, T1, T2, T1, 0);
    e_add(s, T2, T2, a, 0);
    if (span > 1) e_addi(s, T0, a, span - 1);
    e_eor(s, T1, T1, span > 1 ? T0 : a, 12);
    Stub *q = stub(t, S_MISS, e_cbnz(s, T1));
    q->mova = span == 1 && a != T0 ? (uint8_t)a : 255;
    q->write = d->store;
    q->cluster = (uint8_t)cluster;
    q->span = (uint8_t)span;
    q->pc = pc;
    q->pend = (uint32_t)t->pend;
    q->d = *d;
    q->ncl = (uint8_t)(last - i + 1);
    q->resume = s->cp;
    if (d->mk == M_PROBE) return;
    if (cluster) e_addx(s, T2, MEM, T2, 2, 0);
    if (far) e_str(s, T2, SP_, F(kept) + 8 * slot);
    if (!d->store) writeback(s, d); /* a load into its base wins over the writeback */
    emit_access(s, d, cluster, cluster ? d->off - lo : 0);
    q->after = s->cp;
    if (d->store) writeback(s, d);
    if (loaded) holds(s, T0, rt);
    if (cluster) t->cl = (Range){1, d->rn, d->store, 0, lo, hi}; /* track() sees to the rest */
    if (far) t->kept[slot] = t->cl;
}

static uint32_t *entry_of(Sfi *s, uint32_t e) { return s->code + (e >> 1); }

/* Where a direct branch goes: code in this page that exists, or a stub that finds it. `site` is
 * the branch; its offset is still open. */
static void link_site(Tr *t, uint32_t *site, uint64_t target) {
    Sfi *s = t->s;
    if (target >> 12 == t->pc0 >> 12) {
        uint32_t e = t->pg->entry[(target & 4095) >> 2];
        if (e && set_branch(site, entry_of(s, e))) return;
        stub(t, S_LINK, site)->pc = target;
    } else stub(t, S_CELL, site)->pc = target;
}

static void budget_check(Tr *t, uint64_t pc) {
    Stub *q = stub(t, S_BUDGET, e_tbnz63(t->s, JL));
    q->pc = pc;
    q->resume = t->s->cp;
}

/* Jump to another page through a cell that a TLB flush resets. */
static void cell_jump(Tr *t, uint64_t target, int call) {
    Sfi *s = t->s;
    const uint32_t c = s->ncells++, off = F(cell) + 8 * c;
    if (off >> 15) {
        E(s, 0x91000000u | 1u << 22 | (off >> 15 << 3) << 10 | (uint32_t)SP_ << 5 | T1);
        e_ldr(s, T1, T1, off & 32767);
    } else e_ldr(s, T1, SP_, off);
    if (call) e_blr(s, T1);
    else e_br(s, T1);
    Stub *q = stub(t, S_CELL, NULL);
    q->pc = target;
    q->cell = c + 1;
}

static void set_link(Sfi *s, uint64_t ret) {
    int h = def(30, 0, T0);
    e_imm(s, h, ret);
    done(s, 30, 0, h);
}

static void emit_indirect(Tr *t, const Dec *d, uint64_t pc) {
    Sfi *s = t->s;
    charge(t, 1);
    budget_check(t, pc);
    int a = use(s, d->rn, 0, T0);
    if (d->k == K_BLR) {
        if (d->rn == 30 && a != T0) { e_mov(s, T0, a); a = T0; }
        int h = def(30, 0, T1);
        e_imm(s, h, pc + 4);
        done(s, 30, 0, h);
    }
    e_ubfx(s, T1, a, 2, JC_BITS);
    e_addx(s, T1, SP_, T1, 3, 4);
    /* The target goes to x30 for a return and to x17 for a call or jump: the CPU takes any branch
     * through x30 for a return, and would lose count of its return addresses. */
    const int tag = d->k == K_RET ? T1 : T2, to = d->k == K_RET ? T2 : T1;
    e_ldp(s, tag, to, T1, F(jc));
    e_eor(s, tag, tag, a, 0);
    Stub *q = stub(t, S_IND, e_cbnz(s, tag));
    q->mova = (uint8_t)a;
    q->resume = s->cp;
    if (d->k == K_BLR) e_blr(s, to);
    else if (d->k == K_RET) e_ret(s, to);
    else e_br(s, to);
}

static void emit_one(Tr *t, int i) {
    Sfi *s = t->s;
    const Dec *d = &t->d[i];
    const uint64_t pc = t->pc0 + 4ull * (uint32_t)i;
    const uint32_t rd = bits(d->raw, 4, 0);
    int h;
    switch (d->k) {
    case K_NOP: t->pend++; return;
    case K_ALU: emit_alu(s, d); t->pend++; return;
    case K_CONST:
        if (rd != 31) {
            h = dest(s, rd, 0);
            e_imm(s, h, d->value);
            done(s, rd, 0, h);
        }
        t->pend++;
        return;
    case K_MEM: emit_mem(t, i); t->pend++; return;
    case K_EMU:
        e_bl(s, s->st_emu);
        E(s, d->raw);
        E(s, (uint32_t)pc);
        E(s, (uint32_t)(pc >> 32) | (uint32_t)t->pend << 16);
        t->pend++;
        return;
    case K_MRS_TP:
        if (rd != 31) {
            h = def(rd, 0, T0);
            e_ldr(s, h, SP_, F(tp));
            done(s, rd, 0, h);
        }
        t->pend++;
        return;
    case K_MSR_TP: e_str(s, use(s, rd, 0, T0), SP_, F(tp)); t->pend++; return;
    case K_MSR_FPCR:
        h = use(s, rd, 0, T0);
        E(s, 0x12000000u | 10u << 16 | 4u << 10 | (uint32_t)h << 5 | T0); /* and w16, wh, #0x07c00000 */
        E(s, 0xd51b4400u | T0);
        t->pend++;
        return;
    case K_MSR_FPSR:
        h = use(s, rd, 0, T0);
        e_imm(s, T1, FPSR_GUEST);
        E(s, 0x8A000000u | T1 << 16 | (uint32_t)h << 5 | T0);
        E(s, 0xd51b4420u | T0);
        t->pend++;
        return;
    case K_CLREX:
        e_imm(s, T0, NO_RESV);
        e_str(s, T0, SP_, F(resv));
        t->pend++;
        return;
    case K_ISB: { /* another CPU may have changed code */
        charge(t, 1);
        e_ldr(s, T0, SP_, F(epochp));
        e_ldr(s, T0, T0, 0);
        e_ldr(s, T1, SP_, F(epoch));
        e_eor(s, T0, T0, T1, 0);
        Stub *q = stub(t, S_EXIT, e_cbnz(s, T0));
        q->pc = pc + 4;
        q->code = RC_STOP;
        return;
    }
    case K_BCOND: case K_CBZ: case K_TBZ: {
        charge(t, 1);
        if (d->value <= pc) budget_check(t, pc);
        uint32_t w = d->raw & (d->k == K_TBZ ? 0xfff80000u : 0xff000000u);
        if (d->k == K_BCOND) h = (int)(d->raw & 15);
        else if ((h = held(s, rd)) < 0 && (h = use(s, rd, 0, T0)) == T0) holds(s, T0, rd);
        E(s, w | (uint32_t)h);
        link_site(t, s->cp - 1, d->value);
        return;
    }
    case K_B:
        charge(t, 1);
        if (d->value <= pc) budget_check(t, pc);
        if (d->value >> 12 == pc >> 12) {
            E(s, 0x14000000u);
            link_site(t, s->cp - 1, d->value);
        } else cell_jump(t, d->value, 0);
        return;
    case K_BL:
        charge(t, 1);
        if (d->value <= pc) budget_check(t, pc);
        set_link(s, pc + 4);
        if (d->value >> 12 == pc >> 12) {
            E(s, 0x94000000u);
            link_site(t, s->cp - 1, d->value);
        } else cell_jump(t, d->value, 1);
        return;
    case K_BR: case K_BLR: case K_RET: emit_indirect(t, d, pc); return;
    case K_SVC:
        charge(t, 1);
        e_imm(s, T0, pc + 4);
        e_imm(s, T1, RC_SYSCALL);
        e_b(s, s->st_exit);
        return;
    default:
        charge(t, 0);
        e_imm(s, T0, pc);
        e_imm(s, T1, RC_STOP | RC_TRAPPED);
        e_b(s, s->st_exit);
    }
}

static void emit_stubs(Tr *t) {
    Sfi *s = t->s;
    const int count = t->nstubs;
    for (int i = 0; i < 2 * count; i++) { /* first those of tbz and tbnz, which reach only 32 KiB */
        Stub *q = &t->st[i % count];
        if ((q->site && (*q->site & 0x7e000000u) == 0x36000000u) != (i < count) || (i >= count && q->kind == S_DONE)) continue;
        if (q->site) here(s, q->site);
        switch (q->kind) {
        case S_MISS: {
            if (q->mova != 255) e_mov(s, T0, q->mova);
            if (q->cluster) { /* across two pages? one by one then, without a detour through C */
                e_addi(s, T1, T0, -(q->span - 1));
                e_eor(s, T1, T1, T0, 0);
                e_ubfx(s, T1, T1, 12, 52);
                uint32_t *same = e_cbz(s, T1);
                if (q->pend) e_addi(s, JL, JL, -(int64_t)q->pend);
                e_bl(s, s->st_ncl);
                E(s, (uint32_t)q->pc);
                E(s, (uint32_t)(q->pc >> 32) | (uint32_t)q->ncl << 16);
                here(s, same);
            }
            uint32_t *at = s->cp;
            e_bl(s, s->st_miss);
            /* span - 1, write, cluster, store body follows | pc | pc, length | pending | resume */
            const int body = q->write && !q->cluster && q->span > 1;
            E(s, (uint32_t)(q->span - 1) | (uint32_t)q->write << 8 | (uint32_t)q->cluster << 9 | q->pend << 16);
            E(s, (uint32_t)q->pc);
            E(s, (uint32_t)(q->pc >> 32) | (uint32_t)q->ncl << 16);
            E(s, (uint32_t)(q->resume - at));
            if (body) { /* a store across two pages: into kwemu's bounce buffer, then copied out */
                emit_access(s, &q->d, 0, 0);
                e_bl(s, s->st_split);
                e_b(s, q->after);
            }
            break;
        }
        case S_EXIT:
            if (q->pend) e_addi(s, JL, JL, -(int64_t)q->pend);
            e_imm(s, T0, q->pc);
            e_imm(s, T1, q->code);
            e_b(s, s->st_exit);
            break;
        case S_LINK: {
            uint32_t *at = s->cp;
            e_bl(s, s->st_link);
            E(s, (uint32_t)q->pc);
            E(s, (uint32_t)(q->pc >> 32));
            E(s, (uint32_t)(at - q->site));
            break;
        }
        case S_CELL: {
            uint32_t c = q->cell;
            if (!c) { /* taken side of a conditional branch, or a call */
                int n = t->nstubs;
                cell_jump(t, q->pc, 0);
                t->nstubs = n;
                c = s->ncells;
            }
            s->cell_stub[c - 1] = (uint32_t)(s->cp - s->code);
            s->f->cell[c - 1] = (uint64_t)(uintptr_t)s->cp;
            e_bl(s, s->st_cell);
            E(s, (uint32_t)q->pc);
            E(s, (uint32_t)(q->pc >> 32));
            E(s, c - 1);
            break;
        }
        case S_BUDGET:
            e_bl(s, s->st_budget);
            E(s, (uint32_t)q->pc);
            E(s, (uint32_t)(q->pc >> 32));
            e_b(s, q->resume);
            break;
        case S_IND:
            e_mov(s, T0, q->mova);
            e_bl(s, s->st_ind);
            e_mov(s, T1, T2);
            e_b(s, q->resume);
            break;
        default: break;
        }
        q->kind = S_DONE;
    }
    t->nstubs = 0;
}

static uint32_t fetch(Sfi *s, SfiPage *pg, uint32_t i) {
    if (!(pg->used >> (i >> 4) & 1)) {
        memcpy(&pg->copy[i & ~15u], s->mem + ((uint64_t)pg->lin << 12) + (i & ~15u) * 4, 64);
        pg->used |= 1ull << (i >> 4);
    }
    return pg->copy[i];
}

static void note_unsupported(Sfi *s, uint32_t w) {
    for (int i = 0; i < 64; i++) {
        if (s->unsup_n[i] && s->unsup[i] != w) continue;
        s->unsup[i] = w;
        s->unsup_n[i]++;
        return;
    }
}

/* ---- the verifier -------------------------------------------------------------------------------- */
/* Checks code before it can run, word by word and without asking the translator what it meant:
 *
 *   - a load or store goes to [x27, wN, uxtw], or to a small offset from x30 (or x16 made from
 *     x30) while that holds x27 + a 32-bit value, or to the frame, where only guest registers and
 *     such addresses can be stored, each in its own place, or it reads an entry of the TLB or of
 *     the jump cache at a masked index;
 *   - nothing writes x18, x27 (memory), x28 (TLB) or sp; x29 only counts;
 *   - branches stay in the code region; indirect ones take their target from the jump cache or a
 *     cell, which only C code writes;
 *   - no system call, no exception, and of the system registers only NZCV, FPCR and FPSR.
 *
 * So whatever the guest's code is and whatever it computes, its accesses end up in the 4 GiB of
 * linear memory or in the 64 KiB after it, which the host keeps reserved and unmapped. */
enum { V_NONE, V_JC_INDEX, V_TLB_INDEX, V_TLB, V_JUMPS, V_CELLS, V_CODE, V_HOST, V_FRAMEPTR };
typedef struct { uint8_t t0, t1, t2; uint32_t cells; } Vs; /* what x16, x17 and x30 hold */

static int v_kill(Vs *v, uint32_t r) { /* register r gets a value that means nothing */
    if (r == 16) v->t0 = V_NONE;
    if (r == 17) v->t1 = V_NONE;
    if (r == 30) v->t2 = V_NONE;
    return r != 18 && r != 27 && r != 28 && r != 29;
}

static int v_word(Vs *v, uint32_t w) {
    const uint32_t rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16), ra = bits(w, 14, 10), op = bits(w, 28, 25);
    const uint32_t tlbw = 0x91000000u | 1u << 22 | (TLB_W - TLB_R) >> 12 << 10 | 17u << 5 | 17;
    if (op == 8 || op == 9) { /* arithmetic with an immediate, moves, bit fields */
        const uint32_t k = bits(w, 28, 23);
        if (k == 0x23) return 0;
        if (k == 0x22 && rd == 29) return w >> 22 == 0xD1000000u >> 22 && rn == 29; /* sub x29, x29, #n */
        if ((k == 0x22 && !bits(w, 29, 29)) || (k == 0x24 && bits(w, 30, 29) != 3)) {
            if (rd == 31) return 0; /* sp */
        }
        if (w == tlbw && v->t1 == V_TLB) return 1;
        if ((w & 0xffc003ffu) == (0x91000000u | 30u << 5 | 16) && v->t2 == V_HOST) { v->t0 = V_HOST; return 1; } /* add x16, x30, #n */
        if ((w & 0xffc003ffu) == (0x91400000u | 31u << 5 | 17)) { /* add x17, sp, #n, lsl 12: the cells beyond ldr's reach */
            v->t1 = V_CELLS;
            v->cells = bits(w, 21, 10) << 12;
            return 1;
        }
        const int index = (w & 0xfffffc1fu) == (0xD3400000u | 12u << 16 | (12 + TLB_BITS - 1) << 10 | 17) ? V_TLB_INDEX
                          : (w & 0xfffffc1fu) == (0xD3400000u | 2u << 16 | (2 + JC_BITS - 1) << 10 | 17)   ? V_JC_INDEX : V_NONE;
        if (!v_kill(v, rd)) return 0;
        if (index) v->t1 = (uint8_t)index;
        return 1;
    }
    if ((op & 7) == 5) { /* arithmetic with registers */
        if (w == (0x8B200000u | 30u << 16 | 2u << 13 | 27u << 5 | 30)) { v->t2 = V_HOST; return 1; } /* add x30, x27, w30, uxtw */
        if (w == (0x8B000000u | 17u << 16 | 4u << 10 | 28u << 5 | 17) && v->t1 == V_TLB_INDEX) { v->t1 = V_TLB; return 1; }
        if (w == (0x8B200000u | 17u << 16 | 3u << 13 | 4u << 10 | 31u << 5 | 17) && v->t1 == V_JC_INDEX) { v->t1 = V_JUMPS; return 1; }
        if ((w & 0x1f200000u) == 0x0b200000u && !bits(w, 29, 29) && rd == 31) return 0; /* sp */
        return v_kill(v, rd);
    }
    if ((op & 7) == 7) { /* floating point and vectors: which of them write a general register? */
        const uint32_t dir = bits(w, 18, 16);
        const int conv = ((w & 0x5f20fc00u) == 0x1e200000u || (w & 0x5f200000u) == 0x1e000000u) && dir != 2 && dir != 3 && dir != 7;
        const int lane = (w & 0xbfe0fc00u) == 0x0e003c00u || (w & 0xbfe0fc00u) == 0x0e002c00u; /* umov, smov */
        return conv || lane ? v_kill(v, rd) : 1;
    }
    if (op == 10 || op == 11) { /* branches and system instructions */
        if ((w & 0x7c000000u) == 0x14000000u || (w & 0x7e000000u) == 0x34000000u || (w & 0x7e000000u) == 0x36000000u || (w & 0xff000010u) == 0x54000000u)
            return 1; /* the caller looks at where they go */
        if (w == (0xD61F0000u | 17u << 5) || w == (0xD63F0000u | 17u << 5)) { /* br x17, blr x17 */
            const int ok = v->t1 == V_CODE;
            v->t0 = v->t1 = v->t2 = V_NONE;
            return ok;
        }
        if (w == (0xD65F0000u | 30u << 5)) return v->t2 == V_CODE;
        if ((w & 0xfffff01fu) == 0xd503301fu) return 1; /* barriers */
        const uint32_t reg = w & 0x1fffe0u;
        if ((w & 0xfff00000u) == 0xd5300000u) return (reg == (0xD53B4200u & 0x1fffe0u) || reg == (0xD53B4400u & 0x1fffe0u) || reg == (0xD53B4420u & 0x1fffe0u)) && v_kill(v, rd);
        if ((w & 0xfff00000u) == 0xd5100000u) return reg == (0xD51B4200u & 0x1fffe0u) || reg == (0xD51B4400u & 0x1fffe0u) || reg == (0xD51B4420u & 0x1fffe0u);
        return 0;
    }
    if ((op & 5) != 4) return 0;
    /* loads and stores */
    const uint32_t simd = bits(w, 26, 26);
    const int single = (w & 0x3a000000u) == 0x38000000u, pair = (w & 0x3a000000u) == 0x28000000u;
    const uint32_t scale = simd && bits(w, 23, 23) ? 4 : bits(w, 31, 30), off = bits(w, 21, 10) << scale;
    const int scaled = (w & 0x3b000000u) == 0x39000000u, load = bits(w, 23, 22) != 0 && !(simd && bits(w, 23, 22) == 2);
    if (scaled && w >> 30 == 3 && !simd && rn == 31) { /* the frame */
        if (!bits(w, 23, 22)) /* str: the guest's own registers, its thread pointer and its monitor */
            return off < 8 * 32 || off == F(tp) || off == F(resv) || (off >= F(kept) && off < F(kept) + 8 * NKEPT && rd == 30 && v->t2 == V_HOST);
        if (bits(w, 23, 22) != 1) return 0;
        if (!v_kill(v, rd)) return 0;
        if (off >= F(kept) && off < F(kept) + 8 * NKEPT && rd == 30) v->t2 = V_HOST;
        if (off == F(epochp) && rd == 16) v->t0 = V_FRAMEPTR;
        return 1;
    }
    if (scaled && w >> 22 == 0xF9400000u >> 22 && rn == 17 && rd == 17 && v->t1 == V_CELLS) {
        v->t1 = V_CODE;
        return v->cells + off >= F(cell) && v->cells + off < F(cell) + 8 * NCELL;
    }
    if (w == (0xF9400000u | 16u << 5 | 16) && v->t0 == V_FRAMEPTR) { v->t0 = V_NONE; return 1; } /* the code epoch */
    if ((w & 0xffc00000u) == 0xA9400000u && rn == 17) { /* ldp from a table */
        const uint32_t at = bits(w, 21, 15) * 8;
        if (v->t1 == V_TLB && at == 0 && rd == 17 && ra == 30) { v->t1 = v->t2 = V_NONE; return 1; }
        if (v->t1 != V_JUMPS || at != F(jc)) return 0;
        if (rd == 17 && ra == 30) { v->t1 = V_NONE; v->t2 = V_CODE; return 1; }
        if (rd == 30 && ra == 17) { v->t2 = V_NONE; v->t1 = V_CODE; return 1; }
        return 0;
    }
    if ((w & 0x3b20fc00u) == 0x38204800u && rn == 27)
        return !load || simd || rd == 31 || v_kill(v, rd); /* [x27, wM, uxtw] */
    if (!((rn == 30 && v->t2 == V_HOST) || (rn == 16 && v->t0 == V_HOST))) return 0;
    if (rn == 16 && (w & 0xbe000000u) != 0x0c000000u) return 0; /* x16 + n only without a further offset */
    if (scaled || (single && !bits(w, 24, 24) && !bits(w, 11, 10) && !bits(w, 21, 20))) /* offsets are never negative */
        return !load || simd || rd == 31 || v_kill(v, rd);
    if (pair && bits(w, 24, 23) == 2 && !bits(w, 21, 21))
        return simd || !bits(w, 22, 22) || ((rd == 31 || v_kill(v, rd)) && (ra == 31 || v_kill(v, ra)));
    if ((w & 0xbfbf0000u) == 0x0c000000u || (w & 0xbf9f0000u) == 0x0d000000u) return 1; /* structures, no writeback */
    if ((w & 0x3fa07c00u) == 0x08a07c00u) return rm == 31 || v_kill(v, rm);  /* cas */
    if ((w & 0x3fbffc00u) == 0x089ffc00u) return rd == 31 || v_kill(v, rd);  /* ldar, stlr */
    if (single && bits(w, 21, 21) && !bits(w, 11, 10) && !simd) return rd == 31 || v_kill(v, rd); /* atomics */
    return 0;
}

/* The code from `begin` on; pg and `alone` say where it is entered. */
static int verify(Sfi *s, const uint32_t *begin, const SfiPage *pg, uint32_t alone) {
    const uint32_t *end = s->cp, off = (uint32_t)(begin - s->code);
    static _Thread_local uint8_t *target;
    static _Thread_local size_t cap;
    const size_t n = (size_t)(end - begin);
    if (n > cap) {
        free(target);
        if (!(target = malloc(cap = 2 * n))) { cap = 0; return 0; }
    }
    memset(target, 0, n); /* 1: something jumps here; 2: data; 4: so does the jump cache's helper */
    const struct { const uint32_t *fn; uint32_t words; } helper[] = { /* and the words of data after a call to it */
        {s->st_miss, 4}, {s->st_emu, 3}, {s->st_link, 3}, {s->st_cell, 3}, {s->st_budget, 2}, {s->st_split, 0}, {s->st_ind, 0}, {s->st_ncl, 2}};
#define START(i) s->start[(i) >> 5] |= 1u << ((i) & 31)
    if (alone >> 1 >= off) { target[(alone >> 1) - off] |= 1; START(alone >> 1); }
    for (uint32_t i = 0; i < 1024; i++) {
        const uint32_t e = pg->entry[i] >> 1;
        if (e >= off && e < off + n) { target[e - off] |= 1; START(e); }
    }
    for (size_t i = 0; i < n; i++) {
        const uint32_t w = begin[i];
        if (target[i] & 2) continue;
        int64_t d;
        if ((w & 0x7c000000u) == 0x14000000u) d = (int32_t)(w << 6) >> 6;
        else if ((w & 0x7e000000u) == 0x36000000u) d = (int32_t)(w << 13) >> 18;
        else if ((w & 0x7e000000u) == 0x34000000u || (w & 0xff000010u) == 0x54000000u) d = (int32_t)(w << 8) >> 13;
        else continue;
        const uint32_t *to = begin + i + d;
        if (to >= begin && to < end) {
            const int found = i > 1 && begin[i - 1] == (0xAA0003E0u | 30u << 16 | 17) && (begin[i - 2] & 0xfc000000u) == 0x94000000u &&
                              begin + i - 2 + ((int32_t)(begin[i - 2] << 6) >> 6) == s->st_ind;
            target[to - begin] |= found ? 4 : 1; /* from there x17 and x30 both hold the code found */
            continue;
        }
        if (to < s->code || to >= s->code_end) return 0;
        if (to >= s->code_start) { /* earlier translations are entered where they begin */
            const uint32_t at = (uint32_t)(to - s->code);
            if (to >= begin || !(s->start[at >> 5] >> (at & 31) & 1)) return 0;
            continue;
        }
        if (to == s->st_exit) continue;
        uint32_t h = 0;
        while (h < 8 && helper[h].fn != to) h++;
        if (h == 8 || w >> 26 != 0x25 || i + helper[h].words >= n) return 0;
        for (uint32_t k = 1; k <= helper[h].words; k++) target[i + k] |= 2;
        if (!h) { /* a miss goes back into the check, to a place of its own */
            const int64_t back = (int64_t)i + (int32_t)begin[i + 4];
            if (back < 0 || back >= (int64_t)n) return 0;
            target[back] |= 1;
        }
    }
    Vs v = {0};
    for (size_t i = 0; i < n; i++) {
        if (target[i] & 2 && target[i] != 2) return 0;
        if (target[i] & 2) { v.t0 = v.t1 = v.t2 = V_NONE; continue; }
        if (target[i] & 1) v.t0 = v.t1 = v.t2 = V_NONE;
        if (target[i] & 4) v = (Vs){0, v.t1 == V_CODE ? V_CODE : V_NONE, v.t2 == V_CODE ? V_CODE : V_NONE, 0};
        if (!v_word(&v, begin[i])) {
            fprintf(stderr, "arm64-sfi: verifier: word %zu of %zu, %08x (after %08x %08x)\n", i, n, begin[i],
                    i > 1 ? begin[i - 2] : 0, i ? begin[i - 1] : 0);
            return 0;
        }
        if (begin[i] >> 26 == 0x25) v.t0 = v.t1 = v.t2 = V_NONE; /* bl */
    }
    const uint32_t last = begin[n - 1]; /* nothing runs off the end */
    return target[n - 1] & 2 || last >> 26 == 5 || last == (0xD61F0000u | 17u << 5) || last == (0xD65F0000u | 30u << 5);
#undef START
}

/* Translate from word `at` of the page: one trace, and after calls what follows them, so that the
 * host's return-address predictor sees matching pairs. `nc` > 0: that many instructions without
 * clustered checks. Returns the entry. */
static uint32_t translate(Sfi *s, SfiPage *pg, uint32_t at, int nc) {
    static _Thread_local Tr *t;
    uint32_t first = 0, *begin;
    if (!t && !(t = malloc(sizeof *t))) return 0;
    pthread_jit_write_protect_np(0);
    begin = s->cp;
    t->nstubs = 0;
    uint32_t *group = begin, *tramp = NULL;
    for (int traces = 0; traces < MAX_CHAIN; traces++) {
        t->s = s;
        t->pg = pg;
        t->pc0 = pg->vpn << 12 | at << 2;
        t->nc = nc;
        t->pend = 0;
        reset(t);
        forget(s);
        const int max = nc ? nc : MAX_TRACE;
        int n = 0, ended = 0;
        for (; n < max && at + (uint32_t)n < 1024; n++) {
            if (n && !nc && pg->entry[at + (uint32_t)n]) break;
            t->d[n] = decode(fetch(s, pg, at + (uint32_t)n), t->pc0 + 4ull * (uint32_t)n);
            t->label[n] = 0;
            if (t->d[n].k == K_UNSUP) note_unsupported(s, t->d[n].raw);
            if (t->d[n].k == K_UNSUP || t->d[n].k >= K_B) { n++; ended = 1; break; }
        }
        t->n = n;
        for (int i = 0; i < n && !nc; i++) /* loops that close inside the trace */
            if (t->d[i].k >= K_BCOND && t->d[i].k <= K_B && t->d[i].value > t->pc0 && t->d[i].value <= t->pc0 + 4ull * (uint32_t)i)
                t->label[(t->d[i].value - t->pc0) >> 2] = 1;
        /* Only one translation of a call: a second one would return to another place than the jump
         * cache knows, which the CPU's return-address predictor would get wrong every time. */
        if (!nc && n > 1 && (t->d[n - 1].k == K_BL || t->d[n - 1].k == K_BLR)) t->label[n - 1] = 1;
        uint32_t e = (uint32_t)((tramp ? tramp : s->cp) - s->code) << 1 | (t->d[0].k == K_UNSUP);
        tramp = NULL;
        if (!nc) pg->entry[at] = e;
        if (!first) first = e;
        for (int i = 0; i < n; i++) {
            if (t->label[i] && !pg->entry[at + (uint32_t)i]) {
                charge(t, 0);
                reset(t);
                pg->entry[at + (uint32_t)i] = (uint32_t)(s->cp - s->code) << 1;
                forget(s);
            } else t->label[i] = 0;
            const Dec *d = &t->d[i];
            const uint64_t at_pc = t->pc0 + 4ull * (uint32_t)i;
            const int forward = d->k >= K_BCOND && d->k <= K_TBZ && d->value > at_pc;
            if (d->k != K_ALU && d->k != K_CONST && d->k != K_MEM && d->k != K_NOP && !forward) forget(s);
            emit_one(t, i);
            if (d->k != K_ALU && d->k != K_CONST && d->k != K_MEM && d->k != K_NOP && !forward) forget(s);
            track(t, d, d->k == K_MEM || keeps_t2(d, at_pc));
        }
        s->n_traces++;
        s->n_guest += (uint32_t)n;
        const uint64_t next = t->pc0 + 4ull * (uint32_t)n;
        at += (uint32_t)n;
        int again = 0;
        if (!ended) {
            charge(t, 0);
            if (at < 1024) {
                E(s, 0x14000000u);
                link_site(t, s->cp - 1, next);
            } else cell_jump(t, next, 0);
        } else if (t->d[n - 1].k == K_BL || t->d[n - 1].k == K_BLR) {
            if (at >= 1024) cell_jump(t, next, 0);
            else if (nc || traces + 1 == MAX_CHAIN) {
                E(s, 0x14000000u);
                link_site(t, s->cp - 1, next);
            } else if (pg->entry[at]) { /* keep the return address the one the predictor has seen */
                uint32_t old = pg->entry[at];
                pg->entry[at] = (uint32_t)(s->cp - s->code) << 1 | (old & 1);
                const uint32_t k = (uint32_t)(next >> 2) & ((1u << JC_BITS) - 1);
                if (s->f->jc[k].pc == next) s->f->jc[k].code = (uint64_t)(uintptr_t)s->cp;
                e_b(s, entry_of(s, old));
            } else again = 1;
        }
        if (again) {
            if (s->cp - group < 1500 && t->nstubs < 3 * MAX_TRACE) continue;
            /* Long enough: jump over the stubs. The jump is the return point. */
            tramp = s->cp++;
            emit_stubs(t);
            *tramp = 0x14000000u;
            set_branch(tramp, s->cp);
            group = s->cp;
            continue;
        }
        emit_stubs(t);
        break;
    }
    if (!verify(s, begin, pg, first)) {
        fputs("arm64-sfi: the verifier refused a translation; stopping\n", stderr);
        abort();
    }
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(begin, (size_t)(s->cp - begin) * 4);
    return first;
}

/* ---- code lookup ------------------------------------------------------------------------------------ */
/* Translated code of a page runs only while the page is live: since its translation was compared
 * with memory, the kernel has not flushed its mapping and nobody has invalidated its code.
 *
 * Several CPUs: kwemu counts every IC IVAU of any CPU in its code epoch, and a change drops all
 * pages. One CPU: there is no epoch, but IC IVAU renews the generation of the page's exec-TLB entry.
 *
 * Flushes come from the kernel, so only between two kw_run()s (or while kwemu compiles). They clear
 * the page's entry in every TLB. A live page therefore has an entry that vouches for it, and the
 * entry is looked at when a new kw_run() first enters here: with one CPU the exec-TLB entry, whose
 * generation is never used twice; with several the read-TLB entry, as the exec TLB holds only 512
 * pages. That entry could have been cleared and filled again if kwemu has run guest code since we
 * last left. Its instruction count tells, and then (`n_late`) every page is dropped.
 *
 * Code is reached through the jump cache, the cells and direct branches inside a page, so taking a
 * page's jump-cache entries and cells away makes it unreachable. */
static void unlink_cells(Sfi *s, SfiPage *pg) {
    for (uint32_t c = pg->cells; c; c = s->cell_next[c - 1])
        s->f->cell[c - 1] = (uint64_t)(uintptr_t)(s->code + s->cell_stub[c - 1]);
    pg->cells = 0;
}

static void unreach(Sfi *s, SfiPage *pg) {
    const uint32_t first = (uint32_t)(pg->vpn << 10) & ((1u << JC_BITS) - 1);
    for (uint32_t k = first; k < first + 1024; k++)
        if (s->f->jc[k].pc >> 12 == pg->vpn) s->f->jc[k].pc = k ? 0 : 4;
    unlink_cells(s, pg);
    pg->rep = 0;
    s->n_drops++;
}
static void drop_listed(Sfi *s, uint32_t i) {
    unreach(s, &s->pages[s->live[i].page]);
    s->live[i] = s->live[--s->nlive];
}

/* Drop every page. An empty jump-cache entry holds a pc that belongs in another one, so that no
 * target matches: 0, and 4 in entry 0. */
static void bump(Sfi *s) {
    for (uint32_t i = 0; i < s->nlive; i++) unlink_cells(s, &s->pages[s->live[i].page]);
    for (uint32_t w = 0; w < (1 << TLB_BITS) / 64; w++) {
        for (uint64_t m = s->live_map[w]; m; m &= m - 1) unlink_cells(s, &s->pages[s->live_page[64 * w + (uint32_t)__builtin_ctzll(m)]]);
        s->live_map[w] = 0;
    }
    for (uint32_t i = 0; i < s->nunvouched; i++) unlink_cells(s, &s->pages[s->unvouched[i]]);
    s->nlive = s->ntaken = s->nunvouched = 0;
    if (!++s->rep) s->rep = 1;
    s->n_bumps++;
    if (s->njc > JC_LOG) memset(s->f->jc, 0, sizeof s->f->jc);
    else for (uint32_t i = 0; i < s->njc; i++) s->f->jc[s->jc_log[i]].pc = 0;
    s->njc = 0;
    s->f->jc[0].pc = 4;
}

/* Drop the pages that nothing vouches for any more. */
static void sweep(Sfi *s) {
    uint32_t gone[32], n = 0;
    if (s->smp) {
        const uint8_t *tlb = s->cpu + TLB_R;
        for (uint32_t w = 0; w < (1 << TLB_BITS) / 64; w++)
            for (uint64_t m = s->live_map[w]; m; m &= m - 1) {
                const uint32_t d = 64 * w + (uint32_t)__builtin_ctzll(m);
                if (ld64(tlb + 16 * d) == s->live_vpn[d]) continue;
                if (n == 32) { bump(s); return; }
                gone[n++] = d;
            }
        while (n) {
            const uint32_t d = gone[--n];
            unreach(s, &s->pages[s->live_page[d]]);
            s->live_map[d >> 6] &= ~(1ull << (d & 63));
        }
        while (s->nunvouched) unreach(s, &s->pages[s->unvouched[--s->nunvouched]]);
        return;
    }
    for (uint32_t i = 0; i < s->nlive; i++) {
        const uint8_t *x = s->cpu + TLB_X + 64 * s->live[i].set;
        if (ld64(x + 16) == s->live[i].gen || ld64(x + 48) == s->live[i].gen) continue;
        if (n == 32) { bump(s); return; }
        gone[n++] = i;
    }
    while (n) drop_listed(s, gone[--n]);
}

/* Our own data accesses have taken entries that vouch for a page. No flush can have come since (the
 * kernel flushes a CPU's TLB on that CPU, after its kw_run(), and the sender waits): put them back
 * before kwemu and the kernel go on. */
static void put_back(Sfi *s) {
    for (uint32_t i = 0; i < s->ntaken; i++) {
        const uint32_t d = s->taken[i];
        uint8_t *e = s->cpu + TLB_R + 16 * d;
        if (!(s->live_map[d >> 6] >> (d & 63) & 1) || ld64(e) == s->live_vpn[d]) continue;
        st64(e, s->live_vpn[d]);
        st64(e + 8, ((uint64_t)s->pages[s->live_page[d]].lin << 12) - (s->live_vpn[d] << 12));
        log_fill(s, d);
    }
    s->ntaken = 0;
}

/* Throw every translation away. Never called while one will be returned to. */
static void flush_code(Sfi *s) {
    s->n_flush++;
    bump(s);
    for (uint32_t i = 0; i < s->npages; i++) free(s->pages[i].nc);
    memset(s->hash, 0xff, sizeof s->hash);
    memset(s->vc, 0, sizeof s->vc);
    memset(s->start, 0, sizeof s->start);
    s->npages = s->ncells = 0;
    s->cp = s->code_start;
}

/* The page's linear address through kwemu's exec TLB, filled as kwemu fills it; -1: no mapping. */
static int64_t exec_page(Sfi *s, uint64_t vpn, uint64_t *gen) {
    if (s->smp) return walk(s, vpn << 12, PTE_EXEC);
    uint8_t *x = s->cpu + TLB_X + 64 * (vpn & (XSETS - 1));
    for (int way = 0; way < 2; way++)
        if (ld64(x + 32 * way) == vpn && ld64(x + 32 * way + 16)) {
            const uint64_t lin = (uint32_t)((vpn << 12) + ld64(x + 32 * way + 8));
            *gen = ld64(x + 32 * way + 16);
            return lin & 4095 || lin + 4096 > mem_bytes(s) ? -1 : (int64_t)lin;
        }
    const int64_t lin = walk(s, vpn << 12, PTE_EXEC);
    if (lin < 0) return -1;
    if (ld64(x) != ~0ull) {
        const uint64_t lost = ld64(x + 48);
        for (uint32_t i = 0; lost && i < s->nlive; i++)
            if (s->live[i].gen == lost) { drop_listed(s, i); break; }
        memcpy(x + 32, x, 32);
    }
    st64(x, vpn);
    st64(x + 8, (uint64_t)lin - (vpn << 12));
    *gen = ld64(s->cpu + PRIV_GEN) + 1;
    st64(s->cpu + PRIV_GEN, *gen);
    st64(x + 16, *gen);
    return lin;
}

static SfiPage *page_of(Sfi *s, uint64_t vpn) {
    const uint32_t k = (uint32_t)vpn & (NVC - 1);
    if (s->vc[k] && s->vc[k]->vpn == vpn && s->vc[k]->rep == s->rep) return s->vc[k];
    uint64_t gen = 0;
    const int64_t lin = exec_page(s, vpn, &gen);
    if (lin < 0) return NULL;
    const uint32_t lp = (uint32_t)(lin >> 12), h = (lp ^ (uint32_t)vpn * 0x9e3779b1u >> 12) & (NHASH - 1);
    SfiPage *pg = NULL;
    for (uint32_t i = s->hash[h]; i != ~0u; i = s->pages[i].next)
        if (s->pages[i].lin == lp && s->pages[i].vpn == vpn) { pg = &s->pages[i]; break; }
    if (!pg) {
        pg = &s->pages[s->npages];
        memset(pg, 0, sizeof *pg);
        pg->vpn = vpn;
        pg->lin = lp;
        pg->next = s->hash[h];
        s->hash[h] = s->npages++;
    } else if (pg->rep != s->rep) {
        const uint8_t *now = s->mem + ((uint64_t)lp << 12);
        for (uint64_t left = pg->used; left; left &= left - 1) {
            const int line = __builtin_ctzll(left);
            if (!memcmp(&pg->copy[16 * line], now + 64 * line, 64)) continue;
            memset(pg->entry, 0, sizeof pg->entry); /* nothing leads to the old code any more */
            free(pg->nc);
            pg->nc = NULL;
            pg->used = 0;
            s->n_dirty++;
            break;
        }
    }
    if (pg->rep != s->rep) {
        pg->rep = s->rep;
        if (s->smp) { /* not readable, or the entry is another live page's: nothing can vouch for it */
            const uint32_t d = (uint32_t)vpn & ((1u << TLB_BITS) - 1);
            if (s->live_map[d >> 6] >> (d & 63) & 1 || xlate(s, vpn << 12, 4, 0, NULL) < 0)
                s->unvouched[s->nunvouched++] = (uint32_t)(pg - s->pages);
            else {
                s->live_map[d >> 6] |= 1ull << (d & 63);
                s->live_vpn[d] = vpn;
                s->live_page[d] = (uint32_t)(pg - s->pages);
            }
        } else {
            s->live[s->nlive].gen = gen;
            s->live[s->nlive].set = (uint32_t)vpn & (XSETS - 1);
            s->live[s->nlive++].page = (uint32_t)(pg - s->pages);
        }
    }
    s->vc[k] = pg;
    return pg;
}

/* Before page_of() and translate(). */
static void make_room(Sfi *s) {
    if (s->code_end - s->cp < 1 << 18 || s->npages == NPAGE || s->ncells > NCELL - 65536) flush_code(s);
    if (s->nlive == 2 * XSETS || s->nunvouched == 256) bump(s);
}

/* Entry (as in SfiPage.entry) of the translation of `pc`, or 0 if it cannot be fetched. */
static uint32_t lookup(Sfi *s, uint64_t pc, int nc) {
    if (pc & 3) return 0;
    make_room(s);
    SfiPage *pg = page_of(s, pc >> 12);
    if (!pg) return 0;
    const uint32_t i = (uint32_t)(pc & 4095) >> 2;
    if (nc) {
        if (!pg->nc && !(pg->nc = calloc(1024, 4))) return 0;
        if (!pg->nc[i]) { s->n_ncl++; pg->nc[i] = translate(s, pg, i, nc); }
        return pg->nc[i];
    }
    return pg->entry[i] ? pg->entry[i] : translate(s, pg, i, 0);
}

/* ---- helpers the generated code calls: each returns where to go on --------------------------------- */
#define CODE(p) ((uint64_t)(uintptr_t)(p))
static uint64_t leave_at(SfiFrame *f, uint64_t pc, uint32_t code) {
    f->exit_pc = pc;
    f->exit_code = code;
    return CODE(f->s->st_exit_f);
}

static uint64_t h_miss(SfiFrame *f) {
    Sfi *s = f->s;
    const uint32_t *m = (const uint32_t *)(uintptr_t)f->link;
    const uint32_t span = (m[0] & 255) + 1, write = m[0] >> 8 & 1, pend = m[0] >> 16;
    const uint64_t pc = m[1] | (uint64_t)(m[2] & 0xffff) << 32, va = f->t0 - (span - 1), resume = CODE(m - 1 + (int32_t)m[3]);
    const int one_page = va >> 12 == (va + span - 1) >> 12;
    int64_t a, b;
    int flagged = 0;
    s->n_miss++;
    f->jladj = 0;
    if (m[0] >> 9 & 1) { /* several accesses at once */
        if (one_page && (a = xlate(s, va, span, (int)write, &flagged)) >= 0 && !flagged) {
            f->t2 = (uint64_t)a;
            return resume;
        }
        f->jladj = pend;
        uint32_t e = lookup(s, pc, (int)(m[2] >> 16));
        return e ? CODE(entry_of(s, e)) : leave_at(f, pc, RC_STOP | RC_TRAPPED);
    }
    if (one_page) {
        if ((a = xlate(s, va, span, (int)write, &flagged)) < 0) goto fault;
        f->t2 = (uint64_t)a;
        return resume;
    }
    const uint32_t n = 4096 - ((uint32_t)va & 4095);
    s->n_split++;
    if ((a = xlate(s, va, n, (int)write, NULL)) < 0 || (b = xlate(s, va + n, span - n, (int)write, NULL)) < 0) goto fault;
    f->t2 = s->cpu_off + SPLIT;
    if (!write) {
        memcpy(s->cpu + SPLIT, s->mem + a, n);
        memcpy(s->cpu + SPLIT + n, s->mem + b, span - n);
        return resume;
    }
    s->split[0] = s->mem + a;
    s->split[1] = s->mem + b;
    s->split_n[0] = n;
    s->split_n[1] = span - n;
    return CODE(m + 4);
fault:
    f->jladj = pend;
    return leave_at(f, pc, RC_STOP | RC_TRAPPED);
}

static uint64_t h_split(SfiFrame *f) {
    Sfi *s = f->s;
    memcpy(s->split[0], s->cpu + SPLIT, s->split_n[0]);
    memcpy(s->split[1], s->cpu + SPLIT + s->split_n[0], s->split_n[1]);
    f->jladj = 0;
    return f->link;
}

static uint64_t h_ind(SfiFrame *f) {
    Sfi *s = f->s;
    const uint64_t pc = untag(f->t0), gen = s->n_flush;
    uint32_t e = lookup(s, pc, 0);
    s->n_ind++;
    f->jladj = 0;
    if (!e) return leave_at(f, pc, RC_STOP | RC_TRAPPED);
    const uint32_t k = (uint32_t)(pc >> 2) & ((1u << JC_BITS) - 1);
    f->t2 = CODE(entry_of(s, e));
    if (s->njc < JC_LOG) s->jc_log[s->njc] = (uint16_t)k;
    if (s->njc <= JC_LOG) s->njc++;
    f->jc[k].pc = pc;
    f->jc[k].code = f->t2;
    return gen == s->n_flush ? f->link : f->t2; /* the code that asked may be gone */
}

static uint64_t h_link(SfiFrame *f) {
    Sfi *s = f->s;
    uint32_t *m = (uint32_t *)(uintptr_t)f->link, *at = m - 1, *site = at - (int32_t)m[2];
    const uint64_t pc = m[0] | (uint64_t)m[1] << 32, gen = s->n_flush;
    uint32_t e = lookup(s, pc, 0);
    f->jladj = 0;
    if (!e) return leave_at(f, pc, RC_STOP | RC_TRAPPED);
    uint32_t *to = entry_of(s, e);
    if (gen == s->n_flush) {
        pthread_jit_write_protect_np(0);
        if (set_branch(site, to)) sys_icache_invalidate(site, 4);
        *at = 0x14000000u | ((uint32_t)(to - at) & 0x3ffffff);
        sys_icache_invalidate(at, 4);
        pthread_jit_write_protect_np(1);
    }
    return CODE(to);
}

static uint64_t h_ncl(SfiFrame *f) {
    Sfi *s = f->s;
    uint32_t *m = (uint32_t *)(uintptr_t)f->link, *at = m - 1;
    const uint64_t pc = m[0] | (uint64_t)(m[1] & 0xffff) << 32, gen = s->n_flush;
    uint32_t e = lookup(s, pc, (int)(m[1] >> 16));
    f->jladj = 0;
    if (!e) return leave_at(f, pc, RC_STOP | RC_TRAPPED);
    if (gen == s->n_flush) {
        pthread_jit_write_protect_np(0);
        *at = 0x14000000u | ((uint32_t)(entry_of(s, e) - at) & 0x3ffffff);
        sys_icache_invalidate(at, 4);
        pthread_jit_write_protect_np(1);
    }
    return CODE(entry_of(s, e));
}

static uint64_t h_cell(SfiFrame *f) {
    Sfi *s = f->s;
    const uint32_t *m = (const uint32_t *)(uintptr_t)f->link;
    const uint64_t pc = m[0] | (uint64_t)m[1] << 32, gen = s->n_flush;
    const uint32_t c = m[2];
    uint32_t e = lookup(s, pc, 0);
    f->jladj = 0;
    if (!e) return leave_at(f, pc, RC_STOP | RC_TRAPPED);
    if (gen == s->n_flush) {
        SfiPage *pg = page_of(s, pc >> 12);
        f->cell[c] = CODE(entry_of(s, e));
        s->cell_next[c] = pg->cells;
        pg->cells = c + 1;
    }
    return CODE(entry_of(s, e));
}

/* Exclusives and CASP, as kwemu's excl.zig and lse.zig have them. */
static int emulate(Sfi *s, SfiFrame *f, uint32_t w) {
    const uint32_t size = bits(w, 31, 30), load = bits(w, 22, 22), pair = bits(w, 21, 21), rs = bits(w, 20, 16), rt2 = bits(w, 14, 10),
                   rn = bits(w, 9, 5), rt = bits(w, 4, 0);
    const int casp = pair && size < 2;
    const uint32_t n = casp ? 8u << size : (pair ? 2u : 1u) << size;
    const uint64_t va = f->x[rn];
    int64_t lin;
#define R(r) ((r) == 31 ? 0 : f->x[r])
#define W(r, v) do { uint64_t v_ = (v); if ((r) != 31) f->x[r] = v_; } while (0)
    if (va & (n - 1)) return 0;
    const int store = casp || !load, holds = f->resv == va && f->resv_size == n;
    if (store && !casp && !holds) { /* nothing is stored and nothing can fault */
        f->resv = NO_RESV;
        W(rs, 1);
        return 1;
    }
    /* With several CPUs kwemu stores 16 bytes in two steps under a lock of its own. One instruction
     * here would not be atomic against that, so all of them have to be kwemu's. */
    if (store && n == 16 && s->smp) return 0;
    if ((lin = xlate(s, va, n, store, NULL)) < 0) return 0;
    void *p = s->mem + lin;
    if (casp) {
        const uint64_t c0 = R(rs), c1 = R(rs + 1), v0 = R(rt), v1 = R(rt + 1);
        if (size) {
            unsigned __int128 old = (unsigned __int128)c1 << 64 | c0, new = (unsigned __int128)v1 << 64 | v0;
            __atomic_compare_exchange_n((unsigned __int128 *)p, &old, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            W(rs, (uint64_t)old);
            W(rs + 1, (uint64_t)(old >> 64));
        } else {
            uint64_t old = (uint32_t)c0 | c1 << 32, new = (uint32_t)v0 | v1 << 32;
            __atomic_compare_exchange_n((uint64_t *)p, &old, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            W(rs, (uint32_t)old);
            W(rs + 1, old >> 32);
        }
        return 1;
    }
    if (load) {
        uint64_t v, v2 = 0;
        switch (n) {
        case 1: v = __atomic_load_n((uint8_t *)p, __ATOMIC_SEQ_CST); break;
        case 2: v = __atomic_load_n((uint16_t *)p, __ATOMIC_SEQ_CST); break;
        case 4: v = __atomic_load_n((uint32_t *)p, __ATOMIC_SEQ_CST); break;
        default: v = __atomic_load_n((uint64_t *)p, __ATOMIC_SEQ_CST);
        }
        if (n == 16) v2 = __atomic_load_n((uint64_t *)p + 1, __ATOMIC_SEQ_CST);
        else if (pair) v2 = v >> 32;
        f->resv = va;
        f->resv_size = n;
        f->resv_val = v;
        f->resv_val2 = v2;
        W(rt, pair && n == 8 ? (uint32_t)v : v);
        if (pair) W(rt2, v2);
        return 1;
    }
    uint64_t v = R(rt), old = f->resv_val;
    int ok;
    if (!s->smp) { /* kwemu for one CPU: an open monitor is enough, whatever this CPU has stored since */
        if (n == 16) memcpy(&f->resv_val2, (uint8_t *)p + 8, 8);
        memcpy(&old, p, n < 8 ? n : 8);
    }
#define CAS(T) ({ T o_ = (T)old; __atomic_compare_exchange_n((T *)p, &o_, (T)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); })
    if (n == 16) {
        unsigned __int128 o = (unsigned __int128)f->resv_val2 << 64 | old, x = (unsigned __int128)R(rt2) << 64 | v;
        ok = __atomic_compare_exchange_n((unsigned __int128 *)p, &o, x, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    } else {
        if (pair) v = (uint32_t)v | R(rt2) << 32;
        ok = n == 1 ? CAS(uint8_t) : n == 2 ? CAS(uint16_t) : n == 4 ? CAS(uint32_t) : CAS(uint64_t);
    }
    f->resv = NO_RESV;
    W(rs, !ok);
    return 1;
#undef CAS
#undef R
#undef W
}

static uint64_t h_emu(SfiFrame *f) {
    const uint32_t *m = (const uint32_t *)(uintptr_t)f->link;
    f->s->n_emu++;
    f->jladj = 0;
    if (emulate(f->s, f, m[0])) return CODE(m + 3);
    f->jladj = m[2] >> 16;
    return leave_at(f, m[1] | (uint64_t)(m[2] & 0xffff) << 32, RC_STOP | RC_TRAPPED);
}

/* ---- entry from and exit to kwemu ------------------------------------------------------------------- */
/* Called by kwemu in place of a block it has compiled: f(regs, cpu, irq_pending, jl). `next` is
 * the code to run, or 0 to return `adj` = jl left << 8 | code at once. */
static Ret2 sfi_enter(SfiFrame *f, uint64_t regs, uint64_t cpu, uint64_t irqp, uint64_t jl) {
    Sfi *s = f->s;
    const uint64_t limit = mem_bytes(s);
    regs = (uint32_t)regs;
    irqp = (uint32_t)irqp;
    if ((uint32_t)cpu != s->cpu_off || regs + R_SIZE > limit || irqp + 4 > limit || jl < 64) goto back;
    const uint64_t block = (uint32_t)ld64(s->cpu + J_CUR), epochp = (uint32_t)ld64(s->cpu + A64_EPOCH_PTR);
    if (block + BLOCK_SIZE > limit || epochp + 8 > limit) goto back;
    const uint64_t pc = ld64(s->mem + block), pgd = ld64(s->cpu + CPU_PGD);
    const uint8_t *r = s->mem + regs;
    s->n_entries++;
    f->epochp = epochp ? CODE(s->mem + epochp) : CODE(&f->zero);
    const uint64_t epoch = ld64((const void *)(uintptr_t)f->epochp);
    memcpy(&s->ninsn, s->mem + block + 36, 4);
    s->ninsn >>= 16;
    /* Has the kernel run since the last entry? Every return from kw_run() writes cpu->ev. */
    uint8_t *event = s->cpu + CPU_EVENT;
    const int again = ld32(event) == EV_OURS && !(s->compiled && s->compiled_gen != ld64(s->cpu + PRIV_GEN));
    if (epoch != f->epoch || pgd != s->pgd) bump(s);
    else if (!s->smp) sweep(s);
    else if (!again) {
        s->n_runs++;
        if (ld64(s->cpu + CPU_BUDGET) - jl == s->ninsn && ld64(s->cpu + CPU_ICOUNT) == s->icount) sweep(s);
        else { s->n_late++; bump(s); }
    }
    s->icount = s->before = ld64(s->cpu + CPU_ICOUNT) + ld64(s->cpu + CPU_BUDGET) - jl - s->ninsn;
    st32(event, EV_OURS);
    s->compiled = 0;
    f->epoch = epoch;
    s->pgd = pgd;
    uint32_t e = lookup(s, pc, 0);
    if (!e || e & 1) goto back;
    memcpy(f->x, r, 256);
    f->tp = ld64(r + R_TP);
    f->nzcv = ld32(r + R_NZCV) & 0xf0000000u;
    f->fpcr = ld32(r + R_FPCR) & FPCR_GUEST;
    f->fpsr = ld32(r + R_FPSR) & FPSR_GUEST;
    f->resv = ld64(s->cpu + HART_RESV);
    f->resv_val = ld64(s->cpu + HART_RESV_VAL);
    f->resv_size = ld32(s->cpu + A64_EXCL_SIZE);
    f->resv_val2 = ld64(s->cpu + A64_EXCL_VAL2);
    f->regs = CODE(r);
    f->irqp = CODE(s->mem + irqp);
    f->tmp = CODE(s->cpu + TLB_R);
    s->allowed = jl + s->ninsn; /* kwemu has charged the block already */
    f->jl = s->allowed < CHUNK ? s->allowed : CHUNK;
    f->reserve = s->allowed - f->jl;
    s->entry_pc = pc;
    return (Ret2){CODE(entry_of(s, e)), 0};
back:
    s->n_handbacks++;
    return (Ret2){0, jl << 8 | RC_HAND_BACK};
}

static uint64_t sfi_exit(SfiFrame *f) {
    Sfi *s = f->s;
    uint8_t *r = (uint8_t *)(uintptr_t)f->regs;
    const int64_t left = (int64_t)(f->jl + f->reserve);
    uint64_t used = left >= (int64_t)s->allowed ? 0 : left < 0 ? s->allowed : s->allowed - (uint64_t)left;
    uint32_t code = (uint32_t)f->exit_code & RC_REASON;
    s->insns += (uint64_t)((int64_t)s->allowed - left);
    memcpy(r, f->x, 256);
    st64(r + R_TP, f->tp);
    st64(r + R_PC, f->exit_pc);
    st32(r + R_NZCV, (uint32_t)f->nzcv & 0xf0000000u);
    st32(r + R_FPCR, (uint32_t)f->fpcr & FPCR_GUEST);
    st32(r + R_FPSR, (uint32_t)f->fpsr & FPSR_GUEST);
    st64(s->cpu + HART_RESV, f->resv);
    st64(s->cpu + HART_RESV_VAL, f->resv_val);
    st32(s->cpu + A64_EXCL_SIZE, (uint32_t)f->resv_size);
    st64(s->cpu + A64_EXCL_VAL2, f->resv_val2);
    put_back(s);
    if (code == RC_SYSCALL) s->n_syscalls++;
    else if (f->exit_code & RC_TRAPPED) s->n_traps++;
    else s->n_stops++;
    /* Nothing but kwemu can get past the instruction we entered at: let it run that block, for
     * which it has paid. */
    if (f->exit_code & RC_TRAPPED && f->exit_pc == s->entry_pc && used + s->ninsn <= s->allowed) {
        s->n_handbacks++;
        s->icount = s->before + used;
        return (s->allowed - s->ninsn - used) << 8 | RC_HAND_BACK;
    }
    if (used < s->ninsn) used = s->ninsn;
    s->icount = s->before + used;
    return (s->allowed - used) << 8 | code;
}

static void e_mrs(Sfi *s, int t, uint32_t reg) { E(s, 0xD5200000u | reg | (uint32_t)t); }
static void e_msr(Sfi *s, int t, uint32_t reg) { E(s, 0xD5000000u | reg | (uint32_t)t); }
enum { SR_NZCV = 0x1B4200, SR_FPCR = 0x1B4400, SR_FPSR = 0x1B4420 };

static void gprs(Sfi *s, int load) {
    for (uint32_t g = 0; g < 32; g++) {
        if (gmap[g] < 0) continue;
        if (g < 31 && gmap[g + 1] >= 0) {
            (load ? e_ldp : e_stp)(s, gmap[g], gmap[g + 1], SP_, 8 * g);
            g++;
        } else (load ? e_ldr : e_str)(s, gmap[g], SP_, 8 * g);
    }
}
static void vregs(Sfi *s, int load, int base, uint32_t off) {
    for (uint32_t v = 0; v < 32; v += 2, off += 32)
        E(s, (load ? 0xAD400000u : 0xAD000000u) | (off / 16 & 127) << 15 | (v + 1) << 10 | (uint32_t)base << 5 | v);
}
static void call_c(Sfi *s, const void *fn) {
    e_imm(s, 8, CODE(fn));
    e_blr(s, 8);
}

static uint32_t *gen_helper(Sfi *s, uint64_t (*fn)(SfiFrame *)) {
    uint32_t *start = s->cp;
    gprs(s, 0);
    e_str(s, T0, SP_, F(t0));
    e_str(s, T2, SP_, F(link));
    e_mrs(s, 9, SR_NZCV);
    e_str(s, 9, SP_, F(nzcv));
    e_addi(s, 9, SP_, F(v));
    vregs(s, 0, 9, 0);
    e_addi(s, 0, SP_, 0);
    call_c(s, (const void *)(uintptr_t)fn);
    e_mov(s, T1, 0);
    e_addi(s, 9, SP_, F(v));
    vregs(s, 1, 9, 0);
    e_ldr(s, 9, SP_, F(nzcv));
    e_msr(s, 9, SR_NZCV);
    gprs(s, 1);
    e_ldr(s, T0, SP_, F(jladj));
    e_sub(s, JL, JL, T0);
    e_ldr(s, T2, SP_, F(t2));
    e_br(s, T1);
    return start;
}

static void host_frame(Sfi *s, int pop) {
    if (!pop) E(s, 0xD10283FFu); /* sub sp, sp, #160 */
    for (int r = 19; r < 31; r += 2) (pop ? e_ldp : e_stp)(s, r, r + 1, SP_, (uint32_t)(r - 19) * 8);
    for (uint32_t r = 8; r < 16; r += 2)
        E(s, (pop ? 0x6D400000u : 0x6D000000u) | (96 + (r - 8) * 8) / 8 << 15 | (r + 1) << 10 | (uint32_t)SP_ << 5 | r);
    if (pop) {
        E(s, 0x910283FFu);
        e_ret(s, 30);
    }
}

static void gen_stubs(Sfi *s) {
    pthread_jit_write_protect_np(0);
    s->st_entry = s->cp;
    host_frame(s, 0);
    for (int i = 4; i; i--) e_mov(s, i, i - 1);
    e_imm(s, 0, CODE(s->f));
    e_addi(s, 9, SP_, 0);
    e_str(s, 9, 0, F(host_sp));
    E(s, 0x91000000u | 0 << 5 | SP_); /* mov sp, x0 */
    call_c(s, (const void *)(uintptr_t)sfi_enter);
    uint32_t *back = e_cbz(s, 0);
    e_mov(s, T1, 0);
    e_ldr(s, 9, SP_, F(regs));
    vregs(s, 1, 9, R_V);
    e_mrs(s, 9, SR_FPCR);
    e_str(s, 9, SP_, F(host_fpcr));
    e_ldr(s, 9, SP_, F(fpcr));
    e_msr(s, 9, SR_FPCR);
    e_ldr(s, 9, SP_, F(fpsr));
    e_msr(s, 9, SR_FPSR);
    e_ldr(s, 9, SP_, F(nzcv));
    e_msr(s, 9, SR_NZCV);
    e_imm(s, MEM, CODE(s->mem));
    e_ldr(s, TLB, SP_, F(tmp));
    e_ldr(s, JL, SP_, F(jl));
    gprs(s, 1);
    e_br(s, T1);

    s->st_exit_f = s->cp;
    e_ldr(s, T0, SP_, F(exit_pc));
    e_ldr(s, T1, SP_, F(exit_code));
    s->st_exit = s->cp; /* x16: guest pc, x17: code */
    gprs(s, 0);
    e_str(s, T0, SP_, F(exit_pc));
    e_str(s, T1, SP_, F(exit_code));
    e_str(s, JL, SP_, F(jl));
    e_mrs(s, 9, SR_NZCV);
    e_str(s, 9, SP_, F(nzcv));
    e_mrs(s, 9, SR_FPCR);
    e_str(s, 9, SP_, F(fpcr));
    e_mrs(s, 9, SR_FPSR);
    e_str(s, 9, SP_, F(fpsr));
    e_ldr(s, 9, SP_, F(regs));
    vregs(s, 0, 9, R_V);
    e_ldr(s, 9, SP_, F(host_fpcr));
    e_msr(s, 9, SR_FPCR);
    e_addi(s, 0, SP_, 0);
    call_c(s, (const void *)(uintptr_t)sfi_exit);
    e_mov(s, 1, 0);
    here(s, back); /* x1: result */
    e_ldr(s, 9, SP_, F(host_sp));
    e_mov(s, 0, 1);
    E(s, 0x91000000u | 9 << 5 | SP_);
    host_frame(s, 1);

    s->st_miss = gen_helper(s, h_miss);
    s->st_split = gen_helper(s, h_split);
    s->st_ind = gen_helper(s, h_ind);
    s->st_link = gen_helper(s, h_link);
    s->st_cell = gen_helper(s, h_cell);
    s->st_ncl = gen_helper(s, h_ncl);
    s->st_emu = gen_helper(s, h_emu);

    /* The chunk of instructions is used up: poll for interrupts and for code another CPU changed,
     * and take the next one. x30: guest pc (two words), then where to go on. */
    s->st_budget = s->cp;
    uint32_t *out[4];
    e_ldr(s, T1, SP_, F(irqp));
    E(s, 0xB9400000u | T1 << 5 | T1);
    out[0] = e_cbnzw(s, T1);
    e_ldr(s, T1, SP_, F(epochp));
    e_ldr(s, T1, T1, 0);
    e_ldr(s, T0, SP_, F(epoch));
    e_eor(s, T1, T1, T0, 0);
    out[1] = e_cbnz(s, T1);
    e_ldr(s, T1, SP_, F(reserve));
    out[2] = e_cbz(s, T1);
    e_addi(s, T0, T1, -CHUNK);
    out[3] = e_tbnz63(s, T0);
    e_str(s, T0, SP_, F(reserve));
    e_addi(s, JL, JL, CHUNK);
    e_addi(s, T2, T2, 8);
    e_br(s, T2);
    here(s, out[3]);
    e_str(s, ZR, SP_, F(reserve));
    e_add(s, JL, JL, T1, 0);
    e_addi(s, T2, T2, 8);
    e_br(s, T2);
    for (int i = 0; i < 3; i++) here(s, out[i]);
    e_addi(s, JL, JL, 1); /* the branch has not run */
    e_ldr(s, T0, T2, 0);
    e_imm(s, T1, RC_STOP);
    e_b(s, s->st_exit);
    s->code_start = s->cp;
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(s->code, (size_t)(s->cp - s->code) * 4);
}

/* ---- host interface -------------------------------------------------------------------------------- */
/* struct kw_cpu is kwemu's private state; its layout is fixed for one unkernel.wasm. Recognise it by
 * tables and constants at their places before trusting it. */
static int layout_ok(Sfi *s, uint64_t ptr) {
    static const uint8_t sbox[16] = {0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76};
    const uint64_t limit = mem_bytes(s);
    if (ptr < J_BUF || ptr - J_BUF + CPU_USED > limit || (ptr - J_BUF) & 7) return 0;
    const uint8_t *cpu = s->mem + (ptr - J_BUF);
    const uint64_t epochp = ld64(cpu + A64_EPOCH_PTR), cur = ld64(cpu + J_CUR), gen = ld64(cpu + PRIV_GEN);
    const uint64_t blocks = ptr - J_BUF + BLOCKS;
    if (memcmp(cpu + J_SBOX, sbox, 16) || ld64(cpu + A64_ISA) != ISA_ALL || epochp & 127 || epochp + 8 > limit) return 0;
    if (ld32(cpu + CPU_EVENT) >= EV_KINDS && ld32(cpu + CPU_EVENT) != EV_OURS) return 0;
    if (ld32(cpu + J_REGION_MAX) != 16 && ld32(cpu + J_REGION_MAX) != 1) return 0;
    if (cur && (cur < blocks || (cur - blocks) % BLOCK_SIZE || (cur - blocks) / BLOCK_SIZE >= NBLOCKS)) return 0;
    if (ld64(cpu + CPU_PHYS) >= limit || ld64(cpu + CPU_PGD) >= limit || ld64(cpu + CPU_PGD) & 4095 || !gen) return 0;
    for (uint32_t i = 0; i < 1u << TLB_BITS; i++) { /* every data-TLB entry is empty or in its place */
        const uint64_t a = ld64(cpu + TLB_R + 16 * i), b = ld64(cpu + TLB_W + 16 * i);
        if ((a != ~0ull && (a >> 36 || (a & ((1u << TLB_BITS) - 1)) != i)) ||
            (b != ~0ull && ((b & ~CODE_FLAG) >> 36 || (b & ((1u << TLB_BITS) - 1)) != i))) return 0;
    }
    int seen = 0;
    for (uint32_t i = 0; i < 2 * XSETS; i++) {
        const uint64_t tag = ld64(cpu + TLB_X + 32 * i), g = ld64(cpu + TLB_X + 32 * i + 16);
        if (tag != ~0ull && (tag >> 36 || (tag & (XSETS - 1)) != i / 2 || !g || g > gen)) return 0;
        seen |= tag != ~0ull;
    }
    return seen; /* the block being compiled was fetched through it */
}

Sfi *sfi_create(CwJit *jit, KwSlots slots, uint8_t *code) {
    Sfi *s = mmap(NULL, sizeof *s, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (s == MAP_FAILED) return NULL;
    s->map_bytes = GUARD_BYTES + STACK_BYTES + ((sizeof(SfiFrame) + 16383) & ~(size_t)16383);
    s->map = mmap(NULL, s->map_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    s->pages = mmap(NULL, NPAGE * sizeof *s->pages, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (s->map == MAP_FAILED || s->pages == MAP_FAILED || mprotect(s->map, GUARD_BYTES, PROT_NONE)) return NULL;
    s->f = (SfiFrame *)(void *)((uint8_t *)s->map + GUARD_BYTES + STACK_BYTES);
    s->f->s = s;
    for (int i = 0; i < NKEPT; i++) s->f->kept[i] = (uint64_t)(uintptr_t)jit->mem;
    s->j = jit;
    s->table = slots;
    s->mem = jit->mem;
    s->code = s->cp = (uint32_t *)(void *)code;
    s->code_end = s->code + SFI_CODE_BYTES / 4;
    const char *t = getenv("CW_SFI_THRESHOLD");
    s->threshold = t ? (uint32_t)strtoul(t, NULL, 0) : 1; /* kwemu only meets the places where we are entered: no need to count */
    if (!s->threshold) s->threshold = 1;
    memset(s->hash, 0xff, sizeof s->hash);
    bump(s);
    gen_stubs(s);
    return s;
}

/* As the Wasm bridge's, and "eager": the first block asks for a compile at once, which is when we
 * learn where this CPU's struct kw_cpu is and set the real threshold. */
uint32_t sfi_host_caps(const Sfi *s) { (void)s; return 1 | 2 | 4 | 16 | 32 | 64 | 128 | 512 | 1024; }

static uint64_t *thunk_of(Sfi *s, uint32_t slot, uint64_t *func) {
    if (slot >= s->j->vm[SFI_TABLE_LEN]) return NULL;
    *func = s->j->vm[SFI_TABLE + slot];
    if (*func >= CW_JIT_MAX_FUNCS || !s->table.index_of[*func]) return NULL;
    return &s->table.slots[s->table.index_of[*func] - 1];
}

/* 0: the slot enters the engine. -1: this is not the kwemu we know; use the Wasm bridge. */
int sfi_host_compile(Sfi *s, uint64_t ptr, uint64_t len, uint32_t slot) {
    uint64_t func, *thunk = thunk_of(s, slot, &func);
    (void)len;
    if (s->state < 0 || !thunk) return -1;
    if (!s->state || ptr - J_BUF != s->cpu_off) {
        if (!layout_ok(s, ptr)) {
            s->state = -1;
            fputs("unkernel: arm64-sfi: unknown kwemu layout, using the Wasm JIT\n", stderr);
            return -1;
        }
        s->state = 1;
        s->cpu_off = (uint32_t)(ptr - J_BUF);
        s->cpu = s->mem + s->cpu_off;
        s->smp = ld64(s->cpu + A64_EPOCH_PTR) != 0;
        bump(s);
    }
    s->compiled = 1; /* a flush may come meanwhile: kwemu then fills its exec TLB anew */
    s->compiled_gen = ld64(s->cpu + PRIV_GEN);
    st32(s->cpu + J_THRESHOLD, s->threshold);
    st32(s->cpu + J_REGION_MAX, 1); /* one block per slot: we only need its pc */
    st32(s->cpu + J_GROW, ~0u);
    *thunk = CODE(s->st_entry);
    return 0;
}

void sfi_host_free(Sfi *s, uint32_t slot) {
    uint64_t func, *thunk = thunk_of(s, slot, &func);
    const CwJitImage *im = s->j->image;
    if (thunk && *thunk == CODE(s->st_entry)) *thunk = CODE(im->code + im->meta[CW_META_ENTRY(func)]);
}

void sfi_destroy(Sfi *s, int report) {
    if (!s) return;
    if (report && s->state > 0) {
        fprintf(stderr,
                "  arm64-sfi:      %.3f G guest instructions native, %llu entries (%llu syscalls, %llu traps, %llu stops, "
                "%llu handed back)\n"
                "                  %llu traces of %llu instructions, %.2f MiB, %llu flushes, %llu address-space changes, "
                "%llu pages dropped, %llu changed, %llu late of %llu runs\n"
                "                  %llu TLB misses, %llu page-crossing, %llu code-page stores, %llu unclustered traces, %llu indirect misses, "
                "%llu exclusives\n",
                (double)s->insns / 1e9, (unsigned long long)s->n_entries, (unsigned long long)s->n_syscalls, (unsigned long long)s->n_traps,
                (unsigned long long)s->n_stops, (unsigned long long)s->n_handbacks, (unsigned long long)s->n_traces,
                (unsigned long long)s->n_guest, (double)(s->cp - s->code) * 4 / 1048576, (unsigned long long)s->n_flush,
                (unsigned long long)s->n_bumps, (unsigned long long)s->n_drops, (unsigned long long)s->n_dirty,
                (unsigned long long)s->n_late, (unsigned long long)s->n_runs, (unsigned long long)s->n_miss,
                (unsigned long long)s->n_split, (unsigned long long)s->n_flagged, (unsigned long long)s->n_ncl,
                (unsigned long long)s->n_ind, (unsigned long long)s->n_emu);
        for (int i = 0; i < 64 && s->unsup_n[i]; i++)
            fprintf(stderr, "%s%08llx", i % 12 ? " " : i ? "\n                  " : "    left to kwemu:  ", (unsigned long long)s->unsup[i]);
        if (s->unsup_n[0]) fputc('\n', stderr);
    }
    for (uint32_t i = 0; i < s->npages; i++) free(s->pages[i].nc);
    munmap(s->pages, NPAGE * sizeof *s->pages);
    munmap(s->map, s->map_bytes);
    munmap(s, sizeof *s);
}
/* unkernel_host.c includes this file. */
#undef F
#undef CODE
#undef CODE_FLAG
#undef SYSREG
