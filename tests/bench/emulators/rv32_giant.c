/* An RV32IM emulator whose CPU loop is one function of several hundred KB, the shape of TinyARM's:
 * every instruction kind is specialized on its destination register and on whether that is also its
 * first source, and translation, the MMIO
 * check, alignment and counters are inlined into every load and store. Dispatch is one switch over
 * about 3000 cases. The state the loop keeps in C locals (pc, cycle and event counters, the last
 * translations) becomes Wasm locals live across every case. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "guest32.h"

#define RAM_BITS 22
#define RAM (1u << RAM_BITS)
#define BASE 0x80000000u
#define PAGE 12
#define TLB 64

typedef struct {
    uint32_t x[32], tag_r[TLB], tag_w[TLB], off_r[TLB], off_w[TLB], page_table[RAM >> PAGE];
    uint64_t next_event, events, cycles, loads, stores, misses, branches, taken;
    uint32_t pc, halted, port, watch, watch_size, watch_hits, watch_pc;
} Cpu;

static uint8_t ram[RAM];
static Cpu cpu;
static uint8_t kinds[1024];

enum { BAD, LUI, AUIPC, JAL, JALR, BEQ, BNE, BLT, BGE, BLTU, BGEU, LB, LH, LW, LBU, LHU, SB, SH, SW, ADDI, SLTI, SLTIU, XORI,
       ORI, ANDI, SLLI, SRLI, SRAI, ADD, SUB, SLL, SLT, SLTU, XOR, SRL, SRA, OR, AND, MUL, MULH, MULHSU, MULHU, DIV, DIVU,
       REM, REMU, FENCE, KINDS };

static void init_kinds(void) {
    /* index: opcode[6:2] | funct3 << 5 | bit30 << 8 | bit25 << 9 */
    for (int i = 0; i < 1024; i++) {
        int op = i & 31, f3 = (i >> 5) & 7, b30 = (i >> 8) & 1, b25 = (i >> 9) & 1, k = BAD;
        static const uint8_t branch[8] = {BEQ, BNE, 0, 0, BLT, BGE, BLTU, BGEU}, load[8] = {LB, LH, LW, 0, LBU, LHU},
                             store[8] = {SB, SH, SW}, imm[8] = {ADDI, SLLI, SLTI, SLTIU, XORI, SRLI, ORI, ANDI},
                             reg[8] = {ADD, SLL, SLT, SLTU, XOR, SRL, OR, AND},
                             mul[8] = {MUL, MULH, MULHSU, MULHU, DIV, DIVU, REM, REMU};
        if (op == 13) k = LUI;
        else if (op == 5) k = AUIPC;
        else if (op == 27) k = JAL;
        else if (op == 25) k = JALR;
        else if (op == 24) k = branch[f3];
        else if (op == 0) k = load[f3];
        else if (op == 8) k = store[f3];
        else if (op == 4) k = f3 == 5 && b30 ? SRAI : imm[f3];
        else if (op == 12) k = b25 ? mul[f3] : b30 ? (f3 == 5 ? SRA : SUB) : reg[f3];
        else if (op == 3) k = FENCE;
        kinds[i] = (uint8_t)k;
    }
}

