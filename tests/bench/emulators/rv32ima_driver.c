/* cnlohr/mini-rv32ima on the RV32 guest. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "guest32.h"
static uint32_t port, halted;
static uint32_t store(uint32_t addr, uint32_t v) {
    if (addr == 0x10000000) port = v;
    if (addr == 0x11100000) halted = 1;
    return halted;
}
#define MINI_RV32_RAM_SIZE (4u << 20)
#define MINIRV32_IMPLEMENTATION
#define MINIRV32_HANDLE_MEM_STORE_CONTROL(addr, val) if (store(addr, val)) return val;
#include "mini-rv32ima.h"
static uint8_t ram[MINI_RV32_RAM_SIZE];
int main(void) {
    struct MiniRV32IMAState s = {0};
    memcpy(ram, guest32, sizeof guest32);
    s.pc = MINIRV32_RAM_IMAGE_OFFSET;
    s.extraflags = 3;
    uint32_t steps = 0;
    while (!halted && steps++ < 1000000) if (MiniRV32IMAStep(&s, ram, 0, 1, 1024) && !halted) break;
    printf("mini-rv32ima halted=%u port=%08x steps=%u\n", halted, port, steps);
    return !halted;
}