static void run(Cpu *s, int64_t budget) {
    uint32_t pc = s->pc, *x = s->x, fetch_tag = ~0u, fetch_off = 0, last_ea = 0, stall = 0;
    uint64_t cycles = s->cycles, loads = s->loads, stores = s->stores, misses = s->misses, branches = s->branches, taken = s->taken;

#define RS2 x[(in >> 20) & 31]
#define IMM_I ((int32_t)in >> 20)
#define IMM_S (((int32_t)(in & 0xFE000000u) >> 20) | ((in >> 7) & 31))
#define IMM_B ((((int32_t)in >> 31) << 12) | ((in << 4) & 0x800) | ((in >> 20) & 0x7E0) | ((in >> 7) & 0x1E))
#define IMM_J ((((int32_t)in >> 31) << 20) | (in & 0xFF000) | ((in >> 9) & 0x800) | ((in >> 20) & 0x7FE))
#define WB(rd, v) do { uint32_t v_ = (v); if ((rd) & 31) x[(rd) & 31] = v_; } while (0)
/* Translate through a direct-mapped TLB, filling it from the page table; an access that crosses a page
 * or leaves RAM takes the byte path. */
#define TRANSLATE(ea, n, tag, off, pa)                                                                     \
    uint32_t pa;                                                                                           \
    do {                                                                                                   \
        uint32_t vpn_ = (ea) >> PAGE, set_ = vpn_ & (TLB - 1);                                             \
        if (s->tag[set_] == vpn_ && (((ea) & ((1u << PAGE) - 1)) <= (1u << PAGE) - (n))) pa = (ea) + s->off[set_]; \
        else {                                                                                             \
            misses++;                                                                                      \
            stall += 20 + (last_ea >> 31);                                                                 \
            if ((ea) - BASE > RAM - (n)) {  if ((ea) >= BASE) goto fault; pa = ~0u; }                      \
            else {                                                                                         \
                uint32_t frame_ = s->page_table[vpn_ - (BASE >> PAGE)];                                    \
                s->tag[set_] = vpn_;                                                                       \
                s->off[set_] = (frame_ << PAGE) - (vpn_ << PAGE);                                          \
                pa = (ea) + s->off[set_];                                                                  \
            }                                                                                              \
        }                                                                                                  \
        last_ea = (ea);                                                                                    \
        if ((ea) - s->watch < s->watch_size) { s->watch_hits++; s->watch_pc = pc; }                         \
    } while (0)
#define LOAD(rd, T, n) {                                                                                   \
        uint32_t ea = RS1(rd) + (uint32_t)IMM_I; T v;                                                          \
        loads++;                                                                                           \
        TRANSLATE(ea, n, tag_r, off_r, pa);                                                                \
        if (pa == ~0u) v = (T)(ea == 0x1100BFF8u ? cycles : 0);                                            \
        else if ((ea & (n - 1)) == 0) v = *(T *)(ram + pa);                                                \
        else { uint32_t w = 0; for (uint32_t i = 0; i < n; i++) w |= (uint32_t)ram[pa + i] << (8 * i); v = (T)w; stall += 2; } \
        WB(rd, (uint32_t)(int32_t)v); pc += 4; TICK break; }
#define STORE(rd, T, n) {                                                                                  \
        uint32_t ea = RS1(rd) + (uint32_t)IMM_S, v = RS2;                                                      \
        stores++;                                                                                          \
        TRANSLATE(ea, n, tag_w, off_w, pa);                                                                \
        if (pa == ~0u) { if (ea == 0x10000000u) s->port = v; else if (ea == 0x11100000u) { s->halted = 1; pc += 4; goto out; } } \
        else if ((ea & (n - 1)) == 0) *(T *)(ram + pa) = (T)v;                                             \
        else { for (uint32_t i = 0; i < n; i++) ram[pa + i] = (uint8_t)(v >> (8 * i)); stall += 2; }       \
        pc += 4; break; }
#define BRANCH(c) { branches++; if (c) { taken++; pc += (uint32_t)IMM_B; if (pc & 3) goto fault; } else pc += 4; break; }
/* The timer is polled after every instruction that writes a register, as an SoC model does. */
#define TICK if (cycles >= s->next_event) { s->next_event = cycles + 4096; s->events++; stall += 3; }
#define ALU(rd, v) { WB(rd, v); pc += 4; TICK break; }
#define RS1(rd) ((rd) & 32 ? x[(rd) & 31] : x[(in >> 15) & 31])
#define A(rd) RS1(rd)
#define B RS2
#define SH ((in >> 20) & 31)
/* rd: the destination, plus 32 where the first source is the same register */
#define CASE(k, rd) case (k) * 64 + (rd):
#define EACH(M) M(0) M(1) M(2) M(3) M(4) M(5) M(6) M(7) M(8) M(9) M(10) M(11) M(12) M(13) M(14) M(15) M(16) M(17) M(18) \
    M(19) M(20) M(21) M(22) M(23) M(24) M(25) M(26) M(27) M(28) M(29) M(30) M(31) M(32) M(33) M(34) M(35) M(36) M(37) \
    M(38) M(39) M(40) M(41) M(42) M(43) M(44) M(45) M(46) M(47) M(48) M(49) M(50) M(51) M(52) M(53) M(54) M(55) M(56) \
    M(57) M(58) M(59) M(60) M(61) M(62) M(63)
#define GROUP(rd)                                                                                          \
    CASE(LUI, rd) ALU(rd, in & 0xFFFFF000u)                                                                \
    CASE(AUIPC, rd) ALU(rd, pc + (in & 0xFFFFF000u))                                                       \
    CASE(JAL, rd) { uint32_t t = pc + (uint32_t)IMM_J; WB(rd, pc + 4); pc = t; taken++; break; }           \
    CASE(JALR, rd) { uint32_t t = (RS1(rd) + (uint32_t)IMM_I) & ~1u; WB(rd, pc + 4); pc = t; taken++; if (t & 2) goto fault; break; } \
    CASE(BEQ, rd) BRANCH(A(rd) == B) CASE(BNE, rd) BRANCH(A(rd) != B)                                              \
    CASE(BLT, rd) BRANCH((int32_t)A(rd) < (int32_t)B) CASE(BGE, rd) BRANCH((int32_t)A(rd) >= (int32_t)B)           \
    CASE(BLTU, rd) BRANCH(A(rd) < B) CASE(BGEU, rd) BRANCH(A(rd) >= B)                                             \
    CASE(LB, rd) LOAD(rd, int8_t, 1u) CASE(LH, rd) LOAD(rd, int16_t, 2u) CASE(LW, rd) LOAD(rd, int32_t, 4u) \
    CASE(LBU, rd) LOAD(rd, uint8_t, 1u) CASE(LHU, rd) LOAD(rd, uint16_t, 2u)                               \
    CASE(SB, rd) STORE(rd, uint8_t, 1u) CASE(SH_, rd) STORE(rd, uint16_t, 2u) CASE(SW, rd) STORE(rd, uint32_t, 4u)     \
    CASE(ADDI, rd) ALU(rd, A(rd) + (uint32_t)IMM_I) CASE(SLTI, rd) ALU(rd, (int32_t)A(rd) < IMM_I)                 \
    CASE(SLTIU, rd) ALU(rd, A(rd) < (uint32_t)IMM_I) CASE(XORI, rd) ALU(rd, A(rd) ^ (uint32_t)IMM_I)               \
    CASE(ORI, rd) ALU(rd, A(rd) | (uint32_t)IMM_I) CASE(ANDI, rd) ALU(rd, A(rd) & (uint32_t)IMM_I)                 \
    CASE(SLLI, rd) ALU(rd, A(rd) << SH) CASE(SRLI, rd) ALU(rd, A(rd) >> SH) CASE(SRAI, rd) ALU(rd, (uint32_t)((int32_t)A(rd) >> SH)) \
    CASE(ADD, rd) ALU(rd, A(rd) + B) CASE(SUB, rd) ALU(rd, A(rd) - B) CASE(SLL, rd) ALU(rd, A(rd) << (B & 31))         \
    CASE(SLT, rd) ALU(rd, (int32_t)A(rd) < (int32_t)B) CASE(SLTU, rd) ALU(rd, A(rd) < B) CASE(XOR, rd) ALU(rd, A(rd) ^ B) \
    CASE(SRL, rd) ALU(rd, A(rd) >> (B & 31)) CASE(SRA, rd) ALU(rd, (uint32_t)((int32_t)A(rd) >> (B & 31)))         \
    CASE(OR, rd) ALU(rd, A(rd) | B) CASE(AND, rd) ALU(rd, A(rd) & B) CASE(MUL, rd) { stall += 2; ALU(rd, A(rd) * B) }  \
    CASE(MULH, rd) { stall += 2; ALU(rd, (uint32_t)(((int64_t)(int32_t)A(rd) * (int32_t)B) >> 32)) }           \
    CASE(MULHSU, rd) { stall += 2; ALU(rd, (uint32_t)(((int64_t)(int32_t)A(rd) * (uint64_t)B) >> 32)) }        \
    CASE(MULHU, rd) { stall += 2; ALU(rd, (uint32_t)(((uint64_t)A(rd) * B) >> 32)) }                           \
    CASE(DIV, rd) { uint32_t a = A(rd), b = B; stall += 30; ALU(rd, !b ? ~0u : a == 0x80000000u && b == ~0u ? a : (uint32_t)((int32_t)a / (int32_t)b)) } \
    CASE(DIVU, rd) { uint32_t b = B; stall += 30; ALU(rd, b ? A(rd) / b : ~0u) }                               \
    CASE(REM, rd) { uint32_t a = A(rd), b = B; stall += 30; ALU(rd, !b ? a : a == 0x80000000u && b == ~0u ? 0 : (uint32_t)((int32_t)a % (int32_t)b)) } \
    CASE(REMU, rd) { uint32_t a = A(rd), b = B; stall += 30; ALU(rd, b ? a % b : a) }                          \
    CASE(FENCE, rd) { pc += 4; break; }
#undef SH
#define SH_ SH_KIND
    enum { SH_KIND = SW - 1 };
#define SH ((in >> 20) & 31)
    while (budget-- > 0) {
        uint32_t vpn = pc >> PAGE;
        if (vpn != fetch_tag) {
            if (pc - BASE >= RAM) goto fault;
            fetch_tag = vpn;
            fetch_off = (s->page_table[vpn - (BASE >> PAGE)] << PAGE) - (vpn << PAGE);
        }
        uint32_t in = *(uint32_t *)(ram + pc + fetch_off);
        cycles++;
        switch (kinds[((in >> 2) & 31) | ((in >> 7) & 0xE0) | ((in >> 22) & 0x100) | ((in >> 16) & 0x200)] * 64u + ((in >> 7) & 31) + (((in >> 15) & 31) == ((in >> 7) & 31) ? 32u : 0u)) {
            EACH(GROUP)
        default: goto fault;
        }
    }
    goto out;
fault:
    s->halted = 2;
out:
    s->pc = pc;
    s->cycles = cycles + stall;
    s->loads = loads;
    s->stores = stores;
    s->misses = misses;
    s->branches = branches;
    s->taken = taken;
}

int main(void) {
    memcpy(ram, guest32, sizeof guest32);
    init_kinds();
    for (uint32_t i = 0; i < RAM >> PAGE; i++) cpu.page_table[i] = i;
    memset(cpu.tag_r, 255, sizeof cpu.tag_r);
    memset(cpu.tag_w, 255, sizeof cpu.tag_w);
    cpu.pc = BASE;
    cpu.watch = BASE + 0x2000;
    cpu.watch_size = 64;
    while (!cpu.halted) run(&cpu, 1000000);
    printf("rv32_giant halted=%u pc=%08x port=%08x cycles=%llu loads=%llu stores=%llu misses=%llu branches=%llu taken=%llu watch=%u events=%llu\n", cpu.halted,
           cpu.pc, cpu.port, (unsigned long long)cpu.cycles, (unsigned long long)cpu.loads, (unsigned long long)cpu.stores,
           (unsigned long long)cpu.misses, (unsigned long long)cpu.branches, (unsigned long long)cpu.taken, cpu.watch_hits, (unsigned long long)cpu.events);
    return cpu.halted != 1;
}
